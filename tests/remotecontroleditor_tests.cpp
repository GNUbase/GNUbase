// SPDX-License-Identifier: GPL-3.0-or-later
// The Remote Control Editor (#194, reference manual pp. 1083-1087, docs/features/remote-control-editor.md):
// remoteControlEditor.get reads a plugin's assignable parameters, the hardware types and its factory layout;
// remoteControlEditor.set saves layouts of pages and cells, and remoteControlEditor.reset goes back to the factory
// layouts.
#include "engine/engine.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "engine/plugins/pluginmanager.h"
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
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

	Json reportedParameter(uint32_t id, const std::string& name, bool hidden = false)
	{
		return {{"id", id}, {"name", name}, {"module", ""}, {"unit", ""}, {"minimum", 0.0}, {"maximum", 1.0},
			{"default", 0.0}, {"stepCount", 0}, {"stepped", false}, {"automatable", true}, {"hidden", hidden},
			{"readOnly", false}, {"value", 0.5}};
	}

	bool listsParameter(const Json& state, uint32_t id)
	{
		const Json& parameters = state.at("parameters");
		return std::any_of(
			parameters.begin(), parameters.end(), [id](const Json& each) { return each.at("id") == id; });
	}

#ifndef GNUBASE_NO_TEST_PLUGINS
	void registerTestPlugin(Engine& engine, const std::string& name, const char* feature)
	{
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = "test:" + name;
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test." + name;
		descriptor.name = "GNUbase Test " + name;
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {feature};
		engine.pluginManager().noteLoaded({"test:" + name, "", "GNUbase"}, descriptor);
	}

	bool until(const std::function<bool()>& condition, std::chrono::milliseconds timeout = std::chrono::seconds(30))
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (condition())
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return condition();
	}

	Json parameterNamed(Client& client, ObjectId channel, const std::string& name)
	{
		const Json listed = run(client, "parameter.list", {{"channel", channel}});
		if (!listed.is_object() || !listed.contains("parameters") || !listed.at("parameters").is_array())
			return {};
		for (const Json& each : listed.at("parameters"))
			if (each.is_object() && each.value("name", std::string()) == name)
				return each;
		return {};
	}
#endif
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

TEST_CASE("the factory layout pages through every parameter and goes through set", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	const Json state = run(client, "remoteControlEditor.get", {{"slot", slot}});
	const Json& parameters = state.at("parameters");
	REQUIRE(parameters.size() > 8);
	const Json& pages = state.at("factory")[0].at("pages");
	REQUIRE(pages.size() == (parameters.size() + 7) / 8);
	for (size_t index = 0; index < pages.size(); ++index)
	{
		const Json& cells = pages[index].at("cells");
		REQUIRE(cells.size() == 8);
		for (size_t cellIndex = 0; cellIndex < cells.size(); ++cellIndex)
		{
			const size_t at = (index * 8) + cellIndex;
			if (at < parameters.size())
			{
				CHECK(cells[cellIndex].at("knob").at("parameter") == parameters[at].at("id"));
				CHECK(cells[cellIndex].at("label").at("long") == parameters[at].at("name"));
			}
			else
			{
				CHECK(cells[cellIndex].at("knob").at("parameter").is_null());
				CHECK(cells[cellIndex].at("label").at("long") == "");
			}
		}
	}
	const Json layout = state.at("factory")[0];
	const Json saved = run(client, "remoteControlEditor.set", {{"slot", slot}, {"layouts", Json::array({layout})}});
	CHECK(saved.at("layouts") == Json::array({layout}));
}

TEST_CASE("the factory layout stays within the editor's schema limits", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Plugin plugin(client);
	Json reported = Json::array();
	for (uint32_t index = 0; index < 1024; ++index)
		reported.push_back(
			reportedParameter(100 + index, index == 0 ? std::string(140, 'x') : "P" + std::to_string(index)));
	run(client, "plugin.parameters", {{"slots", {{{"slot", plugin.slot}, {"parameters", reported}}}}});
	const Json state = run(client, "remoteControlEditor.get", {{"slot", plugin.slot}});
	const Json& pages = state.at("factory")[0].at("pages");
	REQUIRE(pages.size() == 32);
	// The built-in gain and pan come first; the long reported name is the third parameter.
	const Json& third = pages[0].at("cells")[2];
	CHECK(third.at("label").at("long") == std::string(128, 'x'));
	CHECK(third.at("knob").at("parameter") == 100);
	// The last page's last cell is the 256th parameter: the 254th reported one.
	CHECK(pages.back().at("cells")[7].at("knob").at("parameter") == 353);
	const Json layout = state.at("factory")[0];
	const Json saved =
		run(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({layout})}});
	CHECK(saved.at("layouts") == Json::array({layout}));
}

TEST_CASE("remoteControlEditor.set keeps assignments to parameters that become hidden or go", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Plugin plugin(client);
	const auto post = [&](const Json& parameters)
	{ run(client, "plugin.parameters", {{"slots", {{{"slot", plugin.slot}, {"parameters", parameters}}}}}); };
	const auto state = [&] { return run(client, "remoteControlEditor.get", {{"slot", plugin.slot}}); };

	Json savedLayout = layoutFor(client, plugin);
	savedLayout["pages"][0]["cells"][0]["knob"]["parameter"] = 100;
	savedLayout["pages"][0]["cells"][0]["label"]["long"] = "Extra";
	post(Json::array({reportedParameter(100, "Extra")}));
	REQUIRE(listsParameter(state(), 100));
	const Json saved =
		run(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({savedLayout})}});
	CHECK(saved.at("layouts") == Json::array({savedLayout}));

	// Hidden: changing a label keeps the assignment.
	post(Json::array({reportedParameter(100, "Extra", true)}));
	CHECK(!listsParameter(state(), 100));
	Json renamed = savedLayout;
	renamed["pages"][0]["cells"][0]["label"]["long"] = "Hidden";
	const Json hiddenSaved =
		run(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({renamed})}});
	CHECK(hiddenSaved.at("layouts") == Json::array({renamed}));
	CHECK(hiddenSaved.at("layouts")[0]["pages"][0]["cells"][0]["knob"]["parameter"] == 100);

	// Gone: a parameter the plugin no longer reports keeps its assignment too.
	post(Json::array());
	CHECK(!listsParameter(state(), 100));
	Json renamedAgain = renamed;
	renamedAgain["pages"][0]["cells"][0]["label"]["long"] = "Gone";
	const Json goneSaved =
		run(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({renamedAgain})}});
	CHECK(goneSaved.at("layouts") == Json::array({renamedAgain}));

	// A parameter the saved layouts don't have is still refused.
	post(Json::array({reportedParameter(101, "New", true)}));
	Json bad = renamedAgain;
	bad["pages"][0]["cells"][1]["knob"]["parameter"] = 101;
	CHECK_THAT(reject(client, "remoteControlEditor.set", {{"slot", plugin.slot}, {"layouts", Json::array({bad})}}),
		ContainsSubstring("101"));
	CHECK(state().at("layouts") == Json::array({renamedAgain}));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("remoteControlEditor reads a hosted instrument by its channel and uses its remote control page for factory",
	"[integration]")
{
	Engine engine;
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	registerTestPlugin(engine, "remotepage", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	const Json added = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"instrument", "test:remotepage"}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	REQUIRE(until([&] { return !parameterNamed(client, channel, "Gamma").is_null(); }));

	const Json state = run(client, "remoteControlEditor.get", {{"slot", channel}});
	CHECK(state.at("plugin") == "test:remotepage");
	CHECK(!state.at("name").get<std::string>().empty());
	// The page for the device is the factory page; the preset page is left out, and an unused control is an empty
	// cell.
	const Json& factory = state.at("factory");
	REQUIRE(factory.size() == 1);
	const Json& pages = factory[0].at("pages");
	REQUIRE(pages.size() == 1);
	const Json& cells = pages[0].at("cells");
	REQUIRE(cells.size() == 8);
	CHECK(cells[0].at("label").at("long") == "Gamma");
	CHECK(cells[0].at("knob") == control(3, "standard"));
	CHECK(cells[1].at("label").at("long") == "");
	CHECK(cells[1].at("knob") == control(Json(nullptr), "standard"));
	CHECK(cells[2].at("label").at("long") == "Alpha");
	CHECK(cells[2].at("knob") == control(1, "standard"));
	for (size_t index = 3; index < cells.size(); ++index)
	{
		CHECK(cells[index].at("label").at("long") == "");
		CHECK(cells[index].at("knob").at("parameter").is_null());
	}
	const Json saved =
		run(client, "remoteControlEditor.set", {{"slot", channel}, {"layouts", Json::array({factory[0]})}});
	CHECK(saved.at("layouts") == Json::array({factory[0]}));
}
#endif
