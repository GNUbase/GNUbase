// SPDX-License-Identifier: GPL-3.0-or-later
// The Remote Control Editor (#194, reference manual pp. 1083-1087, docs/features/remote-control-editor.md):
// remoteControlEditor.get reads a plugin's assignable parameters, the hardware types and its factory layout;
// remoteControlEditor.set saves layouts of pages and cells, and remoteControlEditor.reset goes back to the factory
// layouts.
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	// The events the last command announced, which Client keeps queued.
	std::vector<Event> takeEvents(Client& client)
	{
		std::vector<Event> events;
		while (const std::optional<Message> message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				events.push_back(*event);
		return events;
	}

	// An audio track with the built-in gain and pan processor in its first insert.
	struct Plugin
	{
		explicit Plugin(Client& client)
		{
			const Json added = run(client, "track.add", {{"type", "audio"}});
			channel = added.at("channel").at("id").get<ObjectId>();
			slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}})
					   .at("slot")
					   .at("id")
					   .get<ObjectId>();
		}

		ObjectId channel = 0;
		ObjectId slot = 0;
	};

	Json control(const Json& parameter, const char* type, bool invert = false)
	{
		return {{"parameter", parameter}, {"type", type}, {"invert", invert}, {"hideWhenInactive", false}};
	}

	Json cell(const std::string& longName, const std::string& shortName, const std::string& tiny, const Json& knob,
		const Json& switches = Json::array())
	{
		return {{"label", {{"long", longName}, {"short", shortName}, {"tiny", tiny}}}, {"knob", knob},
			{"switches", switches}};
	}

	// A one-page Mackie Control layout with two cells; the first knob is assigned to the plugin's first parameter.
	Json layoutFor(Client& client, const Plugin& plugin)
	{
		const Json parameters = run(client, "remoteControlEditor.get", {{"slot", plugin.slot}}).at("parameters");
		REQUIRE(!parameters.empty());
		Json cells = Json::array();
		cells.push_back(cell("Level", "Level", "Lvl", control(parameters[0].at("id"), "ledRing"),
			Json::array({control(Json(nullptr), "momentary", true)})));
		cells.push_back(
			cell("", "", "", control(Json(nullptr), "standard"), Json::array({control(Json(nullptr), "smartSwitch")})));
		return {{"hardware", "mackieControl"}, {"pages", Json::array({Json{{"cells", std::move(cells)}}})}};
	}
}

TEST_CASE("remoteControlEditor.get describes a plugin's parameters and its factory layout", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Plugin plugin(client);
	const Json state = run(client, "remoteControlEditor.get", {{"slot", plugin.slot}});
	CHECK(state.at("plugin") == "builtin:gainPan");
	CHECK(!state.at("name").get<std::string>().empty());
	const Json& parameters = state.at("parameters");
	REQUIRE(!parameters.empty());
	CHECK(!parameters[0].at("name").get<std::string>().empty());
	CHECK(state.at("hardware") == Json::array({Json{{"id", "mackieControl"}, {"name", "Mackie Control"}}}));
	CHECK(state.at("layouts").empty());

	const Json& factory = state.at("factory");
	REQUIRE(factory.size() == 1);
	CHECK(factory[0].at("hardware") == "mackieControl");
	const Json& pages = factory[0].at("pages");
	REQUIRE(pages.size() == 1);
	const Json& cells = pages[0].at("cells");
	REQUIRE(cells.size() == 8);
	CHECK(cells[0].at("label").at("long") == parameters[0].at("name"));
	CHECK(cells[0].at("label").at("short") == "");
	CHECK(cells[0].at("knob") == control(parameters[0].at("id"), "standard"));
	CHECK(cells[0].at("switches").empty());
	if (parameters.size() < 8)
	{
		CHECK(cells.back().at("label").at("long") == "");
		CHECK(cells.back().at("knob") == control(Json(nullptr), "standard"));
	}

	// A slot that isn't there, and a channel without a hosted instrument, are refused.
	CHECK_THAT(reject(client, "remoteControlEditor.get", {{"slot", 999999}}), ContainsSubstring("999999"));
	CHECK_THAT(
		reject(client, "remoteControlEditor.get", {{"slot", plugin.channel}}), ContainsSubstring("hosted instrument"));
}

TEST_CASE("remoteControlEditor.set saves layouts, checks them and reset goes back to the factory", "[unit]")
{
	const gnubase::test::TempDir dir;
	Json savedLayout;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Plugin plugin(client);
		const Json before = run(client, "remoteControlEditor.get", {{"slot", plugin.slot}});
		savedLayout = layoutFor(client, plugin);

		takeEvents(client);
		const Json saved =
			run(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({savedLayout})}});
		CHECK(saved.at("layouts") == Json::array({savedLayout}));
		CHECK(saved.at("factory") == before.at("factory"));
		const std::vector<Event> events = takeEvents(client);
		REQUIRE(events.size() == 1);
		CHECK(events[0].name == "remoteControlEditor.changed");
		CHECK(events[0].data == Json{{"plugin", "builtin:gainPan"}, {"layouts", Json::array({savedLayout})}});

		// A parameter the plugin doesn't have is refused, and the saved layout stays.
		Json wrong = savedLayout;
		wrong["pages"][0]["cells"][0]["knob"]["parameter"] = 4000000000;
		CHECK_THAT(
			reject(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({wrong})}}),
			ContainsSubstring("4000000000"));
		CHECK(run(client, "remoteControlEditor.get", {{"slot", plugin.slot}}).at("layouts") ==
			Json::array({savedLayout}));

		// Labels limit the short name to 8 characters, the tiny one to 4; unknown hardware types and a second layout
		// of the same hardware are refused.
		Json longLabel = savedLayout;
		longLabel["pages"][0]["cells"][0]["label"]["short"] = "Ninechars";
		CHECK_THAT(
			reject(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({longLabel})}}),
			ContainsSubstring("at most 8"));
		Json longTiny = savedLayout;
		longTiny["pages"][0]["cells"][0]["label"]["tiny"] = "Tiny!";
		CHECK_THAT(
			reject(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({longTiny})}}),
			ContainsSubstring("at most 4"));
		Json unknownHardware = savedLayout;
		unknownHardware["hardware"] = "other";
		CHECK_THAT(reject(client, "remoteControlEditor.set",
					   {{"slot", plugin.slot}, {"layouts", Json::array({unknownHardware})}}),
			ContainsSubstring("hardware"));
		CHECK_THAT(reject(client, "remoteControlEditor.set",
					   {{"slot", plugin.slot}, {"layouts", Json::array({savedLayout, savedLayout})}}),
			ContainsSubstring("layouts"));
	}

	// A new engine with the same settings folder has the saved layout for the plugin in any slot it is inserted in.
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Plugin plugin(client);
		CHECK(run(client, "remoteControlEditor.get", {{"slot", plugin.slot}}).at("layouts") ==
			Json::array({savedLayout}));

		// Reset with the hardware type removes its saved layout and announces it once.
		takeEvents(client);
		const Json reset =
			run(client, "remoteControlEditor.reset", {{"slot", plugin.slot}, {"hardware", "mackieControl"}});
		CHECK(reset.at("layouts").empty());
		CHECK(reset.at("factory").size() == 1);
		const std::vector<Event> events = takeEvents(client);
		REQUIRE(events.size() == 1);
		CHECK(events[0].name == "remoteControlEditor.changed");
		CHECK(events[0].data == Json{{"plugin", "builtin:gainPan"}, {"layouts", Json::array()}});
		takeEvents(client);
		CHECK(run(client, "remoteControlEditor.reset", {{"slot", plugin.slot}}).at("layouts").empty());
		CHECK(takeEvents(client).empty());
		CHECK_THAT(reject(client, "remoteControlEditor.reset", {{"slot", plugin.slot}, {"hardware", "other"}}),
			ContainsSubstring("hardware"));
	}

	// Apart from reset, an empty layouts list removes the saved layouts too.
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Plugin plugin(client);
		run(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({savedLayout})}});
		const Json cleared =
			run(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array()}});
		CHECK(cleared.at("layouts").empty());
	}
}
