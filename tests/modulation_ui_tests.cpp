// SPDX-License-Identifier: GPL-3.0-or-later
// Modulation in the parameters' own windows (#187, docs/features/modulators.md, reference manual pp. 1068-1074):
// Assign to Modulator in the context menus of the mixer's, the inspector's, an effect's and an instrument's
// parameters, the modulators' control panels, and the modulation connections on control panels.
#include "uiapp.h"

#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "testutils/commandholds.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/keycommands.h"
#include "ui/mixer.h"
#include "ui/modulation.h"
#include "ui/tracklist.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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

		void select(uint64_t track)
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					app.appUi().trackList()->select({track});
					return app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
				}));
		}

		// The name of the track that the inspector shows.
		std::string shownTrack()
		{
			const Json name = elements(".inspector textdisplay.inspector-name");
			return name.empty() ? std::string() : name.at(0).at("attributes").value("value", std::string());
		}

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

TEST_CASE("every surround field's control names its parameter by the field's id", "[unit]")
{
	// The decoder's fields don't follow the panner's one id each: the Head-Lock gain sits past the Object Mode's and
	// past the ids the strip's side-chain switches take, so its control names its own id and not the place it has in
	// g_surroundFields (#190).
	for (const engine::SurroundField& field : engine::g_surroundFields)
	{
		CAPTURE(field.key);
		const Json target = ui::modulationTarget(std::string("surround.") + field.key);
		if (field.flag)
		{
			CHECK(target.is_null()); // a switch is no destination
			continue;
		}
		CHECK(target == strip(static_cast<uint32_t>(field.id)));
	}
	const Json headLock = ui::modulationTarget("surround.decoderHeadLock");
	REQUIRE(headLock == strip(engine::StripParameter::DecoderHeadLock));
	// Which is the Head-Lock gain, not Object Zones, the parameter whose id is the field's place in the table.
	const engine::processors::ParameterInfo* named =
		engine::findStripParameter(engine::StripParameter::DecoderHeadLock);
	REQUIRE(named != nullptr);
	CHECK(named->id == 113);
	CHECK(named->name == "Head-Lock");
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
	// A send's level, in the send's own menu.
	app.assignExisting(stripOf + "[param=\"sends.1.level\"]", "#mixer-send-slot-menu", macro, window);
	REQUIRE(app.wait([&] { return app.targets(track, 0).size() == 4; }));
	CHECK(app.targets(track, 0).at(3) == Json{{"type", "sendLevel"}, {"number", 1}});

	// And from the inspector's volume, but not a VCA fader's, which has no modulators and so no menu.
	const auto fader = app.add({{"type", "vca"}, {"name", "Fader"}}).at("track").at("id").get<uint64_t>();
	app.app.appUi().docking().open("inspector");
	const std::string volume = ".inspector valuefield[control=volume]";
	app.select(fader);
	REQUIRE(app.wait([&] { return app.shownTrack() == "Fader"; }));
	app.click(volume, {}, ui::MouseButton::Right);
	app.step();
	CHECK(app.elements("#inspector-parameter-menu.open").empty());
	app.select(track);
	REQUIRE(app.wait([&] { return app.shownTrack() == "Drums"; }));
	app.assignNew(volume, "#inspector-parameter-menu", "random");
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
	// Without connections there is nothing to bypass.
	const auto bypassAll = [&]
	{ return app.elements(section + "button[action=bypassAll]", window).at(0).at("attributes"); };
	CHECK(bypassAll().contains("disabled"));
	app.click(section + "button[action=bypassAll]", window);
	CHECK(!bypassAll().contains("checked"));

	// Learn mode takes the panel's parameter that is moved next, not another one of the track's.
	app.click(section + "button[action=learn]", window);
	app.call("channel.set", {{"channel", channel}, {"volume", -5.0}});
	app.step();
	CHECK(app.targets(track, 0).size() == 1);
	app.call("parameter.set", {{"channel", channel}, {"target", gain}, {"value", -3.0}});
	CHECK(app.wait([&] { return app.targets(track, 0).size() == 2 && app.targets(track, 0).at(1) == gain; }));
	app.call("parameter.set", {{"channel", channel}, {"target", gain}, {"value", -4.0}});
	app.step();
	CHECK(app.targets(track, 0).size() == 2);

	CHECK(!bypassAll().contains("disabled"));

	// Show Modulators in Lower Zone.
	app.click(section + "button[action=showModulators]", window);
	CHECK(app.wait([&] { return app.elements("#modulators-slots .modulator").size() == 1; }));
}

TEST_CASE("a control panel's connection takes another destination from its list or by learning it", "[ui]")
{
	App app;
	const Json added = app.add({{"type", "audio"}, {"name", "Keys"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const auto channel = added.at("track").at("channel").get<uint64_t>();
	const Json slot =
		app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	const Json gain = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
	const Json lfo =
		app.call("modulator.add",
			   {{"track", track}, {"type", "lfo"}, {"connections", Json::array({{{"target", gain}, {"depth", 0.5}}})}})
			.at("modulator")
			.at("id");
	REQUIRE(app.app.appUi().openChannelSettings(track) != nullptr);
	const WindowId window = app.app.appUi().channelSettingsWindow();
	const std::string first =
		".mixer-channel[channel=\"" + std::to_string(channel) + "\"] [section=inserts] .insert[slot=0] ";
	app.click(first + ".insert-name", window);
	const std::string section = first + ".insert-modulation ";
	app.click(section + "button[action=modulation]", window);
	const std::string row = section + ".modulation-row ";
	REQUIRE(app.wait([&] { return app.text(row + ".connection-target", window) == "Gain"; }));
	const auto target = [&] { return app.targets(track, 0).at(0); };

	const auto menuOpen = [&] { return !app.elements(".modulation-targets-menu.open", window).empty(); };
	const auto openList = [&]
	{
		app.click(row + ".connection-target", window);
		REQUIRE(app.wait(menuOpen));
	};
	const auto choose = [&](const std::string& name)
	{
		const Json items = app.elements(".modulation-targets-menu.open menuitem[action=destination]", window);
		std::string index;
		for (const Json& item : items)
			if (item.value("text", std::string()) == name)
				index = item.at("attributes").at("data-index").get<std::string>();
		REQUIRE(!index.empty());
		app.click(".modulation-targets-menu menuitem[action=destination][data-index=\"" + index + "\"]", window);
	};
	const auto checkedTarget = [&]
	{
		const Json found = app.elements(row + ".connection-target", window);
		if (found.size() != 1)
			return false;
		const Json classes = found.at(0).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "checked") != classes.end();
	};

	// The destination's name lists the track's destinations and takes another (p. 1073).
	openList();
	choose("Volume");
	CHECK(app.wait([&] { return target() == Json{{"type", "volume"}}; }));
	CHECK(app.wait([&] { return !menuOpen(); }));
	CHECK(app.wait([&] { return app.elements(section + ".modulation-row", window).empty(); }));
	app.call("history.undo");
	REQUIRE(app.wait([&] { return app.text(row + ".connection-target", window) == "Gain"; }));

	// Learn Parameter takes the track parameter that is moved next, and closes the list.
	openList();
	app.click(".modulation-targets-menu menuitem[action=learnDestination]", window);
	CHECK(app.wait([&] { return !menuOpen(); }));
	app.call("parameter.set", {{"channel", channel}, {"target", {{"type", "volume"}}}, {"value", -6.0}});
	CHECK(app.wait([&] { return target() == Json{{"type", "volume"}}; }));
	CHECK(app.wait([&] { return app.elements(section + ".modulation-row", window).empty(); }));
	CHECK(app.modulators(track).at(0).at("id") == lfo);
	app.call("history.undo");
	REQUIRE(app.wait([&] { return app.text(row + ".connection-target", window) == "Gain"; }));

	// A choice from the list ends learn mode, so the next moved parameter leaves the destination alone.
	openList();
	app.click(".modulation-targets-menu menuitem[action=learnDestination]", window);
	CHECK(app.wait([&] { return !menuOpen(); }));
	REQUIRE(app.wait(checkedTarget));
	openList();
	CHECK(!checkedTarget());
	choose("Volume");
	CHECK(app.wait([&] { return target() == Json{{"type", "volume"}}; }));
	CHECK(app.wait([&] { return !menuOpen(); }));
	app.call("channel.set", {{"channel", channel}, {"pan", 0.5}});
	app.step();
	CHECK(target() == Json{{"type", "volume"}});
}

TEST_CASE("a control panel's destination list follows inserts added and removed while its panel is open", "[ui]")
{
	App app;
	const Json added = app.add({{"type", "audio"}, {"name", "Keys"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const auto channel = added.at("track").at("channel").get<uint64_t>();
	const Json slot =
		app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	const Json gain = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
	app.call("modulator.add",
		{{"track", track}, {"type", "lfo"}, {"connections", Json::array({{{"target", gain}, {"depth", 0.5}}})}});
	REQUIRE(app.app.appUi().openChannelSettings(track) != nullptr);
	const WindowId window = app.app.appUi().channelSettingsWindow();
	const std::string first =
		".mixer-channel[channel=\"" + std::to_string(channel) + "\"] [section=inserts] .insert[slot=0] ";
	app.click(first + ".insert-name", window);
	const std::string section = first + ".insert-modulation ";
	app.click(section + "button[action=modulation]", window);
	const std::string row = section + ".modulation-row ";
	REQUIRE(app.wait([&] { return app.text(row + ".connection-target", window) == "Gain"; }));
	const auto listed = [&](const std::string& name)
	{
		const Json items = app.elements(".modulation-targets-menu.open menuitem[action=destination]", window);
		return std::any_of(items.begin(), items.end(),
			[&name](const Json& item) { return item.value("text", std::string()) == name; });
	};
	const auto openList = [&]
	{
		app.click(row + ".connection-target", window);
		REQUIRE(app.wait([&] { return !app.elements(".modulation-targets-menu.open", window).empty(); }));
	};

	// An insert added while the panel's connections are open comes into the list.
	const auto second =
		app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:compressor"}}).at("slot").at("id");
	openList();
	CHECK(app.wait([&] { return listed("Threshold"); }));
	app.app.ui().key(window, "Escape");
	REQUIRE(app.wait([&] { return app.elements(".modulation-targets-menu.open", window).empty(); }));

	// One removed while the panel is open goes out of the list.
	app.call("plugin.remove", {{"slot", second}});
	openList();
	CHECK(app.wait([&] { return !listed("Threshold") && listed("Gain"); }));
}

TEST_CASE("a context menu opened for something else before the modulators were read offers no modulator", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	App app;
	const test::ReleaseHolds releaseHolds{holds};
	app.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(app.app.engine(), "holder");
	const Json added = app.add({{"type", "audio"}, {"name", "Keys"}}).at("track");
	const auto track = added.at("id").get<uint64_t>();
	app.call("plugin.insert", {{"channel", added.at("channel")}, {"plugin", "builtin:gainPan"}});
	app.call("modulator.add", {{"track", track}, {"type", "lfo"}});
	REQUIRE(app.app.appUi().openChannelSettings(track) != nullptr);
	const WindowId window = app.app.appUi().channelSettingsWindow();
	const std::string first =
		".mixer-channel[channel=\"" + added.at("channel").dump() + "\"] [section=inserts] .insert[slot=0] ";
	app.click(first + ".insert-name", window);
	const std::string parameter = first + "valuefield[control=inserts-0-parameter-0]";
	REQUIRE(app.wait([&] { return !app.elements(parameter, window).empty(); }));

	// A right click on the effect's parameter, then on its name, while modulator.list waits.
	const ui::EngineBinding& binding = app.app.appUi().binding();
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	app.click(parameter, window, ui::MouseButton::Right);
	REQUIRE(binding.waiting("modulator.list") != 0);
	app.app.ui().key(window, "Escape");
	app.click(first + ".insert-name", window, ui::MouseButton::Right);
	holds.release(1);
	CHECK(app.wait([&] { return binding.waiting("modulator.list") == 0; }));
	CHECK(app.elements("#mixer-insert-menu .assign-modulator", window).at(0).at("visible") == false);
}

TEST_CASE("Open Destination of an insert effect's parameter opens its control panel", "[ui]")
{
	// Reference manual p. 1067. A built-in effect's panel is in the channel settings window.
	App app;
	const Json added = app.add({{"type", "audio"}, {"name", "Keys"}}).at("track");
	const auto track = added.at("id").get<uint64_t>();
	const auto insert = [&]
	{
		return app.call("plugin.insert", {{"channel", added.at("channel")}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id");
	};
	insert();
	const Json second = insert();
	const Json target = {{"type", "plugin"}, {"slot", second}, {"parameter", 0}};
	app.call("modulator.add",
		{{"track", track}, {"type", "lfo"}, {"connections", Json::array({{{"target", target}, {"depth", 0.5}}})}});
	app.select(track);
	app.app.keys().run("window.modulators", Json::object(), app.app.main(), nullptr);
	app.click("#modulators-slots button[action=openDestination]");
	REQUIRE(app.wait([&] { return app.app.appUi().channelSettings() != nullptr; }));
	CHECK(app.app.appUi().channelSettings()->track() == track);
	const WindowId window = app.app.appUi().channelSettingsWindow();
	const auto panel = [&](int slot)
	{ return app.elements("[section=inserts] .insert[slot=" + std::to_string(slot) + "].open .insert-panel", window); };
	CHECK(app.wait([&] { return !panel(1).empty(); }));
	CHECK(panel(0).empty());
}

TEST_CASE("a modulator's control panel shows it alone, with the connections that move it", "[ui]")
{
	App app;
	const Json added = app.add({{"type", "audio"}, {"name", "Keys"}}).at("track");
	const auto track = added.at("id").get<uint64_t>();
	const Json& channel = added.at("channel");
	const auto add = [&](const char* type)
	{ return app.call("modulator.add", {{"track", track}, {"type", type}}).at("modulator").at("id"); };
	const Json lfo = add("lfo");
	const Json macro = add("macro");
	app.call("modulator.connect",
		{{"modulator", macro}, {"depth", 0.5},
			{"target", {{"type", "modulator"}, {"modulator", lfo}, {"parameter", "frequency"}}}});
	app.select(track);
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
	// Learn takes the panel's own parameter that is moved next, and no other one of the track's (p. 1074).
	const std::string learn = section + "button[action=learn]";
	const auto learning = [&]
	{
		const Json classes = app.elements(learn, window).at(0).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "checked") != classes.end();
	};
	app.click(learn, window);
	REQUIRE(learning());
	app.call("channel.set", {{"channel", channel}, {"volume", -5.0}});
	app.step();
	CHECK(learning());
	const std::string phase = ".modulator valuefield[data-key=phase]";
	REQUIRE(app.wait([&] { return !app.elements(phase, window).empty(); }));
	app.app.ui().click(window, {phase, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.app.ui().text(window, "0.5");
	app.app.ui().key(window, "Enter");
	REQUIRE(app.wait([&] { return app.targets(track, 1).size() == 2; }));
	CHECK(app.targets(track, 1).at(1) == Json{{"type", "modulator"}, {"modulator", lfo}, {"parameter", "phase"}});
	CHECK(!learning());

	// Show Modulators in Lower Zone selects the panel's track, so the tab goes on following the selection (p. 1073).
	const std::string show = section + "button[action=showModulators]";
	const auto other = app.add({{"type", "audio"}, {"name", "Other"}}).at("track").at("id").get<uint64_t>();
	const auto shown = [&] { return app.elements("#modulators-slots .modulator").size(); };
	const std::string keep = "#modulators-keep";
	const auto pinned = [&] { return app.elements(keep).at(0).at("attributes").contains("checked"); };
	app.select(other);
	REQUIRE(app.wait([&] { return shown() == 0; }));
	app.click(show, window);
	CHECK(app.wait([&] { return shown() == 2; }));
	CHECK(!pinned());
	CHECK(app.app.appUi().trackList()->selection() == std::vector<uint64_t>{track});
	app.select(other);
	CHECK(app.wait([&] { return shown() == 0; }));
	// If the tab is pinned to another track, it stays there.
	app.click(keep);
	REQUIRE(app.wait(pinned));
	app.click(show, window);
	for (int i = 0; i < 3; ++i) // the click's action, and what it would send
	{
		app.step();
		app.call("engine.version");
	}
	app.step();
	CHECK(pinned());
	CHECK(shown() == 0);
	CHECK(app.app.appUi().trackList()->selection() == std::vector<uint64_t>{other});

	const size_t windows = app.app.shell().windows().size();
	app.click(section + ".modulation-source", window);
	REQUIRE(app.wait([&] { return app.app.shell().windows().size() == windows + 1; }));

	// A panel closes with its modulator.
	app.call("modulator.remove", {{"modulator", lfo}});
	CHECK(app.wait([&] { return app.app.shell().windows().size() == windows; }));
	const WindowId left = app.windowWith("#modulator-panel");
	REQUIRE(left.has_value());
	CHECK(app.elements(".modulator-slot .modulator", left).at(0).at("attributes").at("data-id") == macro.dump());

	// And with its project, whose modulators' ids the next one's get again.
	app.call("project.new");
	CHECK(app.wait([&] { return !app.windowWith("#modulator-panel").has_value(); }));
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
	app.select(track);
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

	// Another instrument in the open panel has other parameters.
	const auto offered = [&]
	{
		std::vector<std::string> names;
		for (const Json& option :
			test::selectOptions(app.app, "#instrument-modulation select[action=parameter]", window))
			names.push_back(option.at("text").get<std::string>());
		return names;
	};
	const auto parameters = [&]
	{
		std::vector<std::string> names;
		const Json listed = app.call("parameter.list", {{"channel", synth.at("track").at("channel")}}).at("parameters");
		for (const Json& parameter : listed)
			if (parameter.at("target").at("type") == "instrument" && !parameter.value("file", false))
				names.push_back(parameter.at("name").get<std::string>());
		return names;
	};
	const std::vector<std::string> before = parameters();
	REQUIRE(app.wait([&] { return offered() == before; }));
	app.call("channel.set", {{"channel", synth.at("track").at("channel")}, {"instrument", "sampler"}});
	const std::vector<std::string> after = parameters();
	REQUIRE(after != before);
	CHECK(app.wait([&] { return offered() == after; }));
}
