// SPDX-License-Identifier: GPL-3.0-or-later
// Modulation in the parameters' own windows (#187, docs/features/modulators.md, reference manual pp. 1068-1074):
// Assign to Modulator in the context menus of the mixer's, the inspector's, an effect's and an instrument's
// parameters, the modulators' control panels, and the modulation connections on control panels.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/keycommands.h"
#include "ui/mixer.h"
#include "ui/modulation.h"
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
	using WindowId = std::optional<ui::WindowId>;

	struct App
	{
		App()
		{
			app.setDpRatio(0.5F);
			app.appUi().showProject();
			step();
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			return app.call(command, parameters);
		}

		void step() { app.shell().step(std::chrono::milliseconds(0)); }

		Json elements(const std::string& selector, WindowId window = {})
		{
			return app.ui().dom(window, selector, 0).at("elements");
		}

		std::string text(const std::string& selector, WindowId window = {})
		{
			const Json found = elements(selector, window);
			return found.size() == 1 ? found.at(0).value("text", std::string()) : std::string();
		}

		template <typename Condition> bool wait(Condition condition)
		{
			return app.waitUntil(
				[&]
				{
					step();
					return condition();
				});
		}

		void click(const std::string& selector, WindowId window = {}, ui::MouseButton button = ui::MouseButton::Left)
		{
			REQUIRE(wait([&] { return !elements(selector, window).empty(); }));
			app.ui().click(window, {selector, 0, std::nullopt}, button, 1, {});
			step();
		}

		Json add(const Json& track) { return call("track.add", track); }

		Json modulators(uint64_t track) { return call("modulator.list", {{"track", track}}).at("modulators"); }

		// Moves over the items of a menu, one in the other's submenu, and clicks the last.
		void choose(const std::string& menu, const std::vector<std::string>& items, WindowId window = {})
		{
			INFO(menu);
			REQUIRE(wait([&] { return !elements(menu + ".open", window).empty(); }));
			for (const std::string& item : items)
			{
				std::string selector = menu;
				selector += " ";
				selector += item;
				REQUIRE(wait(
					[&]
					{
						const Json found = elements(selector, window);
						return found.size() == 1 && found.at(0).at("visible") == true &&
							!found.at(0).at("attributes").contains("disabled");
					}));
				if (&item == &items.back())
					click(selector, window);
				else
					app.ui().move(window, {selector, 0, std::nullopt});
				step();
			}
		}

		// Assign to Modulator > Add Modulator > the type, in the parameter's context menu (p. 1072).
		void assignNew(const std::string& control, const std::string& menu, const char* type, WindowId window = {})
		{
			click(control, window, ui::MouseButton::Right);
			choose(menu,
				{".assign-modulator", ".assign-modulator-add", std::string("menuitem[assign-type=") + type + "]"},
				window);
		}

		void assignExisting(
			const std::string& control, const std::string& menu, const Json& modulator, WindowId window = {})
		{
			click(control, window, ui::MouseButton::Right);
			choose(menu,
				{".assign-modulator", ".assign-modulator-existing",
					"menuitem[assign-modulator=\"" + modulator.dump() + "\"]"},
				window);
		}

		// The targets of a modulator's connections.
		std::vector<Json> targets(uint64_t track, size_t modulator)
		{
			std::vector<Json> list;
			const Json all = modulators(track);
			if (modulator < all.size())
				for (const Json& connection : all.at(modulator).at("connections"))
					list.push_back(connection.at("target"));
			return list;
		}

		// The window with an element, or none.
		WindowId windowWith(const std::string& selector)
		{
			for (const ui::Window* window : app.shell().windows())
				if (!elements(selector, window->id()).empty())
					return window->id();
			return std::nullopt;
		}

		test::UiApp app{{1200, 680}};
	};

	Json strip(uint32_t parameter)
	{
		return {{"type", "strip"}, {"parameter", parameter}};
	}
}

TEST_CASE("a strip control's setting is the modulation destination of its parameter", "[unit]")
{
	CHECK(ui::modulationTarget("volume") == Json{{"type", "volume"}});
	CHECK(ui::modulationTarget("panLeft") == Json{{"type", "panLeft"}});
	CHECK(ui::modulationTarget("sends.3.level") == Json{{"type", "sendLevel"}, {"number", 3}});
	CHECK(ui::modulationTarget("eq.bands.2.gain") == strip(24));
	CHECK(ui::modulationTarget("eq.bands.4.q") == strip(45));
	CHECK(ui::modulationTarget("pre.lowCut.frequency") == strip(3));
	CHECK(ui::modulationTarget("strip.limiter.release") == strip(72));
	CHECK(ui::modulationTarget("surround.width") == strip(82));
	// Switches, choices and routing aren't modulated, nor what isn't a parameter.
	for (const char* param : {"mute", "sends.3.on", "sends.3.pan", "eq.bands.1.type", "eq.bands.1.on",
			 "pre.lowCut.slope", "strip.gate.on", "surround.decoderFlipLeftRight", "output", "sends", ""})
		CHECK(ui::modulationTarget(param).is_null());
	CHECK(!ui::modulationDestination(strip(1)));
	CHECK(!ui::modulationDestination(Json{{"type", "midiEffect"}}));
	CHECK(ui::modulationDestination(Json{{"type", "plugin"}, {"slot", 5}, {"parameter", 1}}));
}

TEST_CASE("Assign to Modulator in a mixer strip's and the inspector's context menus connects the parameter", "[ui]")
{
	App app;
	const Json added = app.add({{"type", "audio"}, {"name", "Drums"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const auto channel = added.at("track").at("channel").get<uint64_t>();

	// In the channel settings window, whose strip shows every section.
	REQUIRE(app.app.appUi().openChannelSettings(track) != nullptr);
	const WindowId window = app.app.appUi().channelSettingsWindow();
	const std::string stripOf = ".mixer-channel[channel=\"" + std::to_string(channel) + "\"] ";
	const Json position = app.call("history.get").at("position");
	app.assignNew(stripOf + "fader", "#mixer-parameter-menu", "macro", window);
	REQUIRE(app.wait([&] { return app.targets(track, 0) == std::vector<Json>{{{"type", "volume"}}}; }));
	CHECK(app.modulators(track).at(0).at("type") == "macro");
	CHECK(app.call("history.get").at("position").get<int>() == position.get<int>() + 1);
	CHECK(
		app.text("#mixer-parameter-menu .assign-modulator-label", window) == "Modulators: Assign to Modulator: Drums");

	// To the modulator there is now, from a knob, the pan with its menu of its own, and a strip setting.
	const Json macro = app.modulators(track).at(0).at("id");
	app.assignExisting(stripOf + "knob[param=\"pan\"]", "#mixer-panner-menu", macro, window);
	REQUIRE(app.wait([&] { return app.targets(track, 0).size() == 2; }));
	CHECK(app.targets(track, 0).at(1) == Json{{"type", "pan"}});
	app.assignExisting(stripOf + "[param=\"pre.gain\"]", "#mixer-parameter-menu", macro, window);
	REQUIRE(app.wait([&] { return app.targets(track, 0).size() == 3; }));
	CHECK(app.targets(track, 0).at(2) == strip(0));

	// And from the inspector's volume.
	app.app.appUi().docking().open("inspector");
	app.app.waitUntil(
		[&]
		{
			app.app.appUi().trackList()->select({track});
			return app.app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
		});
	app.assignNew(".inspector valuefield[control=volume]", "#inspector-parameter-menu", "random");
	REQUIRE(app.wait([&] { return app.targets(track, 1) == std::vector<Json>{{{"type", "volume"}}}; }));
	CHECK(app.modulators(track).at(1).at("type") == "random");
}

TEST_CASE("an insert effect's control panel shows and changes the modulation connections of its parameters", "[ui]")
{
	App app;
	const Json added = app.add({{"type", "audio"}, {"name", "Keys"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const auto channel = added.at("track").at("channel").get<uint64_t>();
	const Json slot =
		app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	REQUIRE(app.app.appUi().openChannelSettings(track) != nullptr);
	const WindowId window = app.app.appUi().channelSettingsWindow();
	const std::string first =
		".mixer-channel[channel=\"" + std::to_string(channel) + "\"] [section=inserts] .insert[slot=0] ";
	app.click(first + ".insert-name", window);

	// The parameter's own context menu (p. 1072).
	app.assignNew(first + "valuefield[control=inserts-0-parameter-0]", "#mixer-insert-menu", "lfo", window);
	const Json gain = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
	REQUIRE(app.wait([&] { return app.targets(track, 0) == std::vector<Json>{gain}; }));

	// Show/Hide Modulation Connections is lit and shows the row with its modulator (p. 1073).
	const std::string section = first + ".insert-modulation ";
	const std::string toggle = section + "button[action=modulation]";
	const auto lit = [&]
	{
		const Json classes = app.elements(toggle, window).at(0).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "checked") != classes.end();
	};
	REQUIRE(app.wait([&] { return !app.elements(toggle, window).empty() && lit(); }));
	app.click(toggle, window);
	const std::string row = section + ".modulation-row ";
	REQUIRE(app.wait([&] { return app.text(row + ".connection-target", window) == "Gain"; }));
	CHECK(app.text(row + ".modulation-source", window) == "LFO");
	const auto connection = [&] { return app.modulators(track).at(0).at("connections").at(0); };
	app.click(row + "button[action=polarity]", window);
	CHECK(app.wait([&] { return connection().at("bipolar") == true; }));

	// A new connection from another, new modulator to the parameter chosen (p. 1074).
	const Json sources = test::selectOptions(app.app, section + "select[action=source]", window);
	REQUIRE(sources.size() == 12); // the LFO, then a new one of each of the 11 types
	CHECK(sources.at(0).at("text") == "Slot 1: LFO");
	app.click(section + "button[action=add]", window);
	REQUIRE(app.wait([&] { return app.targets(track, 0).size() == 2; }));
	CHECK(app.targets(track, 0).at(1) == gain);

	// Bypass All and Remove All leave the modulator's other connections alone, each in one undo step.
	app.call("modulator.connect",
		{{"modulator", app.modulators(track).at(0).at("id")}, {"target", {{"type", "pan"}}}, {"depth", 0.5}});
	REQUIRE(app.wait([&] { return app.elements(section + ".modulation-row", window).size() == 2; }));
	const auto bypassed = [&]
	{
		std::vector<bool> list;
		const Json all = app.modulators(track);
		for (const Json& each : all.at(0).at("connections"))
			list.push_back(each.at("bypass").get<bool>());
		return list;
	};
	app.click(section + "button[action=bypassAll]", window);
	CHECK(app.wait([&] { return bypassed() == std::vector<bool>{true, true, false}; }));
	const Json position = app.call("history.get").at("position");
	app.click(section + "button[action=removeAll]", window);
	CHECK(app.wait([&] { return app.targets(track, 0) == std::vector<Json>{{{"type", "pan"}}}; }));
	CHECK(app.call("history.get").at("position").get<int>() == position.get<int>() + 1);
	CHECK(app.wait([&] { return !lit(); }));

	// Learn mode takes the parameter that is moved next.
	app.click(section + "button[action=learn]", window);
	app.call("parameter.set", {{"channel", channel}, {"target", gain}, {"value", -3.0}});
	CHECK(app.wait([&] { return app.targets(track, 0).size() == 2 && app.targets(track, 0).at(1) == gain; }));
	app.call("parameter.set", {{"channel", channel}, {"target", gain}, {"value", -4.0}});
	app.step();
	CHECK(app.targets(track, 0).size() == 2);

	// Show Modulators in Lower Zone.
	app.click(section + "button[action=showModulators]", window);
	CHECK(app.wait([&] { return app.elements("#modulators-slots .modulator").size() == 1; }));
}

TEST_CASE("a modulator's control panel shows it alone, with the connections that move it", "[ui]")
{
	App app;
	const auto track = app.add({{"type", "audio"}, {"name", "Keys"}}).at("track").at("id").get<uint64_t>();
	const auto add = [&](const char* type)
	{ return app.call("modulator.add", {{"track", track}, {"type", type}}).at("modulator").at("id"); };
	const Json lfo = add("lfo");
	const Json macro = add("macro");
	app.call("modulator.connect",
		{{"modulator", macro}, {"depth", 0.5},
			{"target", {{"type", "modulator"}, {"modulator", lfo}, {"parameter", "frequency"}}}});
	app.app.waitUntil(
		[&]
		{
			app.app.appUi().trackList()->select({track});
			return app.app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
		});
	app.app.keys().run("window.modulators", Json::object(), app.app.main(), nullptr);

	// Open Destination of the macro knob's connection opens the LFO's panel (p. 1067).
	app.click("#modulators-slots button[action=openDestination]");
	WindowId window;
	REQUIRE(app.wait(
		[&]
		{
			window = app.windowWith("#modulator-panel");
			return window.has_value();
		}));
	REQUIRE(app.wait([&] { return app.elements(".modulator-slot .modulator", window).size() == 1; }));
	CHECK(app.elements(".modulator-slot .modulator", window).at(0).at("attributes").at("data-id") == lfo.dump());
	CHECK(app.elements(".modulator-tile", window).empty());
	CHECK(app.elements("#modulators-track", window).at(0).at("visible") == false);
	app.click(".modulator-bypass", window);
	CHECK(app.wait([&] { return app.modulators(track).at(0).at("bypass") == true; }));

	// The connection that moves its frequency, with the macro knob, whose panel it opens (p. 1073).
	const std::string section = "#modulator-connections ";
	app.click(section + "button[action=modulation]", window);
	REQUIRE(app.wait([&] { return app.text(section + ".modulation-source", window) == "Macro Knob"; }));
	CHECK(app.text(section + ".connection-target", window) == "LFO: Frequency");
	const size_t windows = app.app.shell().windows().size();
	app.click(section + ".modulation-source", window);
	REQUIRE(app.wait([&] { return app.app.shell().windows().size() == windows + 1; }));

	// A panel closes with its modulator.
	app.call("modulator.remove", {{"modulator", lfo}});
	CHECK(app.wait([&] { return app.app.shell().windows().size() == windows; }));
	const WindowId left = app.windowWith("#modulator-panel");
	REQUIRE(left.has_value());
	CHECK(app.elements(".modulator-slot .modulator", left).at(0).at("attributes").at("data-id") == macro.dump());
}

TEST_CASE("an instrument's control panel assigns its parameters to modulators and shows the connections", "[ui]")
{
	App app;
	const Json synth = app.add({{"type", "instrument"}, {"name", "Lead"}, {"instrument", "testSynth"}});
	const auto track = synth.at("track").at("id").get<uint64_t>();
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	const Json lfo = app.call("modulator.add",
							{{"track", track}, {"type", "lfo"},
								{"connections", Json::array({{{"target", target}, {"depth", 0.5}}})}})
						 .at("modulator")
						 .at("id");
	app.app.waitUntil(
		[&]
		{
			app.app.appUi().trackList()->select({track});
			return app.app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
		});
	app.app.keys().run("window.modulators", Json::object(), app.app.main(), nullptr);
	app.click("#modulators-slots button[action=openDestination]");
	WindowId window;
	REQUIRE(app.wait(
		[&]
		{
			window = app.windowWith("#instrument-panel");
			return window.has_value();
		}));

	const std::string menu = "#instrument-parameter-menu";
	app.assignExisting("valuefield[parameter=1]", menu, lfo, window);
	REQUIRE(app.wait([&] { return app.targets(track, 0).size() == 2; }));
	CHECK(app.targets(track, 0).at(1) == Json{{"type", "instrument"}, {"parameter", 1}});
	app.assignNew("valuefield[parameter=0]", menu, "macro", window);
	REQUIRE(app.wait([&] { return app.targets(track, 1) == std::vector<Json>{target}; }));

	app.click("#instrument-modulation button[action=modulation]", window);
	CHECK(app.wait([&] { return app.elements("#instrument-modulation .modulation-row", window).size() == 3; }));
}
