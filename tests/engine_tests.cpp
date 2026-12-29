// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/engine.h"
#include "engine/schema.h"
#include "engine/schematext.h"
#include "engine/settings/store.h"
#include "engine/settings/usersettings.h"
#include "testutils/schemaguards.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::countPatterns;
using gnubase::test::uncheckedKeywords;

namespace
{
	constexpr std::chrono::seconds g_timeout{10};

	Json valueParameters()
	{
		return Json::parse(R"({
			"type": "object",
			"properties": {"value": {"type": "integer"}},
			"required": ["value"],
			"additionalProperties": false
		})");
	}

	// test.setValue stores a value and announces it with a test.changed event.
	void registerSetValue(Engine& engine, int& stored)
	{
		engine.registerCommand({"test.setValue", 1, "Stores a value.", valueParameters(), Json::object(), false},
			[&stored](CommandContext& context)
			{
				stored = context.parameters().at("value").get<int>();
				context.emit("test.changed", {{"value", stored}});
				return Json::object();
			});
	}

	// The message as a T; fails the test if there is none or it is something else.
	template <typename T> T expect(const std::optional<Message>& message)
	{
		const T* value = message ? std::get_if<T>(&*message) : nullptr;
		REQUIRE(value != nullptr);
		return value != nullptr ? *value : T{};
	}
}

TEST_CASE("engine reports the project version", "[unit]")
{
	REQUIRE(std::string(version()) == GNUBASE_VERSION);
	Engine engine;
	Client client(engine);
	const Result result = client.call("engine.version");
	REQUIRE(result.ok());
	CHECK(result.value.at("version").get<std::string>() == GNUBASE_VERSION);
}

TEST_CASE("commands run on the engine's command thread", "[unit]")
{
	Engine engine;
	std::thread::id ranOn;
	engine.registerCommand({"test.where", 1, "Notes the thread.", Json::object(), Json::object(), true},
		[&ranOn](CommandContext&)
		{
			ranOn = std::this_thread::get_id();
			return Json::object();
		});
	Client client(engine);
	const RequestId id = client.send("test.where");
	const auto result = expect<Result>(client.wait(g_timeout));
	CHECK(result.request == id);
	CHECK(result.ok());
	CHECK(ranOn != std::this_thread::get_id());
}

TEST_CASE("every client receives events, the sender gets the result after them", "[unit]")
{
	Engine engine;
	int stored = 0;
	registerSetValue(engine, stored);
	Client sender(engine);
	Client listener(engine);
	const RequestId id = sender.send("test.setValue", {{"value", 5}});

	const auto event = expect<Event>(sender.wait(g_timeout));
	CHECK(event.name == "test.changed");
	CHECK(event.data.at("value") == 5);
	CHECK(event.request == id);
	CHECK(expect<Result>(sender.wait(g_timeout)).request == id);
	CHECK(stored == 5);

	CHECK(expect<Event>(listener.wait(g_timeout)).request == id);
	CHECK_FALSE(listener.poll().has_value()); // results go to the sender only
}

TEST_CASE("a posted command hands its result to a callback; at shutdown the ones left get an error", "[unit]")
{
	auto engine = std::make_unique<Engine>();
	int stored = 0;
	registerSetValue(*engine, stored);
	std::promise<Result> done;
	engine->post("test.setValue", {{"value", 3}}, [&done](Result result) { done.set_value(std::move(result)); });
	const Result result = done.get_future().get();
	CHECK(result.ok());
	CHECK(stored == 3);
	std::promise<Result> failed;
	engine->post("test.unknown", Json::object(), [&failed](Result result) { failed.set_value(std::move(result)); });
	CHECK_THAT(failed.get_future().get().error, ContainsSubstring("unknown command"));

	// A slow command holds up the command thread while the engine stops; the command after it never runs.
	engine->registerCommand({"test.slow", 1, "Takes a while.", CommandInfo{}.parameters, Json::object(), false},
		[](CommandContext&)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			return Json::object();
		});
	engine->post("test.slow");
	std::promise<Result> left;
	std::future<Result> leftResult = left.get_future();
	engine->post("test.setValue", {{"value", 4}}, [&left](Result result) { left.set_value(std::move(result)); });
	engine.reset();
	REQUIRE(leftResult.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
	CHECK_THAT(leftResult.get().error, ContainsSubstring("stopped"));
	CHECK(stored == 3);
}

TEST_CASE("a listener gets every event before the command's result, until it is destroyed", "[unit]")
{
	Engine engine;
	int stored = 0;
	registerSetValue(engine, stored);
	Client sender(engine);
	std::mutex mutex;
	std::vector<Event> heard;
	std::optional<Listener> listener;
	listener.emplace(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			heard.push_back(event);
		});

	const Result result = sender.call("test.setValue", {{"value", 7}});
	REQUIRE(result.ok());
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(heard.size() == 1); // already there when the result arrives
		CHECK(heard[0].name == "test.changed");
		CHECK(heard[0].data.at("value") == 7);
		CHECK(heard[0].request == result.request);
	}
	CHECK(expect<Event>(sender.poll()).request == result.request); // clients still get it

	listener.reset();
	REQUIRE(sender.call("test.setValue", {{"value", 8}}).ok());
	const std::scoped_lock lock(mutex);
	CHECK(heard.size() == 1);
}

TEST_CASE("the command log lists the commands that ran, with the clients that sent them", "[unit]")
{
	Engine engine;
	int stored = 0;
	registerSetValue(engine, stored);
	Client ui(engine, "ui");
	Client mcp(engine, "mcp");
	const Result set = ui.call("test.setValue", {{"value", 1}});
	REQUIRE(set.ok());
	const Result failed = mcp.call("test.setValue", {{"value", "one"}});
	REQUIRE_FALSE(failed.ok());
	REQUIRE(mcp.call("engine.version").ok()); // queries change nothing, so the log leaves them out
	std::promise<Result> posted;
	engine.post("test.setValue", {{"value", 2}}, [&posted](Result result) { posted.set_value(std::move(result)); });
	const Result fromEngine = posted.get_future().get();
	REQUIRE(fromEngine.ok());

	Json commands = Client(engine).call("engine.commandLog").value.at("commands");
	REQUIRE(commands.size() == 3);
	CHECK(commands[0] ==
		Json{{"request", set.request}, {"client", "ui"}, {"command", "test.setValue"}, {"parameters", {{"value", 1}}}});
	CHECK(commands[1] ==
		Json{{"request", failed.request}, {"client", "mcp"}, {"command", "test.setValue"},
			{"parameters", {{"value", "one"}}}, {"error", failed.error}});
	CHECK(commands[2].at("request") == fromEngine.request);
	CHECK(commands[2].at("client") == "engine"); // posted by the engine's own threads
	CHECK(commands[2].at("parameters") == Json{{"value", 2}});

	// It keeps the newest commands.
	for (int i = 0; i < 300; ++i)
		engine.post("test.setValue", {{"value", i}});
	commands = ui.call("engine.commandLog").value.at("commands");
	REQUIRE(commands.size() == 256);
	CHECK(commands.front().at("parameters").at("value") == 44);
	CHECK(commands.back().at("parameters").at("value") == 299);
}

TEST_CASE("a client can be told when a message arrives", "[unit]")
{
	Engine engine;
	int stored = 0;
	registerSetValue(engine, stored);
	std::atomic<int> arrived{0};
	Client client(engine, "ui", [&arrived] { ++arrived; });
	Client other(engine);
	REQUIRE(other.call("test.setValue", {{"value", 1}}).ok());
	CHECK(arrived == 1); // the event, before the other client's result
	client.send("engine.version");
	REQUIRE(other.call("test.setValue", {{"value", 2}}).ok()); // runs after it
	CHECK(arrived == 3);                                       // its result and another event
}

TEST_CASE("the playback position is read without a command", "[unit]")
{
	Engine engine;
	CHECK(engine.playbackPosition() == 0);
	REQUIRE(Client(engine).call("transport.locate", {{"position", 4800}}).ok());
	CHECK(engine.playbackPosition() == 4800);
}

TEST_CASE("failed commands report why and change nothing", "[unit]")
{
	Engine engine;
	int stored = 0;
	registerSetValue(engine, stored);
	engine.registerCommand({"test.fail", 1, "Always fails.", Json::object(), Json::object(), false},
		[](CommandContext& context) -> Json
		{
			context.emit("test.changed");
			throw CommandError("not today");
		});
	engine.registerCommand({"test.badResult", 1, "Breaks its result schema.", Json::object(),
							   Json{{"type", "object"}, {"required", {"value"}}}, true},
		[](CommandContext&) { return Json::object(); });
	Client client(engine);

	CHECK_THAT(client.call("test.nothing").error, ContainsSubstring("unknown command test.nothing"));
	CHECK_THAT(client.call("test.setValue", {{"value", "five"}}).error, ContainsSubstring("parameters.value must be"));
	CHECK_THAT(client.call("test.setValue").error, ContainsSubstring("parameters.value is missing"));
	CHECK_THAT(client.call("test.setValue", {{"value", 1}, {"extra", true}}).error,
		ContainsSubstring("parameters.extra is not allowed"));
	CHECK_THAT(client.call("test.fail").error, ContainsSubstring("not today"));
	CHECK_THAT(client.call("test.badResult").error, ContainsSubstring("result.value is missing"));
	CHECK_FALSE(client.poll().has_value()); // a failed command emits no events
	CHECK(stored == 0);
}

TEST_CASE("a command can run other commands as part of it", "[unit]")
{
	Engine engine;
	int stored = 0;
	registerSetValue(engine, stored);
	// test.double stores twice its value through test.setValue; a negative value fails test.setValue's schema.
	engine.registerCommand({"test.double", 1, "Stores twice the value.", valueParameters(), Json::object(), false},
		[](CommandContext& context)
		{
			const int value = context.parameters().at("value").get<int>();
			context.call("test.setValue", {{"value", value < 0 ? Json("negative") : Json(value * 2)}});
			context.emit("test.doubled");
			return Json::object();
		});
	engine.registerCommand(
		{"test.unknown", 1, "Runs a command that doesn't exist.", Json::object(), Json::object(), false},
		[](CommandContext& context) { return context.call("test.nothing"); });
	Client client(engine);

	REQUIRE(client.call("test.double", {{"value", 4}}).ok());
	CHECK(stored == 8);
	// The inner command's events come with the outer command's, in order and with its request id.
	const auto changed = expect<Event>(client.poll());
	CHECK(changed.name == "test.changed");
	CHECK(changed.data.at("value") == 8);
	CHECK(expect<Event>(client.poll()).name == "test.doubled");
	CHECK_FALSE(client.poll().has_value());

	CHECK_THAT(client.call("test.double", {{"value", -1}}).error, ContainsSubstring("test.setValue"));
	CHECK_THAT(client.call("test.unknown").error, ContainsSubstring("unknown command test.nothing"));
	CHECK_FALSE(client.poll().has_value()); // a failed command emits no events
	CHECK(stored == 8);
}

TEST_CASE("every command describes itself", "[unit]")
{
	Engine engine;
	int stored = 0;
	registerSetValue(engine, stored);
	Client client(engine);
	const Result result = client.call("engine.commands");
	REQUIRE(result.ok());
	const Json& commands = result.value.at("commands");
	const auto setValue = std::find_if(
		commands.begin(), commands.end(), [](const Json& command) { return command.at("name") == "test.setValue"; });
	REQUIRE(setValue != commands.end());
	CHECK(setValue->at("version") == 1);
	CHECK(setValue->at("description") == "Stores a value.");
	CHECK(setValue->at("parameters") == valueParameters());
	CHECK(setValue->at("query") == false);
	CHECK(setValue->at("consumes") == false);
	CHECK(setValue->at("writesFiles") == false);
	const auto capture = std::find_if(
		commands.begin(), commands.end(), [](const Json& command) { return command.at("name") == "midi.capture"; });
	REQUIRE(capture != commands.end());
	CHECK(capture->at("query") == true);
	CHECK(capture->at("consumes") == true); // takes what it returns from a queue all clients share (#350)
	for (const char* name : {"midiDevice.export", "drumMap.export", "articulationMap.export", "pattern.export",
			 "tempo.export", "marker.export", "midiFile.export"})
	{
		INFO(name);
		const auto exported = std::find_if(
			commands.begin(), commands.end(), [name](const Json& command) { return command.at("name") == name; });
		REQUIRE(exported != commands.end());
		CHECK(exported->at("query") == true);
		CHECK(exported->at("consumes") == false);
		CHECK(exported->at("writesFiles") == true);
	}

	std::vector<std::string> names;
	for (const CommandInfo& info : engine.commands())
	{
		names.push_back(info.name);
		CHECK_FALSE(info.description.empty());
	}
	CHECK(std::is_sorted(names.begin(), names.end()));
	for (const char* name : {"engine.commands", "engine.version", "test.setValue"})
		CHECK(std::find(names.begin(), names.end(), name) != names.end());
	CHECK_THROWS_AS(registerSetValue(engine, stored), std::logic_error); // names are unique
}

TEST_CASE("commands run one at a time in the order they were sent", "[unit]")
{
	Engine engine;
	std::vector<int> seen;
	engine.registerCommand({"test.append", 1, "Appends a value.", valueParameters(), Json::object(), false},
		[&seen](CommandContext& context)
		{
			seen.push_back(context.parameters().at("value").get<int>());
			return Json::object();
		});
	Client client(engine);
	std::vector<RequestId> ids;
	ids.reserve(100);
	for (int i = 0; i < 100; ++i)
		ids.push_back(client.send("test.append", {{"value", i}}));

	REQUIRE(client.call("engine.version").ok()); // waits for its own result; the others stay queued
	for (const RequestId id : ids)
		CHECK(expect<Result>(client.poll()).request == id);
	std::vector<int> expected(100);
	std::iota(expected.begin(), expected.end(), 0);
	CHECK(seen == expected);
}

TEST_CASE("values are checked against their JSON schema", "[unit]")
{
	const Json schema = Json::parse(R"({
		"type": "object",
		"properties": {
			"name": {"type": "string"},
			"gain": {"type": "number"},
			"mode": {"enum": ["mono", "stereo"]},
			"tags": {"type": "array", "items": {"type": "string"}},
			"color": {"type": ["string", "null"]}
		},
		"required": ["name"],
		"additionalProperties": false
	})");
	CHECK(
		validate(Json::parse(R"({"name": "Bass", "gain": 0.5, "mode": "mono", "tags": ["a"], "color": null})"), schema)
			.empty());
	CHECK(validate(Json::parse(R"({"name": "Bass", "gain": 1})"), schema).empty()); // integers are numbers
	CHECK(validate(Json::parse("{}"), schema) == "parameters.name is missing");
	CHECK(validate(Json::parse(R"({"name": 1})"), schema) == "parameters.name must be string");
	CHECK(validate(Json::parse(R"({"name": "a", "color": 2})"), schema) == "parameters.color must be string or null");
	CHECK(validate(Json::parse(R"({"name": "a", "mode": "quad"})"), schema) ==
		R"(parameters.mode must be one of ["mono","stereo"])");
	CHECK(validate(Json::parse(R"({"name": "a", "tags": ["x", 2]})"), schema) == "parameters.tags[1] must be string");
	CHECK(validate(Json::parse(R"({"name": "a", "level": 3})"), schema) == "parameters.level is not allowed");
	CHECK(validate(Json::parse("[]"), schema, "result") == "result must be object");

	// A pattern: strings that match it, not ones that only contain a match where it is anchored.
	const Json named = Json::parse(R"({"type": "string", "pattern": "^(lower|inPlace:[0-9]+)$"})");
	CHECK(validate("inPlace:12", named).empty());
	CHECK(validate("lower", named).empty());
	CHECK(validate("lowerZone", named) == "parameters must match ^(lower|inPlace:[0-9]+)$");
	CHECK(validate(Json(3), Json::parse(R"({"pattern": "x"})")).empty()); // only strings
	// The API references write a pattern as the strings it matches; an array's items with theirs.
	// A pattern without a maxLength is matched on at most g_patternMaxLength characters, and they show that limit.
	CHECK(schemaType(named) == "string matching `^(lower|inPlace:[0-9]+)$`, at most 64 characters");
	CHECK(schemaType(Json::parse(R"({"type": "array", "items": {"type": "string", "pattern": "^a$"}})")) ==
		"array of string matching `^a$`, at most 64 characters");

	// maxLength counts characters (code points, as JSON Schema does), not bytes: these 3 umlauts take 6 bytes.
	const Json shortName = Json::parse(R"({"type": "string", "maxLength": 3})");
	CHECK(validate("abc", shortName, "name").empty());
	CHECK(validate("\xC3\xA4\xC3\xB6\xC3\xBC", shortName, "name").empty());
	CHECK(validate("abcd", shortName, "name") == "name must be at most 3 characters");
	CHECK(validate(Json(12345), Json::parse(R"({"maxLength": 3})")).empty()); // only strings

	// A string longer than maxLength gets the length error before the pattern is compiled or matched, so the pattern
	// check never works on more than maxLength characters: matching recurses once per repeated character with some
	// standard libraries and overflowed the stack on Linux (#1059). The pattern here doesn't even compile, so the test
	// fails the same way on every platform if the pattern ran first, whatever its stack size.
	const Json bounded = Json::parse(R"({"type": "string", "pattern": "(", "maxLength": 27})");
	CHECK(validate(std::string(100000, '9'), bounded, "editor") == "editor must be at most 27 characters");
	// Strings from Lua needn't be UTF-8: stray continuation bytes count as no characters, yet the bytes are still
	// bounded, at 4 per character.
	CHECK(validate(std::string(100000, '\x80'), bounded, "editor") == "editor must be at most 27 characters");
	CHECK(validate(std::string(12, '\x80'), shortName, "name").empty());
	CHECK(validate(std::string(13, '\x80'), shortName, "name") == "name must be at most 3 characters");

	// Whatever the schema says, a pattern is never matched on more than g_patternMaxLength characters (#1159): the
	// schemas of settings, presets, rule sets and the UI tools have no guard test, and a pattern added to one of them
	// without a maxLength, or with a large one, would bring the overflow back.
	REQUIRE(g_patternMaxLength == 64);
	const Json unbounded = Json::parse(R"({"type": "string", "pattern": "("})");
	CHECK(validate(std::string(100000, '9'), unbounded, "key") == "key must be at most 64 characters");
	CHECK(validate(std::string(100000, '\x80'), unbounded, "key") == "key must be at most 64 characters");
	const Json large = Json::parse(R"({"type": "string", "pattern": "(", "maxLength": 100000})");
	CHECK(validate(std::string(100000, '9'), large, "key") == "key must be at most 64 characters");
	const Json digits = Json::parse(R"({"type": "string", "pattern": "^[0-9]+$"})");
	CHECK(validate(std::string(64, '9'), digits).empty());
	CHECK(validate(std::string(65, '9'), digits) == "parameters must be at most 64 characters");
	// Without a pattern, a string may be as long as its maxLength says, or of any length.
	CHECK(validate(std::string(100000, 'a'), Json::parse(R"({"type": "string", "maxLength": 100000})")).empty());
	CHECK(validate(std::string(100000, 'a'), Json::parse(R"({"type": "string"})")).empty());

	// The Lua API reference and the MCP tool catalogue show the limit, the one validate checks.
	CHECK(schemaType(bounded) == "string matching `(`, at most 27 characters");
	CHECK(schemaType(shortName) == "string of at most 3 characters");
	CHECK(schemaType(large) == "string matching `(`, at most 64 characters");
	// A type list shows them too.
	CHECK(schemaType(Json::parse(R"({"type": ["string", "null"], "pattern": "^a$", "maxLength": 5})")) ==
		"string or null matching `^a$`, at most 5 characters");
	CHECK(schemaType(Json::parse(R"({"type": ["string", "null"], "maxLength": 5})")) ==
		"string or null of at most 5 characters");
	CHECK(schemaType(Json::parse(R"({"type": ["string", "null"]})")) == "string or null");

	// additionalProperties as a schema: a map whose members all fit it.
	const Json map = Json::parse(R"({"type": "object", "additionalProperties": {"type": "boolean"}})");
	CHECK(validate(Json::parse(R"({"a": true, "b": false})"), map).empty());
	CHECK(validate(Json::parse(R"({"a": true, "b": 1})"), map) == "parameters.b must be boolean");
}

namespace
{
	// The schemas validate checks values from outside against that a test can reach: every command's parameters and
	// result, and every user setting.
	std::vector<std::pair<std::string, Json>> checkedSchemas(const Engine& engine)
	{
		std::vector<std::pair<std::string, Json>> schemas;
		for (const CommandInfo& info : engine.commands())
		{
			schemas.emplace_back(info.name + " parameters", info.parameters);
			schemas.emplace_back(info.name + " result", info.result);
		}
		for (const settings::Definition& definition : settings::userFormat().definitions)
			schemas.emplace_back("setting " + definition.key, definition.schema);
		return schemas;
	}

}

TEST_CASE("every pattern in a command's or setting's schema comes with a maxLength within the ceiling", "[unit]")
{
	// validate matches a pattern only on strings within their maxLength, since matching may recurse once per
	// character and a long string from an MCP client or a Lua script overflowed the stack (#1059).
	const Engine engine;
	int patterns = 0;
	std::vector<std::string> unbounded;
	for (const auto& [where, schema] : checkedSchemas(engine))
		countPatterns(schema, patterns, unbounded, where);
	CHECK(patterns > 0); // the editors' names at least
	CHECK(unbounded == std::vector<std::string>());
}

TEST_CASE("properties that the schema doesn't name are checked against additionalProperties", "[unit]")
{
	const Json schema = Json::parse(R"({"type": "object", "properties": {"name": {"type": "string"}},
		"additionalProperties": {"type": "object", "properties": {"size": {"type": "number"}}}})");
	CHECK(validate(Json::parse(R"({"name": "a", "left": {"size": 240}, "right": {}})"), schema).empty());
	CHECK(validate(Json::parse(R"({"left": 3})"), schema) == "parameters.left must be object");
	CHECK(validate(Json::parse(R"({"left": {"size": "big"}})"), schema) == "parameters.left.size must be number");
}

TEST_CASE("numbers are checked against the schema's minimum and maximum", "[unit]")
{
	const Json schema = Json::parse(R"({"type": "number", "minimum": 0.5, "maximum": 4})");
	CHECK(validate(0.5, schema, "scale").empty());
	CHECK(validate(4, schema, "scale").empty());
	CHECK(validate(0.25, schema, "scale") == "scale must be at least 0.5");
	CHECK(validate(5, schema, "scale") == "scale must be at most 4");
	CHECK(validate("big", Json::parse(R"({"minimum": 1})"), "name").empty()); // only numbers have a minimum
}

// JSON has no NaN, but an in-process client (Lua's 0/0) can send one: every comparison with it is false, so a check
// written as "less than the minimum" lets it through (#1131).
TEST_CASE("a NaN is outside every minimum and maximum", "[unit]")
{
	const double nan = std::numeric_limits<double>::quiet_NaN();
	CHECK(validate(nan, Json::parse(R"({"exclusiveMinimum": 0})")) == "parameters must be more than 0");
	CHECK(validate(nan, Json::parse(R"({"exclusiveMaximum": 1})")) == "parameters must be less than 1");
	CHECK(validate(nan, Json::parse(R"({"type": "number", "minimum": 0.5, "maximum": 4})"), "scale") ==
		"scale must be at least 0.5");
	CHECK(validate(nan, Json::parse(R"({"type": "number", "minimum": 0.5})"), "scale") == "scale must be at least 0.5");
	CHECK(validate(nan, Json::parse(R"({"type": "number", "maximum": 4})"), "scale") == "scale must be at most 4");
	CHECK(validate(nan, Json::parse(R"({"type": "number"})"), "scale") == "scale must be a finite number");
	for (const double number : {nan, std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()})
		for (const char* bound : {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum"})
			CHECK(!validate(number, {{"type", "number"}, {bound, 0}}).empty());
}

TEST_CASE("infinities report the bound on their side or require a finite number", "[unit]")
{
	const double infinity = std::numeric_limits<double>::infinity();
	for (const auto& [lower, message] :
		{std::pair{"minimum", "scale must be at least 0"}, std::pair{"exclusiveMinimum", "scale must be more than 0"}})
	{
		const Json schema = {{lower, 0}};
		CHECK(validate(-infinity, schema, "scale") == message);
		CHECK(validate(infinity, schema, "scale") == "scale must be a finite number");
		for (const auto& [upper, upperMessage] : {std::pair{"maximum", "scale must be at most 1"},
				 std::pair{"exclusiveMaximum", "scale must be less than 1"}})
		{
			Json range = schema;
			range[upper] = 1;
			CHECK(validate(infinity, range, "scale") == upperMessage);
			CHECK(validate(-infinity, range, "scale") == message);
		}
	}
	for (const auto& [upper, message] :
		{std::pair{"maximum", "scale must be at most 1"}, std::pair{"exclusiveMaximum", "scale must be less than 1"}})
	{
		const Json schema = {{upper, 1}};
		CHECK(validate(infinity, schema, "scale") == message);
		CHECK(validate(-infinity, schema, "scale") == "scale must be a finite number");
	}
	CHECK(validate(infinity, {{"type", "number"}}, "scale") == "scale must be a finite number");
	CHECK(validate(-infinity, {{"type", "number"}}, "scale") == "scale must be a finite number");
}

TEST_CASE("schema references describe every enforced bound", "[unit]")
{
	CHECK(schemaType(Json::parse(R"({"type":"string","minLength":1,"maxLength":3})")) ==
		"string of at most 3 characters, at least 1 character");
	CHECK(schemaType(Json::parse(R"({"type":"array","items":{"type":"integer"},"minItems":1,"maxItems":4})")) ==
		"array of integer, at least 1 item, at most 4 items");
	CHECK(schemaType(Json::parse(R"({"type":"number","minimum":0,"maximum":1})")) == "number, at least 0, at most 1");
	CHECK(schemaType(Json::parse(R"({"type":"number","exclusiveMinimum":0,"exclusiveMaximum":1})")) ==
		"number, more than 0, less than 1");
	CHECK(schemaType(Json::parse(R"({"type":"string","enum":["a","b"],"minLength":1})")) ==
		"one of \"a\" | \"b\", at least 1 character");
}

TEST_CASE("invalid schema patterns return a validation error", "[unit]")
{
	CHECK_THAT(validate("abc", Json::parse(R"({"type":"string","pattern":"("})")),
		ContainsSubstring("invalid schema pattern"));
	CHECK(validate("abc", {{"type", "string"}, {"maxLength", std::numeric_limits<size_t>::max()}}).empty());
}

TEST_CASE("the schema's minLength, minItems, maxItems and exclusive bounds are checked", "[unit]")
{
	// Schemas declare them and MCP clients see them, so validate checks them rather than every command (#1159).
	const Json name = Json::parse(R"({"type": "string", "minLength": 2})");
	CHECK(validate("ab", name, "name").empty());
	CHECK(validate("\xC3\xA4\xC3\xB6", name, "name").empty()); // characters, not bytes
	CHECK(validate("a", name, "name") == "name must be at least 2 characters");
	CHECK(validate("\xC3\xA4", name, "name") == "name must be at least 2 characters"); // 2 bytes, 1 character
	CHECK(validate("", Json::parse(R"({"type": "string", "minLength": 1})"), "name") ==
		"name must be at least 1 character");
	CHECK(validate(Json(3), Json::parse(R"({"minLength": 2})")).empty()); // only strings

	const Json ids = Json::parse(R"({"type": "array", "items": {"type": "integer"}, "minItems": 1, "maxItems": 2})");
	CHECK(validate(Json::array({1}), ids, "tracks").empty());
	CHECK(validate(Json::array({1, 2}), ids, "tracks").empty());
	CHECK(validate(Json::array(), ids, "tracks") == "tracks must have at least 1 item");
	CHECK(validate(Json::array({1, 2, 3}), ids, "tracks") == "tracks must have at most 2 items");
	CHECK(validate(Json::array(), Json::parse(R"({"type": "array", "minItems": 2})"), "tracks") ==
		"tracks must have at least 2 items");
	CHECK(validate(Json::array({1, 2}), Json::parse(R"({"type": "array", "maxItems": 1})"), "tracks") ==
		"tracks must have at most 1 item");
	CHECK(validate("abc", Json::parse(R"({"maxItems": 1})")).empty()); // only arrays

	const Json seconds = Json::parse(R"({"type": "number", "exclusiveMinimum": 0, "exclusiveMaximum": 1})");
	CHECK(validate(0.5, seconds, "seconds").empty());
	CHECK(validate(0, seconds, "seconds") == "seconds must be more than 0");
	CHECK(validate(-1, seconds, "seconds") == "seconds must be more than 0");
	CHECK(validate(1, seconds, "seconds") == "seconds must be less than 1");
	CHECK(validate("big", seconds, "seconds") == "seconds must be number");
	CHECK(validate("big", Json::parse(R"({"exclusiveMinimum": 1})")).empty()); // only numbers
}

TEST_CASE("schema uniqueBy refuses a repeated property among the items", "[unit]")
{
	const Json byController = Json::parse(R"({"type": "array", "uniqueBy": "controller"})");
	const Json first = {{"controller", 1}, {"mergeMode", "average"}};
	const Json second = {{"controller", 2}, {"mergeMode", "average"}};
	CHECK(validate(Json::array({first, second}), byController, "controllers").empty());
	CHECK(validate(Json::array({first, {{"controller", 1}, {"mergeMode", "modulation"}}}), byController,
			  "controllers") == "controllers[1] lists controller 1 more than once");
	CHECK(validate(Json::array({first, "not an object", {{"other", 3}}}), byController, "controllers").empty());
	CHECK(validate("not an array", byController, "controllers") == "controllers must be array");

	// Several properties together are unique: a missing string counts as empty.
	const Json byFolderAndName = Json::parse(R"({"type": "array", "uniqueBy": ["folder", "name"],
		"items": {"type": "object", "properties": {"folder": {"type": "string"}, "name": {"type": "string"}}}})");
	CHECK(validate(
		Json::array({{{"folder", "A"}, {"name", "X"}}, {{"folder", "B"}, {"name", "X"}}}), byFolderAndName, "snapshots")
			.empty());
	CHECK(validate(Json::array({{{"name", "X"}}, {{"name", "X"}, {"folder", ""}}}), byFolderAndName, "snapshots") ==
		"snapshots[1] lists folder, name more than once");
	CHECK(validate(
		Json::array({{{"folder", "A"}, {"name", "X"}}, {{"folder", "A"}, {"name", "Y"}}}), byFolderAndName, "snapshots")
			.empty());
}

TEST_CASE("every keyword in a command's or setting's schema is one validate checks", "[unit]")
{
	// MCP clients and Lua scripts rely on what a schema declares, so a keyword validate doesn't know would be a
	// promise nothing keeps (#1159).
	const Engine engine;
	std::vector<std::string> unchecked;
	for (const auto& [where, schema] : checkedSchemas(engine))
		uncheckedKeywords(schema, unchecked, where);
	CHECK(unchecked == std::vector<std::string>());
}

TEST_CASE("schema guards detect unbounded patterns and unsupported keywords", "[unit]")
{
	for (const Json& schema : {Json{{"pattern", "a"}}, Json{{"pattern", "a"}, {"maxLength", 65}}})
	{
		int patterns = 0;
		std::vector<std::string> unbounded;
		countPatterns(schema, patterns, unbounded, "test");
		CHECK(patterns == 1);
		CHECK(unbounded == std::vector<std::string>{"test"});
	}
	for (const Json& schema : {Json{{"format", "uri"}}, Json{{"anyOf", Json::array()}}, Json{{"minItems", -1}},
			 Json{{"minItems", 1.5}}, Json{{"exclusiveMinimum", true}}})
	{
		std::vector<std::string> unchecked;
		uncheckedKeywords(schema, unchecked, "test");
		CAPTURE(schema);
		CHECK(unchecked.size() == 1);
	}
}
