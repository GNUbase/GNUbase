// SPDX-License-Identifier: GPL-3.0-or-later
// The System Component Information (#117, reference manual pp. 572-574, docs/features/plugin-manager.md): the engine's
// system.* commands, that a deactivated MIDI effect leaves the inspector's selectors, and the window.
#include "engine/engine.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <pugixml.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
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

	// The component with this id in a system.components result.
	Json component(const Json& result, const std::string& id)
	{
		for (const Json& each : result.at("components"))
			if (each.at("id") == id)
				return each;
		FAIL("no component " << id);
	}

	Json insertsWith(const std::string& effect)
	{
		return {{"midiInserts", {{"slots", Json::array({{{"effect", effect}}})}}}};
	}

	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		INFO(selector);
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json found = elements(app, selector);
				return !found.empty() && found[0].value("visible", false);
			}));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("system.components lists MIDI effects with their instances, codecs and project formats", "[integration]")
{
	Engine engine;
	Client client(engine);
	Json list = run(client, "system.components");
	const Json arpeggiator = component(list, "midi:arpeggiator");
	CHECK(arpeggiator.at("type") == "midi");
	CHECK(arpeggiator.at("vendor") == "GNUbase");
	CHECK(arpeggiator.at("version") == version());
	CHECK(arpeggiator.at("active") == true);
	CHECK(arpeggiator.at("instances") == 0);
	CHECK(component(list, "codec:flac").at("category") == "readWrite");
	CHECK(component(list, "codec:aac").at("category") == "read");
	CHECK(component(list, "codec:wav").at("name") == "WAV and RF64");
	CHECK(component(list, "codec:w64").at("category") == "read"); // only read
	CHECK(component(list, "project:dawproject").at("type") == "project");

	const Json channel = run(client, "track.add", {{"type", "midi"}, {"name", "Keys"}}).at("channel").at("id");
	Json parameters = insertsWith("arpeggiator");
	parameters["channel"] = channel;
	run(client, "channel.set", parameters);
	list = run(client, "system.components");
	CHECK(component(list, "midi:arpeggiator").at("instances") == 1);
	CHECK(component(list, "midi:arpeggiator").at("tracks") == Json::array({"Keys"}));
	CHECK(component(list, "midi:transformer").at("instances") == 0);
}

TEST_CASE("system.setComponentActive takes a MIDI effect out of the selectors and brings it back", "[integration]")
{
	Engine engine;
	Client client(engine);
	const auto active = [&client](const std::string& id)
	{
		const Json effects = run(client, "midiEffect.list").at("effects");
		const auto found =
			std::find_if(effects.begin(), effects.end(), [&id](const Json& effect) { return effect.at("id") == id; });
		REQUIRE(found != effects.end());
		return found->at("active").get<bool>();
	};
	CHECK(active("arpeggiator"));
	const Json changed = run(client, "system.setComponentActive", {{"id", "midi:arpeggiator"}, {"active", false}});
	CHECK(component(changed, "midi:arpeggiator").at("active") == false);
	CHECK(!active("arpeggiator"));
	CHECK(active("transformer"));
	CHECK(run(client, "settings.get", {{"key", "plugins.inactiveMidiEffects"}}).at("value") ==
		Json::array({"arpeggiator"}));
	run(client, "system.setComponentActive", {{"id", "midi:arpeggiator"}, {"active", true}});
	CHECK(active("arpeggiator"));

	for (const char* id : {"codec:flac", "midi:nope", "arpeggiator"})
		CHECK_THAT(client.call("system.setComponentActive", {{"id", id}, {"active", false}}).error,
			ContainsSubstring("no MIDI effect"));
}

TEST_CASE("system.exportComponents writes the components as XML", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "system.setComponentActive", {{"id", "midi:transformer"}, {"active", false}});
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "components.xml";
	run(client, "system.exportComponents", {{"path", file.u8string()}});

	pugi::xml_document document;
	REQUIRE(document.load_file(file.c_str()));
	const pugi::xml_node root = document.child("SystemComponents");
	CHECK(std::string(root.attribute("gnubase").value()) == version());
	const auto count = std::distance(root.children("Component").begin(), root.children("Component").end());
	CHECK(static_cast<size_t>(count) == run(client, "system.components").at("components").size());
	const pugi::xml_node transformer = root.find_child_by_attribute("Component", "id", "midi:transformer");
	CHECK(!transformer.attribute("active").as_bool(true));
	CHECK(std::string(transformer.attribute("vendor").value()) == "GNUbase");

	const std::filesystem::path nowhere = file / "x.xml"; // below a file
	CHECK_THAT(client.call("system.exportComponents", {{"path", nowhere.u8string()}}).error,
		ContainsSubstring("components.xml"));
}

TEST_CASE("the System Component Information window activates MIDI effects, shows their tracks and exports", "[ui]")
{
	test::UiApp app{{1280, 900}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	const Json added = app.call("track.add", {{"type", "midi"}, {"name", "Keys"}});
	const Json channel = added.at("channel").at("id");
	click(app, "#menu-bar button[menu=studio-menu]");
	click(app, "#studio-more-options");
	click(app, "menuitem[command=\"window.systemComponents\"]");
	REQUIRE(app.waitUntil([&] { return !elements(app, "#system-components-dialog").empty(); }));
	const std::string box = "#sc-list-midi input[component=\"midi:arpeggiator\"]";
	const auto active = [&app]
	{ return component(app.call("system.components"), "midi:arpeggiator").at("active").get<bool>(); };
	const auto checked = [&] { return elements(app, box).at(0).at("attributes").contains("checked"); };

	// The check box deactivates the effect and follows what others set.
	CHECK(checked());
	click(app, box);
	REQUIRE(app.waitUntil([&] { return !active(); }));
	app.call("system.setComponentActive", {{"id", "midi:arpeggiator"}, {"active", true}});
	CHECK(app.waitUntil([&] { return checked(); }));

	// The number of instances follows the project, and a click on it says where they are.
	Json parameters = insertsWith("arpeggiator");
	parameters["channel"] = channel;
	app.call("channel.set", parameters);
	click(app, ".sc-instances[component=\"midi:arpeggiator\"]");
	CHECK(
		app.waitUntil([&] { return elements(app, "#sc-message").at(0).at("text") == "Arpeggiator is used on: Keys"; }));

	// Codecs and project formats are on tabs of their own and always active.
	click(app, "#sc-tab-codec");
	CHECK(elements(app, "#sc-list-codec input[component=\"codec:flac\"][disabled]").size() == 1);

	const test::TempDir dir;
	click(app, "#sc-export");
	REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
	app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {dir.path() / "components"});
	CHECK(app.waitUntil([&] { return std::filesystem::exists(dir.path() / "components.xml"); }));
}

TEST_CASE("the inspector's MIDI insert selectors leave out a deactivated MIDI effect", "[ui]")
{
	test::UiApp app{{1280, 1000}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	const Json added = app.call("track.add", {{"type", "midi"}, {"name", "Keys"}});
	Json parameters = insertsWith("arpeggiator");
	parameters["channel"] = added.at("channel").at("id");
	app.call("channel.set", parameters);
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList() != nullptr; }));
	const auto track = added.at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return !elements(app, ".track-list listitem").empty(); }));
	app.appUi().trackList()->select({track});
	const auto offers = [&app](int slot)
	{
		std::vector<std::string> values;
		const std::string select = ".inspector select[control=midiInserts-" + std::to_string(slot) + "-effect]";
		if (elements(app, select).empty())
			return values;
		for (const Json& option : test::selectOptions(app, select))
			values.push_back(option.at("value").get<std::string>());
		return values;
	};
	const std::vector<std::string> all{"", "arpeggiator", "chordGenerator", "transformer"};
	REQUIRE(app.waitUntil([&] { return offers(1) == all; }));

	// The slot that has it keeps showing it.
	app.call("system.setComponentActive", {{"id", "midi:arpeggiator"}, {"active", false}});
	CHECK(app.waitUntil([&] { return offers(1) == std::vector<std::string>{"", "chordGenerator", "transformer"}; }));
	CHECK(offers(0) == all);
	app.call("system.setComponentActive", {{"id", "midi:arpeggiator"}, {"active", true}});
	CHECK(app.waitUntil([&] { return offers(1) == all; }));
}
