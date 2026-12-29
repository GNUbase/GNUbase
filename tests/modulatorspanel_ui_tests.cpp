// SPDX-License-Identifier: GPL-3.0-or-later
// The Modulators tab in the lower zone and its window (#187, docs/features/modulators.md), driven with ui::Automation
// as MCP's UI tools drive it: shown from the Project menu, the selected track's modulator slots filled with the types,
// modulators added from the tiles, changed with their parameters, bypass, name, side-chain routing, connections and
// presets, and removed; Keep track, Bypass All and Remove All Modulators of Track.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/commandholds.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/tracklist.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	struct Window
	{
		explicit Window() : app{{1200, 700}}
		{
			app.appUi().showProject();
			app.setDpRatio(0.5F);
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			return app.call(command, parameters);
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool hasClass(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.size() != 1)
				return false;
			const Json classes = found[0].value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.size() == 1 ? found[0].value("text", std::string()) : std::string();
		}

		void click(const std::string& selector, int count = 1, const std::vector<std::string>& modifiers = {})
		{
			// The panel shows what the engine changed only once the event has arrived.
			wait([&] { return has(selector); });
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void clickIn(ui::WindowId window, const std::string& selector)
		{
			app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		bool has(const std::string& selector)
		{
			return !app.ui().dom(std::nullopt, selector, 0).at("elements").empty();
		}

		void key(const std::string& keys) { app.ui().key(std::nullopt, keys); }

		void type(const std::string& what) { app.ui().text(std::nullopt, what); }

		void step() { app.shell().step(std::chrono::milliseconds(0)); }

		template <typename Condition> bool wait(Condition condition)
		{
			return app.waitUntil(
				[&]
				{
					step();
					return condition();
				});
		}

		uint64_t addTrack(const std::string& type)
		{
			const Json added = call("track.add", {{"type", type}}).at("track");
			return added.at("id").get<uint64_t>();
		}

		void select(uint64_t track)

		{

			app.waitUntil(
				[&]

				{
					app.appUi().trackList()->select({track});

					return app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
				});
		}

		void openModulators()
		{
			app.keys().run("window.modulators", Json::object(), app.main(), nullptr);
			REQUIRE(wait([&] { return elements("#modulators-slots .modulator-slot").size() == 8; }));
		}

		Json modulators(uint64_t track) { return call("modulator.list", {{"track", track}}).at("modulators"); }

		test::UiApp app;
	};
}

TEST_CASE("the Modulators tab shows the selected track's slots and adds, changes and removes modulators", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	// The empty slots show the modulator types as tiles.
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator-tile").size() == 11; }));
	CHECK(window.modulators(track).empty());

	// A tile adds a modulator of its type (p. 1070).
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=lfo]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=lfo]");
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const Json lfo = window.modulators(track).at(0);
	CHECK(lfo.at("type") == "lfo");
	CHECK(lfo.at("name") == "LFO");

	// Its parameters show, and a change of one goes to the engine.
	const std::string frequency = "#modulators-slots .modulator valuefield[data-key=frequency]";
	REQUIRE(window.wait([&] { return window.elements(frequency).size() == 1; }));
	window.click(frequency, 2);
	window.type("5");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("parameters").at("frequency") == 5.0; }));

	// A choice parameter shows as a select.
	const std::string waveform = "#modulators-slots .modulator select[data-key=waveform]";
	REQUIRE(window.wait([&] { return window.elements(waveform).size() == 1; }));
	// Clicking the list may race with the panel's re-fill of it, so the press repeats while the selection hasn't
	// moved yet.
	REQUIRE(window.wait(
		[&]
		{
			window.click(waveform);
			if (window.elements(waveform)[0].value("value", std::string()) == "0")
				window.key("Down");
			return window.modulators(track).at(0).at("parameters").at("waveform") == 1.0;
		}));

	// Bypass Effect and the name.
	window.click("#modulators-slots .modulator-bypass");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("bypass") == true; }));
	window.click("#modulators-slots .modulator-name");
	window.key("Mod+A");
	window.key("Backspace");
	window.type("Wobble");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("name") == "Wobble"; }));

	// Duplicate and Remove in the Functions menu (p. 1065).
	window.click("#modulators-slots .modulator-functions");
	REQUIRE(window.wait([&] { return window.elements("#modulator-functions-menu menuitem").size() >= 2; }));
	window.click("#modulator-functions-menu menuitem[action=duplicate]");
	CHECK(window.wait([&] { return window.modulators(track).size() == 2; }));
	CHECK(window.modulators(track).at(1).at("parameters").at("frequency") == 5.0);
	CHECK(window.modulators(track).at(1).at("connections").empty());
	window.click("#modulators-slots .modulator[data-slot] .modulator-functions");
	window.click("#modulator-functions-menu menuitem[action=remove]");
	CHECK(window.wait([&] { return window.modulators(track).size() == 1; }));

	// Bypass All Modulators of Track and Remove All Modulators of Track (p. 1065). The one modulator left is
	// bypassed already, so set it back first: Bypass All then bypasses it.
	window.call("modulator.set", {{"modulator", window.modulators(track).at(0).at("id")}, {"bypass", false}});
	REQUIRE(window.wait([&] { return window.modulators(track).at(0).at("bypass") == false; }));
	window.click("#modulators-bypass-all");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("bypass") == true; }));
	CHECK((window.hasClass("#modulators-bypass-all", "checked") ||
		window.elements("#modulators-bypass-all")[0].value("checked", false)));
	window.click("#modulators-remove-all");
	CHECK(window.wait([&] { return window.modulators(track).empty(); }));
	window.call("history.undo");
	CHECK(window.wait([&] { return window.modulators(track).size() == 1; }));
}

TEST_CASE("the Modulators tab follows the track selection unless Keep track pins it", "[ui]")
{
	Window window;
	const uint64_t first = window.addTrack("audio");
	const uint64_t second = window.addTrack("audio");
	window.select(first);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=macro]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=macro]");
	REQUIRE(window.wait([&] { return window.modulators(first).size() == 1; }));

	// The selection moves: the panel follows it.
	window.select(second);
	CHECK(window.wait(
		[&] { return window.modulators(second).empty() && window.elements("#modulators-slots .modulator").empty(); }));
	window.select(first);
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	// Keep track pins the shown track: the selection moves but the panel doesn't.
	window.click("#modulators-keep");
	window.select(second);
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	// The Activate Track select switches to another track.
	window.click("#modulators-track");
	window.key("Down");
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").empty(); }));
}

TEST_CASE("the Modulators tab sets a modulator's connections and side-chain routing", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	const Json sourceAdded = window.call("track.add", {{"type", "audio"}}).at("track");
	const uint64_t sourceChannel = sourceAdded.at("channel").get<uint64_t>();
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=envelopeFollower]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=envelopeFollower]");
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const uint64_t follower = window.modulators(track).at(0).at("id").get<uint64_t>();

	// Add Connection connects the modulator to the chosen destination (p. 1071).
	const std::string destination = "#modulators-slots .modulator select[action=destination]";
	REQUIRE(window.wait(
		[&]
		{
			const Json lists = window.elements(destination);
			return lists.size() == 1 && !lists[0].at("options").empty();
		}));
	window.click("#modulators-slots .modulator-add-connection button[action=addConnection]");
	REQUIRE(window.wait([&] { return window.modulators(track).at(0).at("connections").size() == 1; }));
	const Json connection = window.modulators(track).at(0).at("connections").at(0);
	CHECK(connection.at("depth") == 1.0);

	// Depth, polarity, bypass and remove of the connection (p. 1067).
	const std::string depth = "#modulators-slots .modulator-connection valuefield[action=depth]";
	window.click(depth, 2);
	window.type("0.25");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("connections").at(0).at("depth") == 0.25; }));
	window.click("#modulators-slots .modulator-connection button[action=polarity]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("connections").at(0).at("bipolar") == true; }));
	window.click("#modulators-slots .modulator-connection button[action=connectionBypass]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("connections").at(0).at("bypass") == true; }));
	window.click("#modulators-slots .modulator-connection button[action=removeConnection]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("connections").empty(); }));

	// The side-chain routing pane of an Envelope Follower (pp. 1075-1076): activate, choose the source, level, pre.
	const std::string toggle = "#modulators-slots .modulator-sidechain .sidechain-toggle";
	REQUIRE(window.wait([&] { return window.elements(toggle).size() == 1; }));
	window.click(toggle);
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").size() == 1; }));
	CHECK(window.modulators(track).at(0).at("sideChain").at(0).at("channel") == sourceChannel);
	// A click changes the routing that the pane shows, so each one waits until the pane shows the one before.
	const std::string level = "#modulators-slots .modulator-sidechain valuefield[action=sidechainLevel]";
	REQUIRE(window.wait([&] { return window.elements(level).size() == 1; }));
	window.click(level, 2);
	window.type("-6");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").at(0).at("level") == -6.0; }));
	const std::string pre = "#modulators-slots .modulator-sidechain button[action=sidechainPre]";
	window.click(pre);
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").at(0).at("preFader") == true; }));
	REQUIRE(window.wait([&] { return window.elements(pre + "[checked]").size() == 1; }));
	// Another source adds as its own row, and one of them removes (a modulator can have eight, pp. 1075-1076).
	window.click("#modulators-slots .modulator-sidechain button[action=sidechainAdd]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").size() == 2; }));
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .sidechain-source").size() == 2; }));
	window.click("#modulators-slots .sidechain-source[data-index=\"1\"] button[action=sidechainRemove]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").size() == 1; }));
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .sidechain-source").size() == 1; }));
	window.click(toggle); // off again
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").empty(); }));
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .sidechain-source").empty(); }));
	// On again: the source and its level come back, not lost (pp. 1075-1076).
	window.click(toggle);
	CHECK(window.wait(
		[&]
		{
			const Json sideChain = window.modulators(track).at(0).at("sideChain");
			return sideChain.size() == 1 && sideChain.at(0).at("channel") == sourceChannel &&
				sideChain.at(0).at("level") == -6.0 && sideChain.at(0).at("preFader") == true;
		}));
	(void)follower;
}

TEST_CASE("a side-chain change right after another one keeps it", "[ui]")
{
	test::CommandHolds holds; // declared before the window: its engine's command thread waits in hold()
	Window window;
	const test::ReleaseHolds releaseHolds{holds};
	window.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	const uint64_t track = window.addTrack("audio");
	const Json source = window.call("track.add", {{"type", "audio"}}).at("track").at("channel");
	const Json modulator =
		window.call("modulator.add", {{"track", track}, {"type", "envelopeFollower"}}).at("modulator").at("id");
	window.call("modulator.set", {{"modulator", modulator}, {"sideChain", Json::array({Json{{"channel", source}}})}});
	window.select(track);
	window.openModulators();
	const std::string row = "#modulators-slots .sidechain-source ";
	REQUIRE(window.wait([&] { return window.elements(row).size() == 1; }));

	// The engine answers the level's change only after Pre was clicked.
	engine::Client holder(window.app.engine(), "holder");
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	window.click(row + "valuefield[action=sidechainLevel]", 2);
	window.type("-6");
	window.key("Enter");
	window.click(row + "button[action=sidechainPre]");
	holds.release(1);
	REQUIRE(window.wait([&] { return window.modulators(track).at(0).at("sideChain").at(0).at("preFader") == true; }));
	CHECK(window.modulators(track).at(0).at("sideChain").at(0).at("level") == -6.0);
}

TEST_CASE("the Modulators tab saves, loads and defaults modulator presets", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=lfo]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=lfo]");
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const std::string frequency = "#modulators-slots .modulator valuefield[data-key=frequency]";
	window.click(frequency, 2);
	window.type("7.5");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("parameters").at("frequency") == 7.5; }));

	// Functions > Save Preset: the name field in the toolbar, Enter saves (pp. 1066, 1074).
	window.click("#modulators-slots .modulator-functions");
	REQUIRE(window.wait(
		[&] { return window.elements("#modulator-functions-menu menuitem[action=savePreset]").size() == 1; }));
	window.click("#modulator-functions-menu menuitem[action=savePreset]");
	REQUIRE(window.wait([&] { return window.hasClass(".modulator-save-preset", "shown"); }));
	window.click("#modulator-preset-name");
	window.type("Fast");
	window.key("Enter");
	CHECK(window.wait(
		[&]
		{
			const Json presets = window.call("modulator.presets", {{"type", "lfo"}}).at("presets");
			return presets.size() == 1 && presets.at(0).at("name") == "Fast";
		}));

	// The menu now lists the preset under Load Preset; loading it applies the settings.
	window.call("modulator.set",
		{{"modulator", window.modulators(track).at(0).at("id")}, {"parameters", {{"frequency", 1.0}}}});
	// The menu is built when Functions opens, so open it until the saved preset's list has arrived.
	REQUIRE(window.wait(
		[&]
		{
			window.click("#modulators-slots .modulator-functions");
			return window.elements("#modulator-functions-menu menuitem[action=loadPreset]").size() == 1;
		}));
	window.click("#modulator-functions-menu menuitem[action=loadPreset]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("parameters").at("frequency") == 7.5; }));

	// Save as Default Preset: a new modulator of the type starts with it (p. 1075).
	window.click("#modulators-slots .modulator-functions");
	REQUIRE(window.wait(
		[&] { return window.elements("#modulator-functions-menu menuitem[action=saveDefaultPreset]").size() == 1; }));
	window.click("#modulator-functions-menu menuitem[action=saveDefaultPreset]");
	window.click("#modulator-preset-name");
	window.type("Fast");
	window.key("Enter");
	CHECK(window.wait([&] { return window.call("modulator.defaultPresets").at("defaults").size() == 1; }));
	REQUIRE(window.wait([&]
		{ return window.has("#modulators-slots .modulator-slot[data-slot=\"1\"] .modulator-tile[data-type=lfo]"); }));
	window.click("#modulators-slots .modulator-slot[data-slot=\"1\"] .modulator-tile[data-type=lfo]");
	CHECK(window.wait([&] { return window.modulators(track).size() == 2; }));
	CHECK(window.modulators(track).at(1).at("parameters").at("frequency") == 7.5);
}

TEST_CASE("the Modulators window opens in a window of its own", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	CHECK(window.app.appUi().docking().windowOf("modulators") == nullptr);
	window.app.keys().run("window.modulatorsWindow", Json::object(), window.app.main(), nullptr);
	CHECK(window.wait([&] { return window.app.appUi().docking().windowOf("modulators") != nullptr; }));
	// The panel still shows the track's modulators there.
	const ui::WindowId floating = window.app.appUi().docking().windowOf("modulators")->id();
	REQUIRE(window.wait(
		[&]
		{
			return !window.app.ui()
						.dom(floating, "#modulators-slots .modulator-tile[data-type=macro]", 0)
						.at("elements")
						.empty();
		}));
	window.clickIn(floating, "#modulators-slots .modulator-tile[data-type=macro]");
	CHECK(window.wait([&] { return window.modulators(track).size() == 1; }));
}
