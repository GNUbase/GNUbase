// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/engine.h"
#include "scripting/runtime.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::CommandContext;
using gnubase::engine::Engine;
using gnubase::engine::Json;
using gnubase::scripting::Runtime;
using gnubase::scripting::Trust;

namespace
{
	// fake.echo returns its parameters; fake.emit announces fake.changed with its parameters, and fake.other an event
	// of its own name.
	void registerTestCommands(Engine& engine)
	{
		const Json anything = Json{{"type", "object"}};
		engine.registerCommand({"fake.echo", 1, "Returns its parameters.", anything, anything, true},
			[](CommandContext& context) { return context.parameters(); });
		engine.registerCommand({"fake.emit", 1, "Announces fake.changed.", anything, Json::object(), false},
			[](CommandContext& context)
			{
				context.emit("fake.changed", context.parameters());
				return Json::object();
			});
		engine.registerCommand({"fake.other", 1, "Announces fake.other.", anything, Json::object(), false},
			[](CommandContext& context)
			{
				context.emit("fake.other", Json::object());
				return Json::object();
			});
	}

	// Runs code and fails the test with Lua's message if it raises an error.
	void run(Runtime& lua, const std::string& code)
	{
		const std::optional<std::string> error = lua.run(code, "test");
		INFO(error.value_or(""));
		CHECK(!error.has_value());
	}
}

TEST_CASE("Lua calls engine commands through functions generated from the registry", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	run(lua, "print(gnubase.engine.version().version)");
	CHECK(output.str() == std::string(GNUBASE_VERSION) + "\n");

	// Every command has its function, and the registry's documentation is one call away.
	run(lua, R"(
		local count = 0
		for _, command in ipairs(gnubase.engine.commands().commands) do
			local area, name = command.name:match("^(%w+)%.(%w+)$")
			assert(type(gnubase[area][name]) == "function", command.name)
			count = count + 1
		end
		assert(count > 10)
	)");
}

TEST_CASE("a failed command raises a Lua error with the reason", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	const std::optional<std::string> error = lua.run("gnubase.track.add{type = 'nonsense'}", "add.lua");
	REQUIRE(error.has_value());
	CHECK_THAT(error.value_or(""), ContainsSubstring("parameters.type"));
	CHECK_THAT(error.value_or(""), ContainsSubstring("add.lua:1"));

	run(lua, R"(
		local ok, message = pcall(gnubase.track.add, {type = "nonsense"})
		assert(not ok and message:find("parameters.type", 1, true), message)
	)");
	CHECK_THAT(lua.run("error('stop here')", "stop.lua").value_or(""), ContainsSubstring("stop.lua:1: stop here"));
	CHECK_THAT(lua.run("this is not Lua", "syntax.lua").value_or(""), ContainsSubstring("syntax.lua:1"));
}

TEST_CASE("values travel between Lua tables and JSON", "[unit]")
{
	Engine engine;
	registerTestCommands(engine);
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	run(lua, R"(
		local result = gnubase.fake.echo{
			integer = 42, number = 0.25, text = "hello", yes = true, no = false,
			list = {1, 2, 3}, nested = {inner = {deeper = "x"}}, empty = {}
		}
		assert(math.type(result.integer) == "integer" and result.integer == 42)
		assert(math.type(result.number) == "float" and result.number == 0.25)
		assert(result.text == "hello" and result.yes == true and result.no == false)
		assert(#result.list == 3 and result.list[3] == 3)
		assert(result.nested.inner.deeper == "x")
		assert(next(result.empty) == nil)
		assert(#gnubase.fake.echo{list = {gnubase.null, gnubase.null, 3}}.list == 3)
		assert(gnubase.fake.echo{list = {gnubase.null, 2}}.list[1] == nil)
	)");

	const std::optional<std::string> cycle = lua.run("local t = {}; t.self = t; gnubase.fake.echo(t)", "cycle.lua");
	CHECK_THAT(cycle.value_or(""), ContainsSubstring("too deep"));
	CHECK_THAT(
		lua.run("gnubase.fake.echo{f = print}", "function.lua").value_or(""), ContainsSubstring("can't be sent"));
}

TEST_CASE("Lua cannot scrub with zero, negative or non-finite seconds", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	run(lua, R"(
		for _, seconds in ipairs({0, -1, 0/0, math.huge, -math.huge}) do
			local ok, message = pcall(gnubase.audition.scrub, {media = 1, position = 0, seconds = seconds})
			assert(not ok and message:find("parameters.seconds", 1, true), message)
		end
	)");
}

TEST_CASE("an empty Lua table is an empty list where a command takes a list", "[unit]")
{
	Engine engine;
	const Json list = {
		{"type", "array"}, {"items", {{"type", "object"}, {"properties", {{"tags", {{"type", "array"}}}}}}}};
	Json seen;
	engine.registerCommand({"fake.lists", 1, "Takes lists.",
							   {{"type", "object"}, {"properties", {{"items", list}, {"other", {{"type", "object"}}}}}},
							   Json::object(), true},
		[&seen](CommandContext& context)
		{
			seen = context.parameters();
			return Json::object();
		});
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	run(lua, "gnubase.fake.lists{items = {{tags = {}}, {}}, other = {}}");
	CHECK(seen == Json{{"items", {{{"tags", Json::array()}}, Json::object()}}, {"other", Json::object()}});
	run(lua, "gnubase.fake.lists{items = {}}");
	CHECK(seen == Json{{"items", Json::array()}});
}

TEST_CASE("Lua handles engine events and waits for them", "[unit]")
{
	Engine engine;
	registerTestCommands(engine);
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	run(lua, R"(
		local seen = {}
		gnubase.on("fake.changed", function(event) seen[#seen + 1] = event.data.value end)
		gnubase.fake.emit{value = 1}
		gnubase.fake.emit{value = 2}
		assert(#seen == 2 and seen[1] == 1 and seen[2] == 2)

		-- The same events wait to be taken.
		local event = gnubase.waitFor("fake.changed", 0)
		assert(event.name == "fake.changed" and event.data.value == 1)
		assert(#gnubase.events() == 1) -- the second one
		assert(gnubase.waitFor("fake.changed", 0.01) == nil)
	)");

	// gnubase.off unsubscribes a handler, also from inside one, while the others still get the event.
	run(lua, R"(
		local seen = {}
		local first = function(event) seen[#seen + 1] = "first" end
		local once
		once = function(event)
			seen[#seen + 1] = "once"
			gnubase.off("fake.changed", once)
		end
		local last = function(event) seen[#seen + 1] = "last" end
		gnubase.on("fake.changed", first)
		gnubase.on("fake.changed", once)
		gnubase.on("fake.changed", last)
		gnubase.fake.emit{value = 1}
		assert(table.concat(seen, ",") == "first,once,last", table.concat(seen, ","))
		gnubase.off("fake.changed", first)
		gnubase.off("fake.changed", first) -- once more does nothing
		gnubase.off("other.changed", last) -- nor for an event it isn't registered for
		gnubase.fake.emit{value = 2}
		assert(table.concat(seen, ",") == "first,once,last,last", table.concat(seen, ","))
		gnubase.events()
	)");

	// Coroutines can call commands as well.
	run(lua, R"(
		local version = coroutine.wrap(function() return gnubase.engine.version().version end)
		assert(version() == gnubase.engine.version().version)
	)");
}

TEST_CASE("untrusted scripts have no access to files, processes or bytecode", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Untrusted, output);
	run(lua, R"(
		assert(io == nil and os == nil and debug == nil and package == nil and require == nil)
		assert(dofile == nil and loadfile == nil)
		assert(load("return 1 + 1")() == 2)
		assert(load(string.dump(function() end)) == nil) -- no binary chunks
		assert(gnubase.engine.version().version)
	)");

	Runtime trusted(engine, Trust::Trusted, output);
	run(trusted, "assert(io and os and os.exit == nil)"); // os.exit would skip the engine's shutdown
}

TEST_CASE("a time limit stops scripts that run too long", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Untrusted, output);
	lua.setTimeLimit(std::chrono::milliseconds(100));
	CHECK_THAT(lua.run("while true do end", "loop.lua").value_or(""), ContainsSubstring("ran longer than"));
	CHECK_THAT(lua.run("coroutine.wrap(function() while true do end end)()", "coroutine.lua").value_or(""),
		ContainsSubstring("ran longer than"));
	run(lua, "assert(gnubase.engine.version())"); // each run gets the full time again
}

TEST_CASE("a time limit stops scripts that wait for an event", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Untrusted, output);
	lua.setTimeLimit(std::chrono::milliseconds(100));
	const auto start = std::chrono::steady_clock::now();
	for (const char* const code : {"gnubase.waitFor('no.such', 3600)", "while true do gnubase.waitFor('no.such') end",
			 "while true do pcall(gnubase.waitFor, 'no.such', 3600) end",
			 "coroutine.wrap(function() gnubase.waitFor('no.such', 3600) end)()"})
	{
		CAPTURE(code);
		CHECK_THAT(lua.run(code, "waits.lua").value_or(""), ContainsSubstring("ran longer than 100 ms"));
	}
	CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(9)); // before a default waitFor ends

	// The next run starts afresh. Its limit is long, so that a busy machine doesn't reach it.
	lua.setTimeLimit(std::chrono::minutes(1));
	run(lua, "assert(gnubase.waitFor('no.such', 0.01) == nil)");

	// A late wait that may go on lasts as long as it was asked to.
	int asked = 0;
	lua.setTimeLimit(std::chrono::milliseconds(20),
		[&asked]
		{
			++asked;
			return true;
		});
	run(lua, "assert(gnubase.waitFor('no.such', 0.2) == nil)");
	CHECK(asked >= 1);
}

TEST_CASE("a time limit asks whether a late script keeps running, and ends with the run", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	int asked = 0;
	lua.setTimeLimit(std::chrono::milliseconds(20), [&asked] { return ++asked < 3; });
	CHECK_THAT(lua.run("while true do end", "loop.lua").value_or(""), ContainsSubstring("ran longer than"));
	CHECK(asked == 3);
	CHECK(!lua.running());

	// Without a limit, code that runs later isn't stopped, also in a coroutine that the limited run made.
	run(lua, "late = coroutine.wrap(function() local t = os.clock() + 0.1 while os.clock() < t do end end)");
	lua.setTimeLimit(std::chrono::milliseconds(0));
	run(lua, "local t = os.clock() + 0.1 while os.clock() < t do end late()");
	CHECK(asked == 3);
}

TEST_CASE("a late script that was stopped can't catch the error and go on", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Untrusted, output);
	int asked = 0;
	lua.setTimeLimit(std::chrono::milliseconds(20),
		[&asked]
		{
			++asked;
			return false;
		});
	// The error comes inside the pcall, which catches it: it comes again right after, without asking.
	CHECK_THAT(lua.run("while true do pcall(function() while true do end end) end", "catches.lua").value_or(""),
		ContainsSubstring("ran longer than"));
	CHECK(asked == 1);
	// Also when the pcall loop runs in a coroutine other than the one that was late.
	asked = 0;
	CHECK_THAT(lua.run(R"(coroutine.wrap(function()
		local late = coroutine.create(function() while true do end end)
		while true do pcall(function() coroutine.resume(late) while true do end end) end
	end)())",
					  "resumes.lua")
				   .value_or(""),
		ContainsSubstring("ran longer than"));
	CHECK(asked == 1);
	run(lua, "local caught = pcall(function() end) assert(caught)"); // the next run starts afresh
	CHECK(asked == 1);
}

TEST_CASE("code runs in an environment of its own that reads the globals it doesn't have", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	run(lua, "shared = 1");
	const int environment = lua.newEnvironment();
	const auto inside = [&lua, environment](const std::string& code)
	{
		const std::optional<std::string> error = lua.run(code, "inside", environment);
		INFO(error.value_or(""));
		CHECK(!error.has_value());
	};
	inside("shared = 2; own = 3; assert(gnubase.engine.version())");
	inside("assert(shared == 2 and own == 3 and _G.shared == 1)"); // kept from run to run
	run(lua, "assert(shared == 1 and own == nil)");
	CHECK(lua.newEnvironment() != environment);
}

TEST_CASE("Lua calls functions that C++ adds next to the commands, and takes events when asked", "[unit]")
{
	Engine engine;
	registerTestCommands(engine);
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	lua.addFunction(
		"fake.twice", [](const Json& parameters) { return Json{{"value", 2 * parameters.at("value").get<int>()}}; });
	lua.addFunction("fake.picture",
		[](const Json& /*parameters*/) { return Json::binary(std::vector<uint8_t>{0x89, 'P', 'N', 'G', 0}); });
	lua.addFunction(
		"fake.broken", [](const Json& /*parameters*/) -> Json { throw std::invalid_argument("no such element"); });
	run(lua, R"(
		assert(gnubase.fake.twice{value = 21}.value == 42)
		assert(gnubase.fake.echo{value = 1}.value == 1) -- the area's commands stay
		assert(gnubase.fake.picture() == "\x89PNG\0") -- binary results, such as screenshots, are strings
		local ok, message = pcall(gnubase.fake.broken)
		assert(not ok and message:find("no such element", 1, true), message)
	)");
	CHECK_THROWS_AS(lua.addFunction("fake.echo", [](const Json& parameters) { return parameters; }), std::logic_error);

	// Code that doesn't run, such as the UI's handlers, gets the events that arrived since when asked.
	run(lua, R"(
		seen = {}
		gnubase.on("fake.changed", function(event) seen[#seen + 1] = event.data.value end)
	)");
	REQUIRE(gnubase::engine::Client(engine).call("fake.emit", {{"value", 7}}).ok());
	REQUIRE(gnubase::engine::Client(engine).call("fake.emit", {{"value", 8}}).ok());
	bool handled = false;
	CHECK_FALSE(lua.dispatchEvents(&handled).has_value());
	CHECK(handled); // so the UI draws what the handlers changed
	run(lua, "assert(#seen == 2 and seen[1] == 7 and seen[2] == 8)");
	CHECK_FALSE(lua.dispatchEvents(&handled).has_value());
	CHECK(!handled); // nothing arrived
	run(lua, "gnubase.on('fake.changed', function() error('broken handler') end)");
	REQUIRE(gnubase::engine::Client(engine).call("fake.emit", {{"value", 9}}).ok());
	CHECK_THAT(lua.dispatchEvents(&handled).value_or(""), ContainsSubstring("broken handler"));
	CHECK(handled);
}

TEST_CASE("gnubase.later runs what a script puts off, in their order, once the UI runs it", "[unit]")
{
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);

	// A runtime that nothing runs them for, such as a script's that no UI drives, says so instead of queueing a
	// function that never runs.
	const std::optional<std::string> error = lua.run("gnubase.later(function() end)", "test");
	CHECK_THAT(error.value_or(""), ContainsSubstring("needs the UI"));

	lua.setRunsLater(true); // the UI's steps run them (app/appui.cpp)
	run(lua, R"(
		ran = {}
		gnubase.later(function() ran[#ran + 1] = "first" end)
		-- One that fails doesn't keep the ones after it from running.
		gnubase.later(function() ran[#ran + 1] = "second"; error("the second failed") end)
		gnubase.later(function() ran[#ran + 1] = "third" end)
		-- One that puts off another runs in the next call.
		gnubase.later(function()
			ran[#ran + 1] = "fourth"
			gnubase.later(function() ran[#ran + 1] = "fifth" end)
		end)
		assert(#ran == 0) -- not while the script runs
	)");
	bool ran = false;
	CHECK_THAT(lua.runLater(&ran).value_or(""), ContainsSubstring("the second failed"));
	CHECK(ran);
	run(lua, "assert(table.concat(ran, ',') == 'first,second,third,fourth')");
	ran = false;
	CHECK_FALSE(lua.runLater(&ran).has_value());
	CHECK(ran);
	run(lua, "assert(table.concat(ran, ',') == 'first,second,third,fourth,fifth')");
	ran = false;
	CHECK_FALSE(lua.runLater(&ran).has_value());
	CHECK(!ran); // nothing left
}

TEST_CASE("an event waits until the handlers of the one before it are done", "[unit]")
{
	// A handler that calls a command or a function in its middle, as documents do for a text, goes on with what its
	// event said: a newer event handled meanwhile would be overwritten with that, for good.
	Engine engine;
	registerTestCommands(engine);
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	lua.addFunction("fake.text", [](const Json& parameters) { return parameters; });
	run(lua, R"(
		steps, shown, second = {}, nil, {}
		function first(event)
			local value = event.data.value
			steps[#steps + 1] = "begin " .. value
			gnubase.fake.echo{value = value}
			shown = gnubase.fake.text{value = value}.value
			steps[#steps + 1] = "end " .. value
		end
		gnubase.on("fake.changed", first)
		gnubase.on("fake.changed", function(event) second[#second + 1] = event.data.value end)
	)");
	REQUIRE(gnubase::engine::Client(engine).call("fake.emit", {{"value", 1}}).ok());
	REQUIRE(gnubase::engine::Client(engine).call("fake.emit", {{"value", 2}}).ok());
	bool handled = false;
	CHECK_FALSE(lua.dispatchEvents(&handled).has_value());
	CHECK(handled);
	run(lua, R"(
		assert(table.concat(steps, ", ") == "begin 1, end 1, begin 2, end 2", table.concat(steps, ", "))
		assert(shown == 2, shown)
		assert(table.concat(second, ", ") == "1, 2", table.concat(second, ", "))
		gnubase.off("fake.changed", first)
		gnubase.events()
	)");

	// So do the events of a command that the handler sends, which it can wait for all the same. The handlers get them
	// with the script's next command.
	run(lua, R"(
		local seen = {}
		second = {}
		local function sends(event)
			seen[#seen + 1] = event.data.value
			if event.data.value == 1 then
				gnubase.fake.emit{value = 2}
				assert(gnubase.waitFor("fake.changed", 0).data.value == 1)
				assert(gnubase.waitFor("fake.changed", 0).data.value == 2)
				assert(#seen == 1)
			end
		end
		gnubase.on("fake.changed", sends)
		gnubase.fake.emit{value = 1}
		assert(table.concat(seen, ", ") == "1", table.concat(seen, ", "))
		gnubase.fake.echo{}
		assert(table.concat(seen, ", ") == "1, 2", table.concat(seen, ", "))
		assert(table.concat(second, ", ") == "1, 2", table.concat(second, ", "))
		gnubase.off("fake.changed", sends)
	)");

	// A handler that fails keeps none of the later events from theirs.
	run(lua, R"(
		second = {}
		gnubase.on("fake.changed", function(event) if event.data.value == 1 then error("broken handler") end end)
	)");
	REQUIRE(gnubase::engine::Client(engine).call("fake.emit", {{"value", 1}}).ok());
	REQUIRE(gnubase::engine::Client(engine).call("fake.emit", {{"value", 2}}).ok());
	CHECK_THAT(lua.dispatchEvents().value_or(""), ContainsSubstring("broken handler"));
	CHECK_FALSE(lua.dispatchEvents().has_value());
	run(lua, R"(assert(table.concat(second, ", ") == "1, 2", table.concat(second, ", ")))");
}

TEST_CASE("a handler whose own command causes its event again ends neither a step nor a command", "[unit]")
{
	Engine engine;
	registerTestCommands(engine);
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	run(lua, R"(
		count = 0
		again = function(event)
			count = count + 1
			assert(count < 1000, "the handler is called for good")
			gnubase.fake.emit{}
		end
		gnubase.on("fake.changed", again)
	)");
	CHECK(!lua.eventsLeft());
	REQUIRE(gnubase::engine::Client(engine).call("fake.emit", Json::object()).ok());
	CHECK(lua.eventsLeft());
	// Each step returns after the event that was there, and the next one goes on with the one it caused.
	for (int step = 1; step <= 3; ++step)
	{
		CHECK_FALSE(lua.dispatchEvents().has_value());
		CHECK(lua.eventsLeft());
		run(lua, "assert(count == " + std::to_string(step) + ", count)");
	}
	// So does each command that a script sends, and a wait goes on with them until its time is up or its event came.
	run(lua, R"(
		gnubase.fake.echo{}
		assert(count == 4, count)
		local sent = false
		gnubase.on("fake.changed", function()
			if count == 10 and not sent then
				sent = true
				gnubase.fake.other{}
			end
		end)
		assert(gnubase.waitFor("fake.other", 60), "no fake.other")
		assert(count == 10, count)
		gnubase.off("fake.changed", again)
		gnubase.fake.echo{}
	)");
	CHECK(!lua.eventsLeft());
}

TEST_CASE("a run inside a run leaves the test cases to the outermost one", "[unit]")
{
	// As when a Lua UI test runs a user script, which the UI runs in the same runtime (#209).
	Engine engine;
	std::ostringstream output;
	Runtime lua(engine, Trust::Trusted, output);
	lua.addFunction("fake.run",
		[&lua](const Json& parameters)
		{
			const std::optional<std::string> error = lua.run(parameters.at("code").get<std::string>(), "inner");
			return Json{{"error", error.value_or("")}};
		});
	run(lua, R"lua(
		local test = gnubase.test
		test.case("runs code inside a test case", function()
			test.equal(gnubase.fake.run{code = "inner = 1"}.error, "")
			test.equal(inner, 1)
			test.ok(gnubase.fake.run{code = "error('inside')"}.error:find("inside", 1, true))
		end)
		assert(gnubase.fake.run{code = "outer = 1"}.error == "")
	)lua");
	CHECK_THAT(output.str(), ContainsSubstring("1..1\nok 1 - runs code inside a test case"));
}
