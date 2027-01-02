// SPDX-License-Identifier: GPL-3.0-or-later
// The Inserts rack in the mixer strips and the channel settings window (#113, docs/features/plugin-slots.md): the same
// rack as the inspector's, driven with ui::Automation as MCP's UI tools drive it, including a pseudo-localization
// audit.
#include "engine/plugins/hostmanager.h"
#include "testutils/commandholds.h"
#include "testutils/heldjob.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>

#endif

#include <SDL3/SDL.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "testutils/editorframe.h"
#endif

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;
using engine::Json;

namespace
{
	using Window = std::optional<ui::WindowId>;

	Json elements(test::UiApp& app, Window window, const std::string& selector)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, Window window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		REQUIRE(found.size() == 1);
		return found.at(0);
	}

	void click(
		test::UiApp& app, Window window, const std::string& selector, ui::MouseButton button = ui::MouseButton::Left)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, button, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	struct Added
	{
		uint64_t track = 0;
		uint64_t channel = 0;
	};

	Added addTrack(test::UiApp& app, const std::string& type, const std::string& name, const std::string& format = "")
	{
		Json parameters = {{"type", type}, {"name", name}};
		if (!format.empty())
			parameters["format"] = format;
		const Json added = app.call("track.add", parameters);
		return {added.at("track").at("id").get<uint64_t>(), added.at("channel").at("id").get<uint64_t>()};
	}

	Json slotsOf(test::UiApp& app, uint64_t channel)
	{
		return app.call("plugin.list", {{"channel", channel}}).at("slots");
	}

	std::string strip(uint64_t channel)
	{
		return ".mixer-channel[channel=" + std::to_string(channel) + "]";
	}

	// Adds an audio track and opens the effect selector of its first insert slot in its channel settings window.
	Window openEffectSelector(test::UiApp& app)
	{
		app.setDpRatio(1.0F);
		app.appUi().showProject();
		const Added track = addTrack(app, "audio", "Vox");
		REQUIRE(app.appUi().openChannelSettings(track.track) != nullptr);
		const Window window = app.appUi().channelSettingsWindow();
		const std::string name = strip(track.channel) + " [section=inserts] .insert[slot=0] .insert-name";
		REQUIRE(app.waitUntil([&] { return elements(app, window, name).size() == 1; }));
		click(app, window, name);
		REQUIRE(
			app.waitUntil([&] { return !elements(app, window, "#mixer-effect-menu.open menuitem[effect]").empty(); }));
		return window;
	}

	// Entries of an effect collection.
	Json pluginEntry(const std::string& id)
	{
		return {{"type", "plugin"}, {"id", id}};
	}

	Json folderEntry(const std::string& name, const Json& plugins)
	{
		return {{"type", "folder"}, {"name", name}, {"plugins", plugins}};
	}

	void setEntries(test::UiApp& app, const std::string& name, const Json& entries)
	{
		app.call("plugins.collectionSetEntries", {{"kind", "effect"}, {"name", name}, {"entries", entries}});
	}

	using Rows = std::vector<std::string>;

	// What the effect selector shows, from top to bottom: effects by id, headers by their text and separators as "-".
	Rows shownEffects(test::UiApp& app, Window window)
	{
		Rows rows;
		for (const Json& row : elements(app, window, "#mixer-effect-menu > *"))
		{
			if (row.at("tag") == "input" || has(row, "hidden"))
				continue;
			const Json attributes = row.value("attributes", Json::object());
			if (row.at("tag") == "menuseparator")
				rows.emplace_back("-");
			else if (attributes.contains("effect"))
				rows.push_back(attributes.at("effect").get<std::string>());
			else
				rows.push_back(row.at("text").get<std::string>());
		}
		return rows;
	}

	// Types a search into the effect selector instead of the one before; an empty one clears it.
	void searchEffects(test::UiApp& app, Window window, const std::string& text)
	{
		click(app, window, "#mixer-effect-menu input.insert-search");
		app.ui().key(window, "Mod+A");
		app.ui().key(window, "Backspace");
		app.ui().text(window, text);
		app.shell().step(std::chrono::milliseconds(0));
	}

	void type(test::UiApp& app, Window window, const std::string& selector, const std::string& text)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.ui().key(window, "Mod+A");
		app.ui().text(window, text);
		app.ui().key(window, "Enter");
		app.shell().step(std::chrono::milliseconds(0));
	}

#ifndef GNUBASE_NO_TEST_PLUGINS
	void choose(test::UiApp& app, Window window, const std::string& selector, const std::string& value)
	{
		const Json choices = test::selectOptions(app, selector, window);
		size_t wanted = choices.size();
		size_t current = 0;
		for (size_t i = 0; i < choices.size(); ++i)
		{
			if (choices[i].at("value") == value)
				wanted = i;
			if (choices[i].at("selected").get<bool>())
				current = i;
		}
		REQUIRE(wanted < choices.size());
		click(app, window, selector);
		while (current < wanted)
		{
			app.ui().key(window, "Down");
			++current;
		}
		while (current > wanted)
		{
			app.ui().key(window, "Up");
			--current;
		}
		app.ui().key(window, "Enter");
		app.shell().step(std::chrono::milliseconds(0));
	}
#endif

	uint64_t busId(test::UiApp& app, const std::string& direction)
	{
		const Json project = app.call("project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("direction") == direction)
				return bus.at("id").get<uint64_t>();
		return 0;
	}
}

TEST_CASE("the mixer's insert rack selects, bypasses and removes effects in a channel's slots", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added vox = addTrack(app, "audio", "Vox");
	const Added left = addTrack(app, "group", "Left", "mono");
	const Added right = addTrack(app, "audio", "Right", "mono");

	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window window = app.appUi().mixerWindow(1);
	const std::string rack = strip(vox.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));

	// The mixer hides the Inserts section unless Set up Window Layout shows it (reference manual p. 477).
	CHECK(has(element(app, window, rack), "hidden"));
	click(app, window, "#mixer-layout");
	REQUIRE(elements(app, window, "#mixer-layout-pane [setup-section=inserts]").size() == 1);
	click(app, window, "#mixer-layout-pane [setup-section=inserts]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, rack), "hidden"); }));
	app.ui().key(window, "Escape");

	// The same sixteen-slot rack as the inspector's: its empty first row opens the effect selector.
	CHECK(elements(app, window, rack + " .insert").size() == 16);
	const std::string first = rack + " .insert[slot=0]";
	CHECK(has(element(app, window, first), "empty"));
	CHECK(element(app, window, first + " .insert-name").at("text") == "1");
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-effect-menu.open").size() == 1; }));
	CHECK(elements(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:testSynth\"]").empty());
	click(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:gainPan\"]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel).size() == 1; }));
	CHECK(slotsOf(app, vox.channel)[0].at("plugin") == "builtin:gainPan");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, first), "empty"); }));
	CHECK(element(app, window, first + " .insert-name").at("text") == "Gain and pan");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "open"); }));
	const std::string gain = first + " valuefield[control=inserts-0-parameter-0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, gain).size() == 1; }));
	CHECK(elements(app, window, first + " .inspector-row button.insert-presets").empty());
	REQUIRE(elements(app, window, first + " .insert-panel .insert-presets").size() == 1);
	type(app, window, gain, "-6");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json parameters =
				app.call("plugin.get", {{"slot", slotsOf(app, vox.channel)[0].at("id")}}).at("slot").at("parameters");
			return std::any_of(parameters.begin(), parameters.end(),
				[](const Json& each) { return each.at("parameter") == 0 && each.at("value") == -6.0; });
		}));

	// Bypass, deactivate and the split row are the inspector rack's controls.
	click(app, window, first + " button[control=inserts-0-bypass]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel)[0].at("bypass") == true; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "bypassed"); }));
	click(app, window, first + " button[control=inserts-0-active]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel)[0].at("active") == false; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "inactive"); }));
	click(app, window, first + " button[control=inserts-0-split]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel)[0].contains("split"); }));
	CHECK(slotsOf(app, vox.channel)[0].at("split") == Json{{"left", left.channel}, {"right", right.channel}});

	// The slot's context menu removes it.
	click(app, window, first + " .insert-name", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").size() == 1; }));
	click(app, window, "#mixer-insert-menu .insert-menu-remove");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel).empty(); }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "empty"); }));
}

TEST_CASE("an insert dragged onto another slot moves there, with Alt it is copied, and Alt-click on Bypass deactivates",
	"[ui]")
{
	// Reference manual pp. 546-547.
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added vox = addTrack(app, "audio", "Vox");
	const Added keys = addTrack(app, "audio", "Keys");
	const auto insert = [&](const char* plugin)
	{
		return app.call("plugin.insert", {{"channel", vox.channel}, {"plugin", plugin}})
			.at("slot")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t gain = insert("builtin:gainPan");
	const uint64_t eq = insert("builtin:eq");
	const uint64_t gate = insert("builtin:gate");
	const auto ids = [&](uint64_t channel)
	{
		std::vector<uint64_t> list;
		for (const Json& slot : slotsOf(app, channel))
			list.push_back(slot.at("id").get<uint64_t>());
		return list;
	};
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window window = app.appUi().mixerWindow(1);
	const auto rack = [](uint64_t channel) { return strip(channel) + " [section=inserts]"; };
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack(vox.channel)).size() == 1; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=inserts]");
	app.ui().key(window, "Escape");
	const auto name = [&](uint64_t channel, int slot)
	{ return rack(channel) + " .insert[slot=" + std::to_string(slot) + "] .insert-name"; };
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox.channel, 2)).at("text") != "3"; }));
	const auto drag = [&](const std::string& from, const std::string& to, const std::vector<std::string>& modifiers)
	{
		app.ui().drag(window, {from, 0, std::nullopt}, {to, 0, std::nullopt}, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};

	// Within the channel: the effect takes the slot it is dropped on, or below the last one, the last.
	drag(name(vox.channel, 0), name(vox.channel, 1), {});
	REQUIRE(app.waitUntil([&] { return ids(vox.channel) == std::vector<uint64_t>{eq, gain, gate}; }));
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox.channel, 0)).at("text") == "Parametric EQ"; }));
	CHECK(elements(app, window, ".insert-divider.drop").empty());
	drag(name(vox.channel, 0), name(vox.channel, 8), {});
	REQUIRE(app.waitUntil([&] { return ids(vox.channel) == std::vector<uint64_t>{gain, gate, eq}; }));
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox.channel, 2)).at("text") == "Parametric EQ"; }));

	// Onto another channel, in one undo step.
	drag(name(vox.channel, 1), name(keys.channel, 0), {});
	REQUIRE(app.waitUntil([&] { return ids(keys.channel) == std::vector<uint64_t>{gate}; }));
	CHECK(ids(vox.channel) == std::vector<uint64_t>{gain, eq});
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox.channel, 2)).at("text") == "Parametric EQ"; }));

	// With Alt a copy: the effect in the slot moves down.
	drag(name(vox.channel, 0), name(vox.channel, 1), {"alt"});
	REQUIRE(app.waitUntil([&] { return ids(vox.channel).size() == 4; }));
	const std::vector<uint64_t> copied = ids(vox.channel);
	CHECK(copied[0] == gain);
	CHECK(copied[2] == gate);
	CHECK(slotsOf(app, vox.channel)[1].at("plugin") == "builtin:gainPan");
	drag(name(vox.channel, 0), name(keys.channel, 3), {"alt"});
	REQUIRE(app.waitUntil([&] { return ids(keys.channel).size() == 1; }));
	CHECK(ids(vox.channel) == copied);

	// An empty slot has nothing to drag.
	drag(name(keys.channel, 5), name(vox.channel, 0), {});
	CHECK(ids(vox.channel) == copied);

	// Alt-click on Bypass deactivates the effect, and activates it again; it doesn't bypass it.
	const std::string bypass = rack(vox.channel) + " button[control=inserts-0-bypass]";
	const auto altClick = [&]
	{
		app.ui().click(window, {bypass, 0, std::nullopt}, ui::MouseButton::Left, 1, {"alt"});
		app.shell().step(std::chrono::milliseconds(0));
	};
	altClick();
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel)[0].at("active") == false; }));
	CHECK(slotsOf(app, vox.channel)[0].at("bypass") == false);
	CHECK(!has(element(app, window, bypass), "checked"));
	const std::string slot = rack(vox.channel) + " .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return has(element(app, window, slot), "inactive"); }));
	altClick();
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel)[0].at("active") == true; }));
	click(app, window, bypass);
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel)[0].at("bypass") == true; }));
}

TEST_CASE("the insert rack's preset browser loads, renames and sets the default of an effect's presets", "[ui]")
{
	// Reference manual pp. 564, 567-570.
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const auto insert = [&]
	{
		return app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t slotId = insert();
	const auto value = [&](uint64_t slot)
	{
		return app
			.call("parameter.get",
				{{"channel", guitar.channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto setValue = [&](double setting)
	{
		app.call("parameter.set",
			{{"channel", guitar.channel}, {"target", {{"type", "plugin"}, {"slot", slotId}, {"parameter", 0}}},
				{"value", setting}});
		app.call("audio.render", {{"frames", 64}});
	};
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(guitar.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-name").size() == 1; }));
	click(app, window, first + " .insert-name");
	const std::string field = first + " .insert-preset-field";
	REQUIRE(app.waitUntil([&] { return elements(app, window, field).size() == 1; }));
	CHECK(element(app, window, field).at("text") == "No Preset");

	// Saved in the browser, loaded from it: the field then shows its name.
	const std::string dialog = "#instrument-presets-dialog";
	const auto open = [&]
	{
		click(app, window, field);
		REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	};
	const auto closed = [&] { return elements(app, window, dialog).empty(); };
	setValue(-6.0);
	open();
	CHECK(element(app, window, dialog + " .dialog-titlebar").at("text") == "Effect Presets");
	click(app, window, "#instrument-preset-name");
	app.ui().text(window, "Quiet & soft");
	click(app, window, "#instrument-preset-save");
	const auto presets = [&] { return app.call("plugin.presets", {{"slot", slotId}}).at("presets"); };
	REQUIRE(app.waitUntil([&] { return presets().size() == 1; }));
	REQUIRE(
		app.waitUntil([&] { return element(app, window, "#instrument-preset-message").value("text", "") == "Saved"; }));
	setValue(3.0);
	click(app, window, "#instrument-preset-load");
	REQUIRE(app.waitUntil([&] { return value(slotId) == -6.0; }));
	// The load job applies the value before job.finished reaches the browser, so wait until it can act again.
	REQUIRE(app.waitUntil(
		[&] { return !element(app, window, "#instrument-preset-load").at("attributes").contains("disabled"); }));
	// The browser stays open after loading, so Revert to Last Setting can return to the setting it opened with.
	CHECK(!closed());
	REQUIRE(app.waitUntil([&] { return element(app, window, field).at("text") == "Quiet & soft"; }));

	// Renamed.
	click(app, window, "#instrument-preset-name");
	app.ui().key(window, "Mod+A");
	app.ui().key(window, "Backspace");
	app.ui().text(window, "Softer");
	click(app, window, "#instrument-preset-rename");
	REQUIRE(app.waitUntil([&] { return presets().at(0).at("name") == "Softer"; }));
	CHECK(presets().size() == 1);
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil(closed));
	// It is still the preset the slot loaded last.
	REQUIRE(app.waitUntil([&] { return element(app, window, field).at("text") == "Softer"; }));

	// Save as Default Preset in the Preset Management pop-up: new slots of the effect start with it.
	setValue(-9.0);
	click(app, window, first + " .insert-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-preset-menu.open").size() == 1; }));
	click(app, window, "#mixer-preset-menu .insert-preset-default");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#insert-preset-dialog").size() == 1; }));
	CHECK(element(app, window, "#insert-preset-dialog .dialog-titlebar").at("text") == "Save as Default Preset");
	CHECK(element(app, window, "#insert-preset-ok").at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.insertDefaultPreset.ok"));
	CHECK(element(app, window, "#insert-preset-name").at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.insertPreset.name"));
	click(app, window, "#insert-preset-ok");
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("settings.get", {{"key", "plugins.defaultPresets"}}).at("value") ==
				Json{{"builtin:gainPan", "Default"}};
		}));
	CHECK(value(insert()) == -9.0);

	// The browser closes with its slot, and stays when another track goes.
	open();
	const Added other = addTrack(app, "audio", "Bass");
	app.call("track.remove", {{"track", other.track}});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!closed());
	app.call("plugin.remove", {{"slot", slotId}});
	REQUIRE(app.waitUntil(closed));
}

TEST_CASE("the insert rack's preset browser closes when another client removes the slot's track", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "builtin:gainPan"}});
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window window = app.appUi().mixerWindow(1);
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=inserts]");
	app.ui().key(window, "Escape");
	const std::string first = rack + " .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return element(app, window, first + " .insert-name").at("text") != "1"; }));
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-preset-field").size() == 1; }));
	click(app, window, first + " .insert-preset-field");
	const std::string dialog = "#instrument-presets-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	app.call("track.remove", {{"track", guitar.track}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
}

TEST_CASE("the insert effect selector offers the external effects that are set up", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added vox = addTrack(app, "audio", "Vox");
	REQUIRE(app.appUi().openChannelSettings(vox.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(vox.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first).size() == 1; }));
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-effect-menu.open").size() == 1; }));
	CHECK(elements(app, window, "#mixer-effect-menu .effect-header").empty());

	// The open selector follows the setting.
	const std::string item = "#mixer-effect-menu menuitem[effect=\"external:Spring Tank\"]";
	app.call("externalEffect.add", {{"name", "Spring Tank"}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, item).size() == 1; }));
	CHECK(element(app, window, "#mixer-effect-menu .effect-header").at("text") == "External Plug-ins");

	// As a favorite it is listed there, and no empty External Plug-ins stays behind.
	click(app, window, item + " .effect-favorite");
	REQUIRE(app.waitUntil([&] { return elements(app, window, item + ".favorite").size() == 1; }));
	REQUIRE(elements(app, window, "#mixer-effect-menu .effect-header").size() == 1);
	CHECK(element(app, window, "#mixer-effect-menu .effect-header").at("text") == "Favorites");
	click(app, window, item);
	REQUIRE(app.waitUntil([&] { return slotsOf(app, vox.channel).size() == 1; }));
	CHECK(slotsOf(app, vox.channel)[0].at("plugin") == "external:Spring Tank");
	REQUIRE(app.waitUntil([&] { return element(app, window, first + " .insert-name").at("text") == "Spring Tank"; }));
}

TEST_CASE("an external effect's control panel sets its delay and gains and measures its delay", "[ui]")
{
	test::UiApp app({1280, 680});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.call("audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 4}, {"outputChannels", 4}, {"inputLatency", 100}, {"outputLatency", 156},
			{"loopback", true}});
	app.call("externalEffect.add",
		{{"name", "Tank"}, {"sendPorts", {"Output 3"}}, {"returnPorts", {"Input 3"}}, {"delay", 5.0}});
	const Added vox = addTrack(app, "audio", "Vox");
	REQUIRE(app.appUi().openChannelSettings(vox.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(vox.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first).size() == 1; }));

	// It opens with the insertion, without the preset and A/B controls of plugins.
	click(app, window, first + " .insert-name");
	const std::string item = "#mixer-effect-menu.open menuitem[effect=\"external:Tank\"]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, item).size() == 1; }));
	click(app, window, item);
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + ".open .insert-measure").size() == 1; }));
	CHECK(elements(app, window, first + " .insert-presets").empty());
	const auto field = [&first](const char* name)
	{ return first + " valuefield[control=inserts-0-external-" + name + "]"; };
	const auto shows = [&](const char* name, const std::string& text)
	{ return element(app, window, field(name) + " .valuefield-text").at("text") == text; };
	REQUIRE(app.waitUntil([&] { return shows("delay", "5.00 ms"); }));

	const auto value = [&app](const char* name)
	{ return app.call("externalEffect.list").at("effects")[0].at(name).get<double>(); };
	type(app, window, field("sendGain"), "-6");
	REQUIRE(app.waitUntil([&] { return value("sendGain") == -6.0; }));
	// A drag sends its last value, whatever waited meanwhile.
	app.ui().drag(window, {field("returnGain"), 0, std::nullopt}, {field("sendGain"), 0, std::nullopt});
	const auto dragged = [&]
	{
		const Json text = element(app, window, field("returnGain") + " .valuefield-text").at("text");
		return std::stod(text.get<std::string>());
	};
	REQUIRE(app.waitUntil([&] { return dragged() > 0.0 && std::abs(value("returnGain") - dragged()) < 0.06; }));
	app.call("externalEffect.set", {{"name", "Tank"}, {"delay", 7.0}});
	REQUIRE(app.waitUntil([&] { return shows("delay", "7.00 ms"); }));

	// Measure Delay: refused while the device stands, then the loopback has no delay of its own.
	const auto message = [&]
	{ return element(app, window, first + " .insert-external-message").value("text", std::string()); };
	click(app, window, first + " .insert-measure");
	REQUIRE(app.waitUntil([&] { return message().find("isn't running") != std::string::npos; }));
	app.call("audio.start");
	click(app, window, first + " .insert-measure");
	REQUIRE(app.waitUntil([&] { return value("delay") == 0.0; }));
	REQUIRE(app.waitUntil([&] { return shows("delay", "0.00 ms") && message().empty(); }));
	app.call("audio.stop");

	// The edit button closes and opens it, as there is no editor.
	click(app, window, first + " .insert-edit");
	CHECK(!has(element(app, window, first), "open"));
	click(app, window, first + " .insert-edit");
	CHECK(has(element(app, window, first), "open"));

	// Without the effect the panel says so.
	app.call("externalEffect.remove", {{"name", "Tank"}});
	REQUIRE(app.waitUntil([&] { return message().find("isn't set up") != std::string::npos; }));
	CHECK(element(app, window, field("delay")).at("attributes").contains("disabled"));
	CHECK(element(app, window, first + " .insert-measure").at("attributes").contains("disabled"));
}

TEST_CASE(
	"an external effect's control panel goes on from the newest value while an older one's command is out", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	test::UiApp app({1280, 680});
	const test::ReleaseHolds releaseHolds{holds};
	app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(app.engine(), "holder");
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.call("externalEffect.add", {{"name", "Tank"}});
	const Added vox = addTrack(app, "audio", "Vox");
	REQUIRE(app.appUi().openChannelSettings(vox.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(vox.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first).size() == 1; }));
	click(app, window, first + " .insert-name");
	const std::string item = "#mixer-effect-menu.open menuitem[effect=\"external:Tank\"]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, item).size() == 1; }));
	click(app, window, item);
	const std::string field = first + " valuefield[control=inserts-0-external-returnGain]";
	const auto shown = [&] { return element(app, window, field + " .valuefield-text").at("text").get<std::string>(); };
	REQUIRE(app.waitUntil([&] { return elements(app, window, field).size() == 1 && shown() == "0.0 dB"; }));
	click(app, window, field);

	int changes = 0;
	const ui::Subscription changed = app.appUi().binding().on("settings.changed", [&changes](const engine::Event& event)
		{ changes += event.data.at("values").contains("audio.externalEffects") ? 1 : 0; });
	// The first step's command waits behind one hold, the next one's behind another.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	app.ui().key(window, "Up");
	app.ui().key(window, "Up");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.appUi().binding().waiting("externalEffect.set") == 1);
	CHECK(shown() == "1.0 dB");
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(app.waitUntil([&] { return changes == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(shown() == "1.0 dB");
	app.ui().key(window, "Up");
	CHECK(shown() == "1.5 dB");
	holds.release(2);
	REQUIRE(app.waitUntil(
		[&] { return app.call("externalEffect.list").at("effects")[0].at("returnGain").get<double>() == 1.5; }));
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting("externalEffect.set") == 0; }));
	CHECK(shown() == "1.5 dB");
}

TEST_CASE("a click on a star in the insert effect selector gives the focus back to its search field", "[ui]")
{
	test::UiApp app({1280, 800});
	const Window window = openEffectSelector(app);
	const std::string search = "#mixer-effect-menu input.insert-search";
	const std::string eq = "#mixer-effect-menu menuitem[effect=\"builtin:eq\"]";
	click(app, window, search);
	app.ui().text(window, "para");
	click(app, window, eq + " .effect-favorite");
	REQUIRE(app.waitUntil([&] { return elements(app, window, eq + ".favorite").size() == 1; }));
	app.ui().text(window, "m");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(element(app, window, search).at("value") == "param");
}

TEST_CASE("the insert effect selector shows the active collection's order, folders and separators", "[ui]")
{
	test::UiApp app({1280, 800});
	const Json separator = {{"type", "separator"}};
	// An order that is neither processor.list's nor by name, a plugin the engine doesn't know, and a folder without
	// an effect to offer.
	app.call("plugins.collectionAdd", {{"kind", "effect"}, {"name", "Mine"}});
	setEntries(app, "Mine",
		Json::array({pluginEntry("builtin:limiter"),
			folderEntry("Space & <time>", Json::array({"builtin:reverb", "clap:gone", "builtin:delay"})), separator,
			folderEntry("Gone", Json::array({"clap:gone"})), folderEntry("Tone", Json::array({"builtin:eq"})),
			separator, pluginEntry("builtin:compressor")}));
	app.call("plugins.collectionActivate", {{"kind", "effect"}, {"name", "Mine"}});
	const Window window = openEffectSelector(app);
	const std::string menu = "#mixer-effect-menu";

	const auto shown = [&] { return shownEffects(app, window); };
	const Rows all = {"builtin:limiter", "Space & <time>", "builtin:reverb", "builtin:delay", "-", "Tone", "builtin:eq",
		"-", "builtin:compressor"};
	CHECK(app.waitUntil([&] { return shown() == all; }));
	for (const Json& header : elements(app, window, menu + " .effect-group"))
		CHECK(header.at("attributes").contains("disabled"));

	// The search keeps the headers with a found effect under them, and no separators of the collection.
	searchEffects(app, window, "DELAY");
	CHECK(shown() == Rows{"Space & <time>", "builtin:delay"});
	searchEffects(app, window, "");
	CHECK(shown() == all);

	// The open selector follows the collection. A favorite moves up to Favorites, out of its folder, and the external
	// effects follow the collection.
	setEntries(app, "Mine",
		Json::array({folderEntry("Tone", Json::array({"builtin:eq"})), separator,
			folderEntry("Space", Json::array({"builtin:delay", "builtin:reverb"}))}));
	const Rows changed = {"Tone", "builtin:eq", "-", "Space", "builtin:delay", "builtin:reverb"};
	CHECK(app.waitUntil([&] { return shown() == changed; }));
	app.call("externalEffect.add", {{"name", "Spring Tank"}});
	app.call("settings.set", {{"key", "ui.effectFavorites"}, {"value", Json::array({"builtin:delay"})}});
	const Rows starred = {"Favorites", "builtin:delay", "-", "Tone", "builtin:eq", "-", "Space", "builtin:reverb", "-",
		"External Plug-ins", "external:Spring Tank"};
	CHECK(app.waitUntil([&] { return shown() == starred; }));
	app.call("settings.set", {{"key", "ui.effectFavorites"}, {"value", Json::array()}});

	// The Default collection's folders, as sorting it by category leaves them, show too, and the effects that its
	// entries don't name follow them after a separator, so that they don't look like a part of the last folder.
	setEntries(
		app, "Default", Json::array({folderEntry("Dynamics", Json::array({"builtin:limiter", "builtin:compressor"}))}));
	app.call("plugins.collectionActivate", {{"kind", "effect"}, {"name", "Default"}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, menu + " menuitem[effect=\"builtin:gainPan\"]").size() == 1; }));
	const Rows sorted = shown();
	REQUIRE(sorted.size() > 4);
	CHECK(Rows(sorted.begin(), sorted.begin() + 4) == Rows{"Dynamics", "builtin:limiter", "builtin:compressor", "-"});
	CHECK(std::count(sorted.begin(), sorted.end(), "builtin:limiter") == 1);
	searchEffects(app, window, "gain and pan");
	CHECK(shown() == Rows{"builtin:gainPan", "-", "External Plug-ins"});
	searchEffects(app, window, "limiter");
	CHECK(shown() == Rows{"Dynamics", "builtin:limiter", "-", "External Plug-ins"});
	searchEffects(app, window, "");
	CHECK(shown() == sorted);

	// An effect in a folder is chosen like any other.
	click(app, window, menu + " menuitem[effect=\"builtin:compressor\"]");
	const auto channel = app.call("project.get").at("tracks").at(0).at("channel").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return slotsOf(app, channel).size() == 1; }));
	CHECK(slotsOf(app, channel)[0].at("plugin") == "builtin:compressor");
}

TEST_CASE("the insert effect selector separates a folder from the effect after it, and has no stray separators", "[ui]")
{
	test::UiApp app({1280, 800});
	const Json separator = {{"type", "separator"}};
	app.call("plugins.collectionAdd", {{"kind", "effect"}, {"name", "Mine"}});
	setEntries(
		app, "Mine", Json::array({folderEntry("Tone", Json::array({"builtin:eq"})), pluginEntry("builtin:limiter")}));
	app.call("plugins.collectionActivate", {{"kind", "effect"}, {"name", "Mine"}});
	const Window window = openEffectSelector(app);
	const auto shows = [&](const Rows& rows)
	{
		app.waitUntil([&] { return shownEffects(app, window) == rows; });
		CHECK(shownEffects(app, window) == rows);
	};
	shows({"Tone", "builtin:eq", "-", "builtin:limiter"});
	searchEffects(app, window, "limiter");
	shows({"builtin:limiter"});
	searchEffects(app, window, "");

	// Entries without anything to offer between the two change nothing, and neither does a separator there.
	const Json gone = folderEntry("Gone", Json::array({"clap:gone"}));
	setEntries(app, "Mine",
		Json::array({folderEntry("Tone", Json::array({"builtin:eq"})), pluginEntry("clap:gone"), gone, separator,
			pluginEntry("builtin:limiter"), folderEntry("Space", Json::array({"builtin:delay"})),
			folderEntry("Rooms", Json::array({"builtin:reverb"}))}));
	shows({"Tone", "builtin:eq", "-", "builtin:limiter", "Space", "builtin:delay", "Rooms", "builtin:reverb"});

	// One separator where a group between two has nothing to show, and none before the first or after the last effect.
	setEntries(app, "Mine",
		Json::array({separator, gone, separator, pluginEntry("builtin:limiter"), separator, gone, separator,
			pluginEntry("builtin:eq"), separator, gone, separator}));
	shows({"builtin:limiter", "-", "builtin:eq"});
	app.call("externalEffect.add", {{"name", "Spring Tank"}});
	shows({"builtin:limiter", "-", "builtin:eq", "-", "External Plug-ins", "external:Spring Tank"});
	const auto star = [&app](const Json& effects)
	{ app.call("settings.set", {{"key", "ui.effectFavorites"}, {"value", effects}}); };
	star(Json::array({"builtin:limiter"}));
	shows({"Favorites", "builtin:limiter", "-", "builtin:eq", "-", "External Plug-ins", "external:Spring Tank"});
	star(Json::array({"builtin:limiter", "builtin:eq"}));
	shows({"Favorites", "builtin:limiter", "builtin:eq", "-", "External Plug-ins", "external:Spring Tank"});
	app.call("externalEffect.remove", {{"name", "Spring Tank"}});
	shows({"Favorites", "builtin:limiter", "builtin:eq"});
}

TEST_CASE("the channel settings window shows the insert rack and edits the channel's slots", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));

	// The channel settings window shows every channel section, the inserts too.
	CHECK(!has(element(app, window, rack), "hidden"));
	CHECK(elements(app, window, rack + " .insert").size() == 16);
	const std::string first = rack + " .insert[slot=0]";
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-effect-menu.open").size() == 1; }));
	click(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:gainPan\"]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, first), "empty"); }));
	CHECK(element(app, window, first + " .insert-name").at("text") == "Gain and pan");
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, first + " valuefield[control=inserts-0-parameter-0]").size() == 1; }));

	// A loaded slot's context menu selects another effect in place, in one undo step.
	click(app, window, first + " .insert-name", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").size() == 1; }));
	click(app, window, "#mixer-insert-menu .insert-menu-select");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-effect-menu.open").size() == 1; }));
	click(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:eq\"]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return element(app, window, first + " .insert-name").at("text") == "Parametric EQ"; }));
	const int64_t position = app.call("history.get").at("position").get<int64_t>();
	app.call("history.undo");
	REQUIRE(app.waitUntil(
		[&]
		{
			return slotsOf(app, guitar.channel).size() == 1 &&
				slotsOf(app, guitar.channel)[0].at("plugin") == "builtin:gainPan";
		}));
	CHECK(app.call("history.get").at("position").get<int64_t>() == position - 1);
}

TEST_CASE("the insert rack's effect control panel follows the automation", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "builtin:gainPan"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	const Json lane =
		app.call("automationLane.add",
			   {{"track", guitar.track}, {"target", {{"type", "plugin"}, {"slot", slotId}, {"parameter", 0}}}})
			.at("lane")
			.at("id");
	app.call("automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
					{{"position", 1920}, {"value", 3.0}, {"shape", "step"}}}}});
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(guitar.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-name").size() == 1; }));
	click(app, window, first + " .insert-name");
	const std::string gain = first + " valuefield[control=inserts-0-parameter-0]";
	const auto shows = [&](double value)
	{ return app.waitUntil([&] { return std::abs(test::controlValue(app, window, gain) - value) < 1e-3; }); };
	CHECK(shows(-6.0));
	app.call("transport.locate", {{"position", 96000}});
	CHECK(shows(3.0));
}

TEST_CASE("the insert rack's effect control panel switches a slot between its A and B settings", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "builtin:gainPan"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));
	const std::string first = rack + " .insert[slot=0]";
	const auto settingsB = [&]
	{ return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("settingsB").get<bool>(); };
	const Json target = {{"type", "plugin"}, {"slot", slotId}, {"parameter", 0}};
	const auto value = [&]
	{
		return app.call("parameter.get", {{"channel", guitar.channel}, {"target", target}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto setValue = [&](double setting)
	{
		app.call("parameter.set", {{"channel", guitar.channel}, {"target", target}, {"value", setting}});
		app.call("audio.render", {{"frames", 64}});
	};

	// The switch sits at the top of a loaded slot's control panel, not in the slot row, and shows the active bank.
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "open"); }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-panel .insert-ab").size() == 1; }));
	CHECK(elements(app, window, first + " .inspector-row .insert-ab").empty());
	CHECK(element(app, window, first + " .insert-ab").at("text") == "A");
	CHECK(element(app, window, first + " .insert-ab").at("attributes").at("title") == "Switch between A/B Settings");

	// The first switch copies the live settings into both banks and makes B active, in one undo step.
	setValue(-6.0);
	REQUIRE(app.waitUntil([&] { return value() == -6.0; }));
	const int64_t position = app.call("history.get").at("position").get<int64_t>();
	click(app, window, first + " .insert-ab");
	REQUIRE(app.waitUntil([&] { return settingsB(); }));
	REQUIRE(app.waitUntil([&] { return element(app, window, first + " .insert-ab").at("text") == "B"; }));
	CHECK(value() == -6.0);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position + 1);
	CHECK(app.call("history.get").at("steps").back().at("action") == "Switch plugin A/B settings");

	// Edits change only the active bank; switching restores the other bank and switches back again.
	setValue(3.0);
	REQUIRE(app.waitUntil([&] { return value() == 3.0; }));
	click(app, window, first + " .insert-ab");
	REQUIRE(app.waitUntil([&] { return !settingsB(); }));
	REQUIRE(app.waitUntil([&] { return element(app, window, first + " .insert-ab").at("text") == "A"; }));
	REQUIRE(app.waitUntil([&] { return value() == -6.0; }));
	click(app, window, first + " .insert-ab");
	REQUIRE(app.waitUntil([&] { return settingsB(); }));
	REQUIRE(app.waitUntil([&] { return element(app, window, first + " .insert-ab").at("text") == "B"; }));
	REQUIRE(app.waitUntil([&] { return value() == 3.0; }));

	// Undo switches back to the other bank and the panel shows it.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return !settingsB(); }));
	REQUIRE(app.waitUntil([&] { return element(app, window, first + " .insert-ab").at("text") == "A"; }));
	REQUIRE(app.waitUntil([&] { return value() == -6.0; }));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("the insert effect selector offers scanned third-party effects from the active collection", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const auto writePlugin = [&dir](const std::string& name)
	{
		const std::filesystem::path file = dir.path() / name;
		std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
		return file.u8string();
	};
	app.call("plugins.scan",
		{{"paths", Json::array({writePlugin("gain.test"), writePlugin("synth.test")})}, {"timeout", 30000}});

	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));
	const std::string first = rack + " .insert[slot=0]";
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-effect-menu.open").size() == 1; }));
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]").size() == 1; }));
	// A scanned instrument stays out of the effect selector, and the built-in effects stay listed.
	CHECK(elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:synth\"]").empty());
	CHECK(!elements(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:eq\"]").empty());

	// The search matches the third-party effect's name.
	engine::Client client(app.engine());
	bool editorOpened = false;
	click(app, window, "#mixer-effect-menu input.insert-search");
	app.ui().text(window, "GNUbase");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!has(element(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]"), "hidden"));
	CHECK(has(element(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:eq\"]"), "hidden"));

	// A change of the plugins while the user searches keeps the search field's focus and text, and filters the new
	// items.
	app.call("plugins.setHidden", {{"plugin", "test:gain"}, {"hidden", true}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]").empty(); }));
	CHECK(has(element(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:eq\"]"), "hidden"));
	app.call("plugins.setHidden", {{"plugin", "test:gain"}, {"hidden", false}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]").size() == 1; }));
	app.ui().text(window, " Test");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!has(element(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]"), "hidden"));
	CHECK(has(element(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:eq\"]"), "hidden"));
	CHECK(element(app, window, "#mixer-effect-menu input.insert-search").at("value") == "GNUbase Test");
	app.ui().key(window, "Mod+A");
	app.ui().key(window, "Backspace");
	app.shell().step(std::chrono::milliseconds(0));

	// A star keeps it under Favorites, like a built-in effect.
	click(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"] .effect-favorite");
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("settings.get", {{"key", "ui.effectFavorites"}}).at("value") == Json::array({"test:gain"});
		}));
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#mixer-effect-menu .effect-header").empty(); }));
	CHECK(has(element(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]"), "favorite"));

	// Choosing it inserts the plugin into the slot and opens the plug-in's own editor.
	click(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel).size() == 1; }));
	CHECK(slotsOf(app, guitar.channel)[0].at("plugin") == "test:gain");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, first), "empty"); }));
	CHECK(element(app, window, first + " .insert-name").at("text") == "GNUbase Test Gain");
	REQUIRE(app.waitUntil(
		[&]
		{
			while (const std::optional<engine::Message> message = client.wait(std::chrono::milliseconds(0)))
				if (const auto* event = std::get_if<engine::Event>(&*message);
					event != nullptr && event->name == "plugin.editorOpened")
					editorOpened = true;
			return editorOpened;
		},
		std::chrono::seconds(30)));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(has(element(app, window, first), "open"));

	// Hidden through the plugin manager, it leaves the open selector; the loaded slot keeps its name.
	const std::string second = rack + " .insert[slot=1]";
	click(app, window, second + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-effect-menu.open").size() == 1; }));
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]").size() == 1; }));
	app.call("plugins.setHidden", {{"plugin", "test:gain"}, {"hidden", true}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]").empty(); }));
	CHECK(element(app, window, first + " .insert-name").at("text") == "GNUbase Test Gain");
	app.call("plugins.setHidden", {{"plugin", "test:gain"}, {"hidden", false}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]").size() == 1; }));

	// Only the active collection's effects show: another collection leaves it out until Default is active again.
	app.call("plugins.collectionAdd", {{"kind", "effect"}, {"name", "Few"}});
	app.call("plugins.collectionSetEntries",
		{{"kind", "effect"}, {"name", "Few"}, {"entries", Json::array({{{"type", "plugin"}, {"id", "builtin:eq"}}})}});
	app.call("plugins.collectionActivate", {{"kind", "effect"}, {"name", "Few"}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]").empty(); }));
	CHECK(!elements(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:eq\"]").empty());
	app.call("plugins.collectionActivate", {{"kind", "effect"}, {"name", "Default"}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-effect-menu menuitem[effect=\"test:gain\"]").size() == 1; }));
}
#endif

#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	// plugins.scan returns at once: the plugin is known only once its scan is done.
	void waitForTestPlugin(test::UiApp& app, const std::string& id)
	{
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json plugins = app.call("plugins.get").at("plugins");
				return std::any_of(
					plugins.begin(), plugins.end(), [&id](const Json& plugin) { return plugin.at("id") == id; });
			}));
	}

	void waitForGainPlugin(test::UiApp& app)
	{
		waitForTestPlugin(app, "test:gain");
	}

	// The open plugin editor header's window, or none.
	std::optional<ui::WindowId> pluginEditorHeader(test::UiApp& app)
	{
		for (const ui::Window* window : app.shell().windows())
		{
			Rml::Context& context = window->context();
			for (int index = 0; index < context.GetNumDocuments(); ++index)
				if (context.GetDocument(index)->GetId() == "plugin-editor-header")
					return window->id();
		}
		return std::nullopt;
	}

	ui::WindowId requirePluginEditorHeader(test::UiApp& app)
	{
		const std::optional<ui::WindowId> header = pluginEditorHeader(app);
		REQUIRE(header.has_value());
		return header.value_or(0);
	}

	std::string headerText(test::UiApp& app, ui::WindowId window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		REQUIRE(found.size() == 1);
		if (found[0].contains("children") && !found[0].at("children").empty())
			return found[0].at("children")[0].value("text", std::string());
		return found[0].value("text", std::string());
	}

	// The process of the one plugin host.
	uint32_t hostProcess(test::UiApp& app)
	{
		const Json hosts = app.call("pluginhost.get").at("hosts");
		REQUIRE(hosts.size() == 1);
		return hosts[0].at("process").get<uint32_t>();
	}

	// A hosted plugin's control panel in the rack, from the slot's context menu: a click on the slot opens the plugin's
	// own editor.
	void openGenericEditor(test::UiApp& app, Window window, const std::string& insert)
	{
		const std::string item = "menu.open .insert-menu-generic-editor";
		click(app, window, insert + " .insert-name", ui::MouseButton::Right);
		REQUIRE(app.waitUntil([&] { return elements(app, window, item).size() == 1; }));
		click(app, window, item);
		REQUIRE(app.waitUntil([&] { return has(element(app, window, insert), "open"); }));
	}

#ifdef _WIN32
	HWND hwndOf(ui::WindowId window)
	{
		return static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(ui::SdlWindowSystem::sdlWindow(window)),
			SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
	}

	// Whether the window is in front of the other one, as Windows has the top-level windows.
	bool inFrontOf(HWND window, HWND other)
	{
		std::vector<HWND> all;
		EnumWindows(
			[](HWND each, LPARAM list) -> BOOL
			{
				reinterpret_cast<std::vector<HWND>*>(list)->push_back(each);
				return TRUE;
			},
			reinterpret_cast<LPARAM>(&all));
		return std::find(all.begin(), all.end(), window) < std::find(all.begin(), all.end(), other);
	}

	bool topmostWindow(HWND window)
	{
		return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
	}

	// Windows' events for a new active window and for a window of this process being minimized or restored, without
	// doing it: this process is the engine's, so its windows are GNUbase's.
	void notifyForeground(HWND window)
	{
		NotifyWinEvent(EVENT_SYSTEM_FOREGROUND, window, OBJID_WINDOW, CHILDID_SELF);
	}

	void notifyMinimize(HWND window, bool minimized)
	{
		NotifyWinEvent(
			minimized ? EVENT_SYSTEM_MINIMIZESTART : EVENT_SYSTEM_MINIMIZEEND, window, OBJID_WINDOW, CHILDID_SELF);
	}
#endif
}
#endif

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("the insert rack's edit button opens and closes a hosted effect's own editor", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));

	engine::Client client(app.engine());
	const auto heard = [&](const std::string& name)
	{
		return app.waitUntil(
			[&]
			{
				while (const std::optional<engine::Message> message = client.wait(std::chrono::milliseconds(0)))
				{
					const auto* event = std::get_if<engine::Event>(&*message);
					if (event != nullptr && event->name == name && event->data.value("slot", uint64_t{0}) == slotId)
						return true;
				}
				return false;
			},
			std::chrono::seconds(30));
	};

	const std::string first = strip(guitar.channel) + " [section=inserts] .insert[slot=0]";
	// A rack that is made after another client opened the editor.
	const auto openRack = [&]
	{
		app.call("plugin.openEditor", {{"slot", slotId}});
		REQUIRE(heard("plugin.editorOpened"));
		app.shell().step(std::chrono::milliseconds(0)); // the UI has heard it too
		REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
		const Window opened = app.appUi().channelSettingsWindow();
		REQUIRE(app.waitUntil(
			[&] { return elements(app, opened, first).size() == 1 && !has(element(app, opened, first), "empty"); }));
		return opened;
	};
	// Switch to Generic Editor closes it all the same, and so does the first click on the edit button.
	const Window before = openRack();
	openGenericEditor(app, before, first);
	REQUIRE(heard("plugin.editorClosed"));
	app.shell().close(app.appUi().channelSettingsWindow());
	app.shell().step(std::chrono::milliseconds(0));
	const Window window = openRack();

	const std::string edit = first + " .insert-edit";
	click(app, window, edit);
	REQUIRE(heard("plugin.editorClosed"));
	CHECK_FALSE(has(element(app, window, first), "open"));
	app.shell().step(std::chrono::milliseconds(0));

	click(app, window, edit);
	REQUIRE(heard("plugin.editorOpened"));
	CHECK_FALSE(has(element(app, window, first), "open")); // the control panel stays closed
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, edit);
	REQUIRE(heard("plugin.editorClosed"));
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, edit);
	REQUIRE(heard("plugin.editorOpened"));

	// A click on the slot opens the editor too (reference manual p. 563), which stays open with the next one, and shows
	// it again if Window > Hide Plug-in Windows hid it.
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, edit);
	REQUIRE(heard("plugin.editorClosed"));
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, first + " .insert-name");
	REQUIRE(heard("plugin.editorOpened"));
	CHECK_FALSE(has(element(app, window, first), "open"));
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(heard("plugin.editorHidden"));
	click(app, window, first + " .insert-name");
	REQUIRE(heard("plugin.editorShown"));

	// The slot's menu has the control panel, which takes the editor's place and closes with a click on the slot.
	openGenericEditor(app, window, first);
	REQUIRE(heard("plugin.editorClosed"));
	click(app, window, first + " .insert-name");
	CHECK_FALSE(has(element(app, window, first), "open"));
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, edit);
	REQUIRE(heard("plugin.editorOpened"));

	// A plugin that can't open an editor, here because its host process is gone, gets the control panel instead.
	const Json hosts = app.call("pluginhost.get").at("hosts");
	REQUIRE(hosts.size() == 1);
	REQUIRE(app.engine().pluginHosts().kill(hosts[0].at("process").get<uint32_t>()));
	REQUIRE(heard("plugin.editorClosed"));
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, edit);
	CHECK(app.waitUntil([&] { return has(element(app, window, first), "open"); }, std::chrono::seconds(30)));
}
#endif

TEST_CASE("the engine hears which window the plugins' editors stay in front of on Wayland", "[ui]")
{
	test::UiApp app({1280, 800});
	const auto owner = [&] { return app.engine().pluginHosts().editorOwner(); };
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(owner().empty()); // as on every other window system

	// As SDL does once the compositor has given the window its handle.
	SDL_Window* const window = ui::SdlWindowSystem::sdlWindow(app.appUi().mainWindow().id());
	const auto name = [window](const char* handle)
	{
		return SDL_SetStringProperty(
			SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_EXPORT_HANDLE_STRING, handle);
	};
	REQUIRE(name("exported-7"));
	CHECK(app.waitUntil([&] { return owner() == "exported-7"; }, std::chrono::seconds(30)));
	REQUIRE(name("exported-8"));
	CHECK(app.waitUntil([&] { return owner() == "exported-8"; }, std::chrono::seconds(30)));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("Window > Hide, Show and Close All Plug-in Windows covers hosted plugin editors", "[ui]")
{
	// Reference manual pp. 566, 983-984: Hide Plug-in Windows, Show Plug-in Windows and Close All Plug-in Windows.
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "editor.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForTestPlugin(app, "test:editor");

	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:editor"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	engine::Client client(app.engine());
	const auto heard = [&](const std::string& name)
	{
		return app.waitUntil(
			[&]
			{
				while (const std::optional<engine::Message> message = client.wait(std::chrono::milliseconds(0)))
				{
					const auto* event = std::get_if<engine::Event>(&*message);
					if (event != nullptr && event->name == name && event->data.value("slot", uint64_t{0}) == slotId)
						return true;
				}
				return false;
			},
			std::chrono::seconds(30));
	};
	app.call("plugin.openEditor", {{"slot", slotId}});
	REQUIRE(heard("plugin.editorOpened"));
	app.shell().step(std::chrono::milliseconds(0));

	// With only a plugin editor open, both commands are enabled.
	const std::string hide = "#window-menu menuitem[command=window.hidePluginWindows]";
	const std::string close = "#window-menu menuitem[command=window.closePluginWindows]";
	const auto has = [&](const std::string& selector, const char* attribute)
	{ return elements(app, std::nullopt, selector).at(0).at("attributes").contains(attribute); };
	REQUIRE(app.waitUntil([&] { return !has(hide, "disabled") && !has(close, "disabled"); }));

	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(heard("plugin.editorHidden"));
	REQUIRE(app.waitUntil([&] { return has(hide, "checked"); }));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(heard("plugin.editorShown"));
	REQUIRE(app.waitUntil([&] { return !has(hide, "checked"); }));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(heard("plugin.editorHidden"));
	REQUIRE(app.waitUntil([&] { return has(hide, "checked"); }));

	app.keys().run("window.closePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(heard("plugin.editorClosed"));
	REQUIRE(app.waitUntil([&] { return has(hide, "disabled") && has(close, "disabled") && !has(hide, "checked"); }));
}

TEST_CASE("key commands run for the keys a plugin editor didn't handle", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	test::setPatientDeadlines(app.engine()); // a late block would lose its key
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "editor.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForTestPlugin(app, "test:editor");

	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:editor"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	engine::Client client(app.engine());
	app.call("plugin.openEditor", {{"slot", slotId}});
	REQUIRE(app.waitUntil(
		[&]
		{
			while (const std::optional<engine::Message> message = client.wait(std::chrono::milliseconds(0)))
				if (const auto* event = std::get_if<engine::Event>(&*message); event != nullptr &&
					event->name == "plugin.editorOpened" && event->data.value("slot", uint64_t{0}) == slotId)
					return true;
			return false;
		},
		std::chrono::seconds(30)));

	// test:editor's parameters (pluginhost/testformat.cpp): Request 5 sends a key through HostGui; Scancode is the USB
	// HID usage, Character its Unicode value, Modifiers Shift 1, Control 2, Alt 4, Command 8, and Key flags 1 a
	// release and 2 a repeat.
	const auto set = [&](uint32_t parameter, double value)
	{
		app.call("parameter.set",
			{{"channel", guitar.channel}, {"target", {{"type", "plugin"}, {"slot", slotId}, {"parameter", parameter}}},
				{"value", value}});
	};
	const auto render = [&] { app.call("audio.render", {{"frames", 64}}); };
	const auto sendKey = [&](double scancode, double character, double modifiers, double flags)
	{
		set(1, 0.0);
		render();
		set(5, scancode);
		set(6, character);
		set(7, modifiers);
		set(8, flags);
		render();
		set(1, 5.0);
		render();
		set(1, 0.0);
		render();
	};
	// Scancode 44 is Space (character 32): Start/Stop.
	sendKey(44.0, 32.0, 0.0, 0.0);
	REQUIRE(
		app.waitUntil([&] { return app.call("transport.get").at("playing").get<bool>(); }, std::chrono::seconds(30)));
	sendKey(44.0, 32.0, 0.0, 0.0);
	REQUIRE(
		app.waitUntil([&] { return !app.call("transport.get").at("playing").get<bool>(); }, std::chrono::seconds(30)));
}
#endif

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("the insert rack's effect control panel shows and edits a hosted effect's parameters", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);

	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	app.call("audio.updatePlugins");

	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));
	const std::string first = rack + " .insert[slot=0]";
	openGenericEditor(app, window, first);
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "open"); }));

	// The slot's hosted effect reports its Gain through parameter.list; the panel shows it like a built-in effect's
	// parameter, with the plugin's unit.
	const std::string gain = first + " valuefield[control=inserts-0-parameter-1]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, gain).size() == 1; }, std::chrono::seconds(30)));
	CHECK(elements(app, window, first + " .insert-panel .insert-presets").size() == 1);
	CHECK(element(app, window, first + " .inspector-row[row=\"1\"] .inspector-label").at("text") == "Gain");
	CHECK(element(app, window, gain + " .valuefield-text").at("text") == "0.0 dB");
	const Json target = {{"type", "plugin"}, {"slot", slotId}, {"parameter", 1}};
	const auto value = [&]
	{
		return app.call("parameter.get", {{"channel", guitar.channel}, {"target", target}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto shown = [&](const std::string& text)
	{ return element(app, window, gain + " .valuefield-text").at("text") == text; };

	// Typing a value sends parameter.set with the slot's plugin target, as one undo step.
	const int64_t position = app.call("history.get").at("position").get<int64_t>();
	type(app, window, gain, "-6");
	REQUIRE(app.waitUntil([&] { return value() == -6.0; }));
	CHECK(app.call("history.get").at("position").get<int64_t>() == position + 1);
	REQUIRE(app.waitUntil([&] { return shown("-6.0 dB"); }));

	// Another client sets it, and undo shows the engine's value again.
	app.call("parameter.set", {{"channel", guitar.channel}, {"target", target}, {"value", 3.0}});
	REQUIRE(app.waitUntil([&] { return shown("3.0 dB"); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return value() == -6.0; }));
	REQUIRE(app.waitUntil([&] { return shown("-6.0 dB"); }));

	// The parameter's context menu names it for Quick Controls, like a built-in effect's.
	click(app, window, gain, ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").size() == 1; }));
	CHECK(element(app, window, "#mixer-insert-menu .insert-menu-add-qc .qc-label").at("text") ==
		"Add \"Gain\" to Quick Controls");
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").empty(); }));

	// Loading a preset replaces the reported value, and the panel shows the newly loaded one.
	click(app, window, first + " .insert-panel .insert-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-preset-menu.open").size() == 1; }));
	const std::string loud = R"(#mixer-preset-menu menuitem.insert-preset[preset-source="plugin"][preset-name="Loud"])";
	REQUIRE(app.waitUntil([&] { return elements(app, window, loud).size() == 1; }, std::chrono::seconds(30)));
	click(app, window, loud);
	REQUIRE(app.waitUntil([&] { return value() == 6.0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return shown("6.0 dB"); }, std::chrono::seconds(30)));
}
#endif

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE(
	"the insert rack's Preset Management pop-up lists, loads, saves and removes a slot's presets and follows another "
	"client",
	"[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);

	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Json slot = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}}).at("slot");
	const uint64_t slotId = slot.at("id").get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	app.call("audio.updatePlugins");
	Json gainTarget;
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json parameters = app.call("parameter.list", {{"channel", guitar.channel}}).at("parameters");
			const auto found = std::find_if(parameters.begin(), parameters.end(),
				[&](const Json& parameter)
				{
					const Json& target = parameter.at("target");
					return target.at("type") == "plugin" && target.at("slot") == slotId &&
						parameter.at("name") == "Gain";
				});
			if (found == parameters.end())
				return false;
			gainTarget = found->at("target");
			return true;
		},
		std::chrono::seconds(30)));
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));

	const std::string first = rack + " .insert[slot=0]";
	const std::string menu = "#mixer-preset-menu";
	const std::string saveItem = menu + " .insert-preset-save";
	const std::string deleteItem = menu + " .insert-preset-delete";
	const auto item = [&menu](const char* source, const std::string& name)
	{ return menu + " menuitem.insert-preset[preset-source=\"" + source + "\"][preset-name=\"" + name + "\"]"; };
	const auto removeItem = [&menu](const std::string& name)
	{ return menu + " menuitem.insert-preset-remove[preset-name=\"" + name + "\"]"; };
	const auto presets = [&] { return app.call("plugin.presets", {{"slot", slotId}}).at("presets"); };
	const auto hasPreset = [&](const char* source, const std::string& name)
	{
		const Json list = presets();
		return std::any_of(list.begin(), list.end(),
			[&](const Json& preset) { return preset.at("source") == source && preset.at("name") == name; });
	};
	const auto parameterValue = [&]
	{
		return app.call("parameter.get", {{"channel", guitar.channel}, {"target", gainTarget}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto openPresets = [&]
	{
		click(app, window, first + " .insert-panel .insert-presets");
		REQUIRE(app.waitUntil([&] { return elements(app, window, menu + ".open").size() == 1; }));
	};
	const auto visible = [&](const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found[0].value("visible", false);
	};

	// A loaded slot's control panel has the Preset Management pop-up at its top; the slot row has no presets button,
	// and an empty slot has none. The pop-up lists the plugin's factory presets once the background discovery finishes.
	openGenericEditor(app, window, first);
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "open"); }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-panel .insert-presets").size() == 1; }));
	CHECK(elements(app, window, first + " .inspector-row button.insert-presets").empty());
	CHECK(elements(app, window, rack + " .insert[slot=1] .insert-presets").empty());
	openPresets();
	REQUIRE(app.waitUntil([&] { return elements(app, window, menu + " menuitem.insert-preset").size() == 3; }));
	CHECK(elements(app, window, item("plugin", "Unity")).size() == 1);
	CHECK(elements(app, window, item("plugin", "Loud")).size() == 1);
	CHECK(elements(app, window, item("plugin", "Quiet")).size() == 1);
	CHECK(element(app, window, deleteItem).at("attributes").contains("disabled"));

	// Choosing a preset loads it into the slot's plugin.
	click(app, window, item("plugin", "Loud"));
	REQUIRE(app.waitUntil([&] { return parameterValue() == 6.0; }));

	// Save Preset... asks for a name and saves the live state as a user preset.
	openPresets();
	REQUIRE(app.waitUntil([&] { return elements(app, window, saveItem).size() == 1; }));
	click(app, window, saveItem);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#insert-preset-dialog").size() == 1; }));
	CHECK(element(app, window, "#insert-preset-ok").at("attributes").contains("disabled"));
	CHECK(element(app, window, "#insert-preset-ok").at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.insertPreset.ok"));
	CHECK(element(app, window, "#insert-preset-ok").at("attributes").value("help", "") !=
		app.appUi().strings().text("help.dialog.insertFxChainPreset.ok"));
	click(app, window, "#insert-preset-name");
	app.ui().text(window, "Stage");
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, window, "#insert-preset-ok").size() == 1 &&
				!element(app, window, "#insert-preset-ok").at("attributes").contains("disabled");
		}));
	click(app, window, "#insert-preset-ok");
	REQUIRE(app.waitUntil([&] { return hasPreset("user", "Stage"); }));

	// The user preset loads back, of the two kinds the menu lists.
	openPresets();
	REQUIRE(app.waitUntil([&] { return elements(app, window, item("plugin", "Unity")).size() == 1; }));
	click(app, window, item("plugin", "Unity"));
	REQUIRE(app.waitUntil([&] { return parameterValue() == 0.0; }));
	openPresets();
	REQUIRE(app.waitUntil([&] { return elements(app, window, item("user", "Stage")).size() == 1; }));
	click(app, window, item("user", "Stage"));
	REQUIRE(app.waitUntil([&] { return parameterValue() == 6.0; }));

	// The open list follows a user preset that another client saves and removes.
	openPresets();
	REQUIRE(app.waitUntil([&] { return elements(app, window, item("user", "Stage")).size() == 1; }));
	app.call("plugin.savePreset", {{"slot", slotId}, {"name", "Remote"}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, item("user", "Remote")).size() == 1; }));
	app.call("plugin.removePreset", {{"slot", slotId}, {"name", "Remote"}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, item("user", "Remote")).empty(); }));

	// Delete Preset's submenu removes a user preset through plugin.removePreset, and the list drops it.
	REQUIRE(app.waitUntil([&] { return elements(app, window, removeItem("Stage")).size() == 1; }));
	app.ui().move(window, {deleteItem, 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return visible(removeItem("Stage")); }));
	click(app, window, removeItem("Stage"));
	REQUIRE(app.waitUntil([&] { return !hasPreset("user", "Stage"); }));
	openPresets();
	REQUIRE(app.waitUntil([&] { return elements(app, window, menu + " menuitem.insert-preset").size() == 3; }));
	CHECK(elements(app, window, item("user", "Stage")).empty());
	CHECK(element(app, window, deleteItem).at("attributes").contains("disabled"));
}

TEST_CASE(
	"the insert rack's preset browser lists favorites first, filters its results and reverts the last setting", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);

	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Json slot = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}}).at("slot");
	const uint64_t slotId = slot.at("id").get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	app.call("audio.updatePlugins");
	Json gainTarget;
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json parameters = app.call("parameter.list", {{"channel", guitar.channel}}).at("parameters");
			const auto found = std::find_if(parameters.begin(), parameters.end(),
				[&](const Json& parameter)
				{
					const Json& target = parameter.at("target");
					return target.at("type") == "plugin" && target.at("slot") == slotId &&
						parameter.at("name") == "Gain";
				});
			if (found == parameters.end())
				return false;
			gainTarget = found->at("target");
			return true;
		},
		std::chrono::seconds(30)));
	const auto parameterValue = [&]
	{
		return app.call("parameter.get", {{"channel", guitar.channel}, {"target", gainTarget}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	app.call("plugin.savePreset",
		{{"slot", slotId}, {"name", "Warm"}, {"attributes", {{"category", "Pad"}, {"style", "Warm"}}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json listed = app.call("plugin.presets", {{"slot", slotId}}).at("presets");
			return std::any_of(listed.begin(), listed.end(),
				[](const Json& preset) { return preset.at("source") == "user" && preset.at("name") == "Warm"; });
		},
		std::chrono::seconds(30)));

	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	const std::string first = rack + " .insert[slot=0]";
	const std::string field = first + " .insert-preset-field";
	const std::string dialog = "#instrument-presets-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-name").size() == 1; }));
	openGenericEditor(app, window, first);
	REQUIRE(app.waitUntil([&] { return elements(app, window, field).size() == 1; }));
	click(app, window, field);
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));

	const auto options = [&] { return test::selectOptions(app, "#instrument-preset-list", window); };
	const auto ready = [&]
	{
		const Json load = elements(app, window, "#instrument-preset-load");
		return load.size() == 1 && !load.at(0).at("attributes").contains("disabled");
	};
	const auto names = [&]
	{
		std::vector<std::string> result;
		for (const Json& option : options())
			result.push_back(option.at("text").get<std::string>());
		return result;
	};
	const auto selectedValue = [&](const std::string& selector)
	{
		for (const Json& option : test::selectOptions(app, selector, window))
			if (option.at("selected").get<bool>())
				return option.at("value").get<std::string>();
		return std::string();
	};
	const auto choose = [&](const std::string& selector, const std::string& value)
	{
		const Json listed = test::selectOptions(app, selector, window);
		size_t wanted = listed.size();
		size_t current = 0;
		for (size_t i = 0; i < listed.size(); ++i)
		{
			if (listed[i].at("value") == value)
				wanted = i;
			if (listed[i].at("selected").get<bool>())
				current = i;
		}
		REQUIRE(wanted < listed.size());
		click(app, window, selector);
		while (current < wanted)
		{
			app.ui().key(window, "Down");
			++current;
		}
		while (current > wanted)
		{
			app.ui().key(window, "Up");
			--current;
		}
		click(app, window, selector);
		REQUIRE(app.waitUntil([&] { return selectedValue(selector) == value; }));
	};
	const auto search = [&](const std::string& text)
	{
		click(app, window, "#instrument-preset-search");
		app.ui().key(window, "Mod+A");
		app.ui().key(window, "Backspace");
		if (!text.empty())
			app.ui().text(window, text);
		app.shell().step(std::chrono::milliseconds(0));
	};

	REQUIRE(app.waitUntil([&] { return options().size() == 4; }, std::chrono::seconds(30)));
	CHECK(names() == std::vector<std::string>{"Unity", "Loud", "Quiet", "Warm"});

	// The Results list filters by text, category and style attributes.
	search("lou");
	REQUIRE(app.waitUntil([&] { return names() == std::vector<std::string>{"Loud"}; }));
	search("");
	REQUIRE(app.waitUntil([&] { return names().size() == 4; }));
	choose("#instrument-preset-filter-category", "Pad");
	REQUIRE(app.waitUntil([&] { return names() == std::vector<std::string>{"Warm"}; }));
	choose("#instrument-preset-filter-category", "");
	REQUIRE(app.waitUntil([&] { return names().size() == 4; }));
	choose("#instrument-preset-filter-style", "Warm");
	REQUIRE(app.waitUntil([&] { return names() == std::vector<std::string>{"Warm"}; }));
	choose("#instrument-preset-filter-style", "");
	REQUIRE(app.waitUntil([&] { return names().size() == 4; }));

	// Marking a plugin preset as a favorite lists it first, and the engine keeps the mark.
	choose("#instrument-preset-list", "3"); // Quiet
	click(app, window, "#instrument-preset-favorite");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json listed = app.call("plugin.presets", {{"slot", slotId}}).at("presets");
			return std::any_of(listed.begin(), listed.end(),
				[](const Json& preset) { return preset.at("name") == "Quiet" && preset.at("favorite") == true; });
		}));
	REQUIRE(app.waitUntil([&] { return names() == std::vector<std::string>{"Quiet", "Unity", "Loud", "Warm"}; }));
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, "#instrument-preset-favorite").at("attributes").contains("checked"); }));

	// Loading keeps the browser open; Revert to Last Setting returns to the preset selected when it opened.
	click(app, window, "#instrument-preset-load");
	REQUIRE(app.waitUntil([&] { return parameterValue() == -12.0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return ready(); }));
	CHECK(elements(app, window, dialog).size() == 1);
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
	click(app, window, field);
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return options().size() == 4; }));
	CHECK(!element(app, window, "#instrument-preset-revert").at("attributes").contains("disabled"));
	choose("#instrument-preset-list", "2"); // Loud
	click(app, window, "#instrument-preset-load");
	REQUIRE(app.waitUntil([&] { return parameterValue() == 6.0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return ready(); }));
	CHECK(elements(app, window, dialog).size() == 1);
	click(app, window, "#instrument-preset-revert");
	REQUIRE(app.waitUntil([&] { return parameterValue() == -12.0; }, std::chrono::seconds(30)));
	CHECK(elements(app, window, dialog).size() == 1);
	REQUIRE(app.waitUntil([&] { return selectedValue("#instrument-preset-list") == "3"; }));

	// Revert follows a renamed last preset and turns off when that preset is removed.
	choose("#instrument-preset-list", "4"); // Warm
	click(app, window, "#instrument-preset-load");
	REQUIRE(app.waitUntil([&] { return parameterValue() == 0.0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return ready(); }));
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
	click(app, window, field);
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return options().size() == 4; }));
	click(app, window, "#instrument-preset-name");
	app.ui().key(window, "Mod+A");
	app.ui().key(window, "Backspace");
	app.ui().text(window, "Cosy");
	click(app, window, "#instrument-preset-rename");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json listed = app.call("plugin.presets", {{"slot", slotId}}).at("presets");
			return std::any_of(listed.begin(), listed.end(),
				[](const Json& preset) { return preset.at("name") == "Cosy" && preset.at("current") == true; });
		}));
	REQUIRE(app.waitUntil([&] { return options().size() == 4; }));
	choose("#instrument-preset-list", "2"); // Loud
	click(app, window, "#instrument-preset-load");
	REQUIRE(app.waitUntil([&] { return parameterValue() == 6.0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return ready(); }));
	click(app, window, "#instrument-preset-revert");
	REQUIRE(app.waitUntil([&] { return parameterValue() == 0.0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return selectedValue("#instrument-preset-list") == "4"; }));
	click(app, window, "#instrument-preset-remove");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json listed = app.call("plugin.presets", {{"slot", slotId}}).at("presets");
			return std::none_of(
				listed.begin(), listed.end(), [](const Json& preset) { return preset.at("name") == "Cosy"; });
		}));
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, "#instrument-preset-revert").at("attributes").contains("disabled"); }));
}
#endif

TEST_CASE(
	"the insert rack divides pre-fader and post-fader slots, and its divider moves from a slot's menu and by drag",
	"[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "builtin:gainPan"}});
	app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "builtin:eq"}});
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));
	const auto preFaderSlots = [&]
	{
		const Json project = app.call("project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id").get<uint64_t>() == guitar.channel)
				return channel.at("preFaderSlots").get<int>();
		return -1;
	};
	const std::string first = rack + " .insert[slot=0]";
	const std::string second = rack + " .insert[slot=1]";
	const auto divider = [&rack](int gap) { return rack + " .insert-divider[gap=\"" + std::to_string(gap) + "\"]"; };

	// All sixteen slots start before the fader, with the divider after the last one.
	CHECK(preFaderSlots() == 16);
	CHECK(elements(app, window, rack + " .insert-divider").size() == 17);
	CHECK(has(element(app, window, divider(16)), "at"));
	CHECK(has(element(app, window, first), "pre-fader"));
	CHECK(has(element(app, window, second), "pre-fader"));
	CHECK(!has(element(app, window, second), "post-fader"));

	// A pre-fader slot's context menu makes it the last pre-fader slot (reference manual p. 477).
	click(app, window, first + " .insert-name", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").size() == 1; }));
	CHECK(!element(app, window, "#mixer-insert-menu .insert-menu-last-pre")
			.value("attributes", Json::object())
			.contains("disabled"));
	click(app, window, "#mixer-insert-menu .insert-menu-last-pre");
	REQUIRE(app.waitUntil([&] { return preFaderSlots() == 1; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, divider(1)), "at"); }));
	CHECK(!has(element(app, window, divider(16)), "at"));
	CHECK(has(element(app, window, first), "pre-fader"));
	CHECK(has(element(app, window, second), "post-fader"));
	CHECK(!has(element(app, window, second), "pre-fader"));

	// A post-fader slot isn't offered as the last pre-fader slot.
	click(app, window, second + " .insert-name", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").size() == 1; }));
	CHECK(element(app, window, "#mixer-insert-menu .insert-menu-last-pre")
			.value("attributes", Json::object())
			.contains("disabled"));
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").empty(); }));

	// Dragging the divider below the third slot moves the first three before the fader, in one undo step.
	const Json row = element(app, window, rack + " .insert[slot=3]");
	const int x = row.at("box").at("x").get<int>() + (row.at("box").at("width").get<int>() / 2);
	const int y = row.at("box").at("y").get<int>() + 1;
	app.ui().drag(window, {divider(1), 0, std::nullopt}, ui::Target{"", 0, ui::Point{x, y}});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return preFaderSlots() == 3; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, divider(3)), "at"); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return has(element(app, window, rack + " .insert[slot=2]"), "pre-fader") &&
				has(element(app, window, rack + " .insert[slot=3]"), "post-fader");
		}));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return preFaderSlots() == 1; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, divider(1)), "at"); }));
}

TEST_CASE("the insert rack's program, A/B apply, copy and paste setting controls and the Inserts header's FX chain "
		  "preset menu work in the inspector",
	"[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const auto insert = [&]
	{
		return app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t slotId = insert();
	const uint64_t other = insert();
	app.appUi().docking().open("inspector");
	const std::vector<uint64_t> tracks = {guitar.track};
	REQUIRE(app.waitUntil(
		[&]
		{
			app.appUi().trackList()->select(tracks);
			return app.appUi().trackList()->selection() == tracks;
		}));
	const Window window;
	const std::string section = ".inspector [section=inserts]";
	const std::string first = section + " .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + " .insert:not(.empty)").size() == 2; }));

	const auto targetOf = [](uint64_t slot) { return Json{{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}; };
	const auto value = [&](uint64_t slot)
	{
		return app.call("parameter.get", {{"channel", guitar.channel}, {"target", targetOf(slot)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto setValue = [&](double setting)
	{
		app.call("parameter.set", {{"channel", guitar.channel}, {"target", targetOf(slotId)}, {"value", setting}});
		app.call("audio.render", {{"frames", 64}});
	};
	const auto jobDone = [&](const std::string& kind)
	{
		const Json jobs = app.call("job.list").at("jobs");
		return std::any_of(jobs.begin(), jobs.end(),
			[&](const Json& job) { return job.at("kind") == kind && job.at("state") == "done"; });
	};
	const auto lastAction = [&] { return app.call("history.get").at("steps").back().value("action", std::string()); };

	// The sections above Inserts are closed, so that its rows and panels fit a low window.
	for (const char* above : {"basics", "routing"})
	{
		const std::string closed = std::string(".inspector [section=") + above + "]";
		if (!has(element(app, window, closed), "collapsed"))
			click(app, window, closed + " .section-header");
	}
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-panel .insert-step").size() == 2; }));

	// Apply Current Settings copies the active A settings to B (p. 564).
	setValue(-6.0);
	CHECK(element(app, window, first + " .insert-ab-apply").at("text") == "A→B");
	click(app, window, first + " .insert-ab-apply");
	REQUIRE(app.waitUntil([&] { return lastAction() == "Apply plugin settings to A and B"; }));
	setValue(3.0);
	click(app, window, first + " .insert-ab");
	REQUIRE(app.waitUntil([&] { return value(slotId) == -6.0; }));
	REQUIRE(app.waitUntil([&] { return element(app, window, first + " .insert-ab-apply").at("text") == "B→A"; }));

	// Copy and Paste <plug-in> Setting in the slot's context menu take the settings to another instance (p. 570).
	click(app, window, first + " .insert-name", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#inspector-insert-menu.open").size() == 1; }));
	CHECK(element(app, window, "#inspector-insert-menu .insert-menu-copy").at("text") == "Copy Gain and pan Setting");
	click(app, window, "#inspector-insert-menu .insert-menu-copy");
	REQUIRE(app.waitUntil([&] { return jobDone("plugin.copySettings"); }));
	CHECK(value(other) == 0.0);
	click(app, window, section + " .insert[slot=1] .insert-name", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#inspector-insert-menu.open").size() == 1; }));
	click(app, window, "#inspector-insert-menu .insert-menu-paste");
	REQUIRE(app.waitUntil([&] { return value(other) == -6.0; }));

	// Load Previous and Next Program step through the plugin's presets (p. 564).
	const auto presetCount = [&] { return app.call("plugin.presets", {{"slot", slotId}}).at("presets").size(); };
	app.call("plugin.savePreset", {{"slot", slotId}, {"name", "Low"}});
	REQUIRE(app.waitUntil([&] { return presetCount() == 1; }));
	setValue(6.0);
	app.call("plugin.savePreset", {{"slot", slotId}, {"name", "High"}});
	REQUIRE(app.waitUntil([&] { return presetCount() == 2; }));
	// With no current preset, Next loads the first by name (High); Previous then wraps to the last (Low).
	for (const auto& [step, loaded] : {std::pair{"1", 6.0}, std::pair{"-1", -6.0}})
	{
		setValue(0.0);
		click(app, window, first + " .insert-panel .insert-step[step=\"" + step + "\"]");
		REQUIRE(app.waitUntil([&, expected = loaded] { return value(slotId) == expected; }));
	}

	// The Inserts header's menu saves, loads and deletes the channel's inserts as an FX chain preset (pp. 570-571).
	const std::string header = section + " .section-header";
	const std::string menu = "#inspector-chain-menu";
	const std::string loads = menu + " .insert-chain-loads";
	const std::string load = menu + " .insert-chain-load[preset-name=\"Stage\"]";
	const std::string remove = menu + " .insert-chain-remove[preset-name=\"Stage\"]";
	const auto openChainMenu = [&]
	{
		click(app, window, header, ui::MouseButton::Right);
		REQUIRE(app.waitUntil([&] { return elements(app, window, menu + ".open").size() == 1; }));
	};
	const auto chainPresets = [&] { return app.call("channel.fxChainPresets").at("presets"); };
	const auto chooseFromSubmenu = [&](const std::string& submenu, const std::string& item)
	{
		REQUIRE(app.waitUntil([&] { return elements(app, window, item).size() == 1; }));
		app.ui().move(window, {submenu, 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&] { return element(app, window, item).value("visible", false); }));
		click(app, window, item);
	};
	openChainMenu();
	click(app, window, menu + " .insert-chain-save");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#insert-preset-dialog").size() == 1; }));
	CHECK(element(app, window, "#insert-preset-dialog .dialog-titlebar").at("text") == "Save FX Chain Preset");
	CHECK(element(app, window, "#insert-preset-ok").at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.insertFxChainPreset.ok"));
	CHECK(element(app, window, "#insert-preset-ok").at("attributes").value("help", "") !=
		app.appUi().strings().text("help.dialog.insertPreset.ok"));
	click(app, window, "#insert-preset-name");
	app.ui().text(window, "Stage");
	REQUIRE(app.waitUntil(
		[&] { return !element(app, window, "#insert-preset-ok").at("attributes").contains("disabled"); }));
	click(app, window, "#insert-preset-ok");
	REQUIRE(app.waitUntil([&] { return chainPresets().size() == 1; }));

	app.call("plugin.remove", {{"slot", other}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + " .insert:not(.empty)").size() == 1; }));
	openChainMenu();
	chooseFromSubmenu(loads, load);
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel).size() == 2; }));
	CHECK(lastAction() == "Load FX chain preset");

	openChainMenu();
	chooseFromSubmenu(menu + " .insert-chain-removes", remove);
	REQUIRE(app.waitUntil([&] { return chainPresets().empty(); }));
	openChainMenu();
	REQUIRE(app.waitUntil([&] { return element(app, window, loads).at("attributes").contains("disabled"); }));
}

TEST_CASE("the Inserts header of a channel's and a bus's mixer strip and of the channel settings window saves, loads "
		  "and deletes FX chain presets",
	"[ui]")
{
	const std::string on = GENERATE("channel strip", "bus strip", "channel settings");
	CAPTURE(on);
	test::UiApp app({1280, 800});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const uint64_t owner = on == "bus strip" ? busId(app, "output") : guitar.channel;
	app.call("plugin.insert", {{"channel", owner}, {"plugin", "builtin:gainPan"}});
	Window window;
	if (on == "channel settings")
	{
		REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
		window = app.appUi().channelSettingsWindow();
	}
	else
	{
		app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
		window = app.appUi().mixerWindow(1);
		click(app, window, "#mixer-layout");
		click(app, window, "#mixer-layout-pane [setup-section=inserts]");
		app.ui().key(window, "Escape");
	}
	const std::string section = strip(owner) + " [section=inserts]";
	const std::string menu = "#mixer-chain-menu";
	const auto presets = [&] { return app.call("channel.fxChainPresets").at("presets"); };
	const auto openMenu = [&]
	{
		REQUIRE(app.waitUntil([&] { return elements(app, window, section + " .insert:not(.empty)").size() == 1; }));
		click(app, window, section + " .mixer-inserts-header", ui::MouseButton::Right);
		REQUIRE(app.waitUntil([&] { return elements(app, window, menu + ".open").size() == 1; }));
	};
	const auto choose = [&](const std::string& submenu, const std::string& item)
	{
		const std::string chosen = menu + " " + item + "[preset-name=\"Stage\"]";
		REQUIRE(app.waitUntil([&] { return elements(app, window, chosen).size() == 1; }));
		app.ui().move(window, {menu + " " + submenu, 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&] { return element(app, window, chosen).value("visible", false); }));
		click(app, window, chosen);
	};

	openMenu();
	click(app, window, menu + " .insert-chain-save");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#insert-preset-dialog").size() == 1; }));
	click(app, window, "#insert-preset-name");
	app.ui().text(window, "Stage");
	REQUIRE(app.waitUntil(
		[&] { return !element(app, window, "#insert-preset-ok").at("attributes").contains("disabled"); }));
	click(app, window, "#insert-preset-ok");
	REQUIRE(app.waitUntil([&] { return presets().size() == 1; }));
	CHECK(presets().at(0).at("plugins") == Json::array({"builtin:gainPan"}));

	// Onto the strip whose header it is, not onto another.
	const Json before = slotsOf(app, owner);
	openMenu();
	choose(".insert-chain-loads", ".insert-chain-load");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json now = slotsOf(app, owner);
			return now.size() == 1 && now.at(0).at("id") != before.at(0).at("id");
		}));
	CHECK(slotsOf(app, bass.channel).empty());

	openMenu();
	choose(".insert-chain-removes", ".insert-chain-remove");
	CHECK(app.waitUntil([&] { return presets().empty(); }));
}

TEST_CASE("the step filter's control panel has a grid editor for its 256 steps", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added track = addTrack(app, "audio", "Steps");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", track.channel}, {"plugin", "builtin:stepFilter"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(app.appUi().openChannelSettings(track.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(track.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-name").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, first), "empty"); }));
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .effect-grid").size() == 2; }));
	CHECK(elements(app, window, first + " .effect-grid-cell").size() == 256);
	CHECK(elements(app, window, first + " .effect-grid-row").size() == 16);
	CHECK(elements(app, window, first + " .effect-grid-title")[0].at("text") == "Cutoff steps");
	CHECK(elements(app, window, first + " .effect-grid-title")[1].at("text") == "Resonance steps");
	CHECK(elements(app, window, first + " .effect-grid-label")[0].at("text") == "Pattern 1");
	CHECK(elements(app, window, first + " .inspector-row[row=\"16\"]").empty());
	const std::string cell = first + " valuefield[control=inserts-0-parameter-16]";
	REQUIRE(elements(app, window, cell).size() == 1);
	type(app, window, cell, "75");
	const Json target = {{"type", "plugin"}, {"slot", slotId}, {"parameter", 16}};
	REQUIRE(app.waitUntil(
		[&]
		{
			return std::abs(app.call("parameter.get", {{"channel", track.channel}, {"target", target}})
								.at("parameter")
								.at("value")
								.get<double>() -
					   75.0) < 1e-6;
		}));
	REQUIRE(app.waitUntil([&] { return element(app, window, cell + " .valuefield-text").at("text") == "75 %"; }));
}

TEST_CASE("the multi-effect's control panel shows its modules, type controls and curve points", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added track = addTrack(app, "audio", "Mod");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", track.channel}, {"plugin", "builtin:multiEffect"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(app.appUi().openChannelSettings(track.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(track.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-name").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, first), "empty"); }));
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .effect-module").size() == 6; }));
	CHECK(elements(app, window, first + " .effect-curve-fader").size() == 48);
	CHECK(elements(app, window, first + " select[control=inserts-0-parameter-100]").size() == 1);
	const std::string mix = first + " valuefield[control=inserts-0-parameter-102]";
	REQUIRE(elements(app, window, mix).size() == 1);
	CHECK(has(element(app, window, first + " .effect-module[module=\"0\"] [module-type=\"3\"]"), "effect-hidden"));
	type(app, window, mix, "60");
	const Json mixTarget = {{"type", "plugin"}, {"slot", slotId}, {"parameter", 102}};
	REQUIRE(app.waitUntil(
		[&]
		{
			return std::abs(app.call("parameter.get", {{"channel", track.channel}, {"target", mixTarget}})
								.at("parameter")
								.at("value")
								.get<double>() -
					   60.0) < 1e-6;
		}));
	const Json typeTarget = {{"type", "plugin"}, {"slot", slotId}, {"parameter", 100}};
	app.call("parameter.set", {{"channel", track.channel}, {"target", typeTarget}, {"value", 6.0}});
	const auto typeRowsShown = [&](const char* type)
	{
		const Json rows = elements(app, window, first + R"( .effect-module[module="0"] [module-type=")" + type + "\"]");
		return !rows.empty() &&
			std::all_of(rows.begin(), rows.end(),
				[](const Json& row)
				{
					const Json classes = row.value("classes", Json::array());
					return std::find(classes.begin(), classes.end(), "effect-hidden") == classes.end();
				});
	};
	REQUIRE(app.waitUntil([&] { return typeRowsShown("6"); }));
	CHECK(!typeRowsShown("3"));
	const std::string fader = first + " fader[control=inserts-0-parameter-105]";
	REQUIRE(elements(app, window, fader).size() == 1);
	app.call("parameter.set",
		{{"channel", track.channel}, {"target", {{"type", "plugin"}, {"slot", slotId}, {"parameter", 105}}},
			{"value", 25.0}});
	REQUIRE(app.waitUntil([&] { return element(app, window, fader).at("attributes").at("value") == "25"; }));
}

TEST_CASE("every new filter and modulation effect's control panel shows each of its parameters", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const std::vector<std::string> ids = {"autoFilter", "dualFilter", "morphFilter", "stepFilter", "steepLowPass",
		"wah", "chorus", "twoStageChorus", "flanger", "phaser", "tremolo", "chopper", "vibrato", "autoPan",
		"rotarySpeaker", "ringModulator", "detunedVoices", "frequencyShifter", "metallicComb", "multiEffect"};
	const Json processors = app.call("processor.list").at("processors");
	const auto parameterCount = [&processors](const std::string& id) -> size_t
	{
		for (const Json& processor : processors)
			if (processor.at("id") == id)
				return processor.at("parameters").size();
		return 0;
	};
	std::vector<Added> tracks;
	tracks.reserve(2);
	for (size_t i = 0; i < 2; ++i)
		tracks.push_back(addTrack(app, "audio", "FX " + std::to_string(i + 1)));
	std::vector<std::pair<Added, std::string>> placed;
	for (size_t i = 0; i < ids.size(); ++i)
	{
		const Added track = tracks[i % tracks.size()];
		app.call("plugin.insert", {{"channel", track.channel}, {"plugin", "builtin:" + ids[i]}});
		placed.emplace_back(track, ids[i]);
	}
	for (size_t t = 0; t < tracks.size(); ++t)
	{
		const Added track = tracks[t];
		REQUIRE(app.appUi().openChannelSettings(track.track) != nullptr);
		const Window window = app.appUi().channelSettingsWindow();
		const std::string rack = strip(track.channel) + " [section=inserts]";
		REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));
		int slot = 0;
		for (size_t i = t; i < placed.size(); i += tracks.size(), ++slot)
		{
			const std::string id = placed[i].second;
			INFO(id);
			const std::string row = rack + " .insert[slot=" + std::to_string(slot) + "]";
			REQUIRE(app.waitUntil([&] { return !has(element(app, window, row), "empty"); }));
			click(app, window, row + " .insert-name");
			const std::string panel = row + " .insert-panel";
			const size_t expected = parameterCount(id);
			REQUIRE(expected > 0);
			const auto shownControls = [&]
			{
				size_t count = 0;
				for (const char* tag : {"valuefield", "select", "fader", "slider", "knob"})
					count += elements(app, window, panel + " " + tag + "[control]").size();
				return count;
			};
			REQUIRE(app.waitUntil([&] { return shownControls() == expected; }, std::chrono::seconds(10)));
		}
	}
}

TEST_CASE("the step filter and multi-effect panels have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const Added track = addTrack(app, "audio", "FX");
	for (const char* id : {"builtin:stepFilter", "builtin:multiEffect"})
	{
		app.call("plugin.insert", {{"channel", track.channel}, {"plugin", id}});
	}
	REQUIRE(app.appUi().openChannelSettings(track.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(track.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));
	for (const int slot : {0, 1})
	{
		const std::string row = rack + " .insert[slot=" + std::to_string(slot) + "]";
		REQUIRE(app.waitUntil([&] { return !has(element(app, window, row), "empty"); }));
		click(app, window, row + " .insert-name");
		REQUIRE(app.waitUntil([&] { return elements(app, window, row + " .insert-panel [control]").size() > 20; }));
		app.shell().step(std::chrono::milliseconds(0));
		const Json found = app.ui().dom(window, row + " .insert-panel", 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(slot << ": " << found.dump());
		CHECK(test::translatedTree(found[0]));
	}
}

TEST_CASE("the insert rack in the mixer and channel settings window has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string rack = strip(guitar.channel) + " [section=inserts]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack).size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));

	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(test::translatedTree(found[0]));
	};

	audit(rack);
	const std::string first = rack + " .insert[slot=0]";
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-effect-menu.open").size() == 1; }));
	audit("#mixer-effect-menu");
	click(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:gainPan\"]");
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, first + " valuefield[control=inserts-0-parameter-0]").size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	audit(rack);
	click(app, window, first + " valuefield[control=inserts-0-parameter-0]", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").size() == 1; }));
	audit("#mixer-insert-menu");
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").empty(); }));
	REQUIRE(elements(app, window, first + " .insert-panel .insert-presets").size() == 1);
	click(app, window, first + " .insert-panel .insert-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-preset-menu.open").size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	audit("#mixer-preset-menu");
	click(app, window, "#mixer-preset-menu .insert-preset-save");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#insert-preset-dialog").size() == 1; }));
	audit("#insert-preset-dialog");
	click(app, window, "#insert-preset-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#insert-preset-dialog").empty(); }));
	click(app, window, first + " .insert-preset-field");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#instrument-presets-dialog").size() == 1; }));
	audit("#instrument-presets-dialog");
}

namespace
{
	uint64_t insertEffect(test::UiApp& app, uint64_t channel, const char* plugin)
	{
		return app.call("plugin.insert", {{"channel", channel}, {"plugin", plugin}})
			.at("slot")
			.at("id")
			.get<uint64_t>();
	}

	std::vector<uint64_t> slotIds(test::UiApp& app, uint64_t channel)
	{
		std::vector<uint64_t> ids;
		for (const Json& slot : slotsOf(app, channel))
			ids.push_back(slot.at("id").get<uint64_t>());
		return ids;
	}

	// Opens the mixer with its Inserts sections shown.
	Window openMixer(test::UiApp& app)
	{
		app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
		const Window window = app.appUi().mixerWindow(1);
		REQUIRE(app.waitUntil([&] { return !elements(app, window, "[section=inserts]").empty(); }));
		click(app, window, "#mixer-layout");
		click(app, window, "#mixer-layout-pane [setup-section=inserts]");
		REQUIRE(app.waitUntil([&] { return elements(app, window, "[section=inserts].hidden").empty(); }));
		app.ui().key(window, "Escape");
		return window;
	}

	int64_t historyPosition(test::UiApp& app)
	{
		return app.call("history.get").at("position").get<int64_t>();
	}
}

TEST_CASE("an output bus's mixer strip has the insert rack for master effects", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	addTrack(app, "audio", "Vox");
	const uint64_t main = busId(app, "output");
	const uint64_t child = app.call("bus.add", {{"parent", main}, {"format", "mono"}, {"parentChannels", {0}}})
							   .at("bus")
							   .at("id")
							   .get<uint64_t>();
	const Window window = openMixer(app);
	const std::string rack = strip(main) + " [section=inserts]";
	CHECK(elements(app, window, rack + " .insert").size() == 16);
	CHECK(elements(app, window, strip(busId(app, "input")) + " .insert").size() == 16);
	CHECK(elements(app, window, strip(child) + " .insert").empty());

	// The empty first row selects an effect, whose control panel opens and changes its parameter.
	const std::string first = rack + " .insert[slot=0]";
	click(app, window, first + " .insert-name");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-effect-menu.open").size() == 1; }));
	click(app, window, "#mixer-effect-menu menuitem[effect=\"builtin:gainPan\"]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, main).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "open"); }));
	CHECK(element(app, window, first + " .insert-name").at("text") == "Gain and pan");
	const std::string gain = first + " valuefield[control=inserts-0-parameter-0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, gain).size() == 1; }));
	const uint64_t slot = slotIds(app, main).front();
	const auto value = [&]
	{
		return app
			.call("parameter.get",
				{{"channel", main}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	type(app, window, gain, "-6");
	REQUIRE(app.waitUntil([&] { return value() == -6.0; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return std::abs(test::controlValue(app, window, gain)) < 1e-3; }));
	app.call("history.redo");

	// A bus's slot has no split output, and its parameters are no quick controls: a bus has no track.
	CHECK(has(element(app, window, first + " .insert-split"), "unavailable"));

	click(app, window, first + " button[control=inserts-0-bypass]");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, main)[0].at("bypass") == true; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "bypassed"); }));
	click(app, window, first + " button[control=inserts-0-active]");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "inactive"); }));

	// The pre-/post-fader divider, from the slot's menu, and Remove.
	click(app, window, first + " .insert-name", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").size() == 1; }));
	click(app, window, "#mixer-insert-menu .insert-menu-last-pre");
	REQUIRE(app.waitUntil([&] { return elements(app, window, rack + " .insert-divider[gap=\"1\"].at").size() == 1; }));
	click(app, window, first + " .insert-name", ui::MouseButton::Right);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-insert-menu.open").size() == 1; }));
	click(app, window, "#mixer-insert-menu .insert-menu-remove");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, main).empty(); }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, first), "empty"); }));

	// It follows undo and other clients.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, first), "empty"); }));
	insertEffect(app, main, "builtin:eq");
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, rack + " .insert[slot=1] .insert-name").at("text") == "Parametric EQ"; }));
}

TEST_CASE("dragging an insert in the mixer moves it, and with Alt copies it", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const uint64_t vox = addTrack(app, "audio", "Vox").channel;
	const uint64_t drums = addTrack(app, "group", "Drums").channel;
	const uint64_t full = addTrack(app, "group", "Full").channel;
	const uint64_t midi = addTrack(app, "midi", "Keys").channel;
	const uint64_t gain = insertEffect(app, vox, "builtin:gainPan");
	const uint64_t eq = insertEffect(app, vox, "builtin:eq");
	const uint64_t limiter = insertEffect(app, vox, "builtin:limiter");
	const uint64_t delay = insertEffect(app, drums, "builtin:eq");
	for (int i = 0; i < 16; ++i)
		insertEffect(app, full, "builtin:eq");
	app.call("parameter.set",
		{{"channel", vox}, {"target", {{"type", "plugin"}, {"slot", gain}, {"parameter", 0}}}, {"value", -3.0}});
	const Window window = openMixer(app);
	const auto name = [](uint64_t channel, int slot)
	{
		return ui::Target{strip(channel) + " .insert[slot=" + std::to_string(slot) + "] .insert-name", 0, std::nullopt};
	};
	const auto drag = [&](const ui::Target& from, const ui::Target& to, const std::vector<std::string>& modifiers = {})
	{
		app.ui().drag(window, from, to, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};
	using Ids = std::vector<uint64_t>;
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox, 2).selector).at("text") == "Limiter"; }));

	// While dragging, a line shows where the insert will land: below the row it goes down to.
	const std::string line = ".insert-divider.drop";
	app.ui().press(window, name(vox, 0), ui::MouseButton::Left);
	app.ui().move(window, name(vox, 2));
	REQUIRE(elements(app, window, line).size() == 1);
	CHECK(elements(app, window, strip(vox) + " .insert-divider[gap=\"3\"].drop").size() == 1);
	app.ui().move(window, name(drums, 0));
	CHECK(elements(app, window, strip(drums) + " .insert-divider[gap=\"0\"].drop").size() == 1);
	CHECK(elements(app, window, line).size() == 1);
	app.ui().move(window, name(full, 0));
	CHECK(elements(app, window, line).empty());
	app.ui().move(window, name(vox, 2));
	const int64_t position = historyPosition(app);
	app.ui().release(window, name(vox, 2), ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return slotIds(app, vox) == Ids{eq, limiter, gain}; }));
	CHECK(elements(app, window, line).empty());
	CHECK(historyPosition(app) == position + 1);
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox, 2).selector).at("text") == "Gain and pan"; }));
	drag(name(vox, 2), name(vox, 0));
	REQUIRE(app.waitUntil([&] { return slotIds(app, vox) == Ids{gain, eq, limiter}; }));

	// Onto another channel's slot, whose effect moves down; below the last one it takes the next free slot.
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox, 0).selector).at("text") == "Gain and pan"; }));
	drag(name(vox, 0), name(drums, 0));
	REQUIRE(app.waitUntil([&] { return slotIds(app, drums) == Ids{gain, delay}; }));
	CHECK(slotIds(app, vox) == Ids{eq, limiter});
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return slotIds(app, vox) == Ids{gain, eq, limiter}; }));
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox, 0).selector).at("text") == "Gain and pan"; }));
	drag(name(vox, 0), name(drums, 4));
	REQUIRE(app.waitUntil([&] { return slotIds(app, drums) == Ids{delay, gain}; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return element(app, window, name(vox, 0).selector).at("text") == "Gain and pan"; }));

	// With Alt a copy, with the settings, in one undo step.
	const int64_t before = historyPosition(app);
	drag(name(vox, 0), name(drums, 1), {"Alt"});
	REQUIRE(app.waitUntil([&] { return slotIds(app, drums).size() == 2; }));
	CHECK(slotIds(app, vox) == Ids{gain, eq, limiter});
	const Json copied = slotsOf(app, drums).at(1);
	CHECK(copied.at("plugin") == "builtin:gainPan");
	CHECK(copied.at("parameters") == Json::array({{{"parameter", 0}, {"value", -3.0}}}));
	CHECK(historyPosition(app) == before + 1);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return slotIds(app, drums) == Ids{delay}; }));

	// Refused, without a change: a full rack, a MIDI channel, and a drop on the slot it came from, which is no click.
	const int64_t refused = historyPosition(app);
	drag(name(vox, 0), name(full, 0));
	drag(name(vox, 0), name(full, 0), {"Alt"});
	drag(name(vox, 0), {strip(midi) + " .mixer-channel-name", 0, std::nullopt});
	app.ui().press(window, name(vox, 0), ui::MouseButton::Left);
	app.ui().move(window, name(vox, 1));
	app.ui().move(window, name(vox, 0));
	app.ui().release(window, name(vox, 0), ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	app.call("project.get"); // after what the drags sent
	CHECK(historyPosition(app) == refused);
	CHECK(slotIds(app, vox) == Ids{gain, eq, limiter});
	CHECK(slotIds(app, full).size() == 16);
	CHECK(!has(element(app, window, strip(vox) + " .insert[slot=0]"), "open"));
	CHECK(elements(app, window, line).empty());
	// And a click still opens the control panel.
	click(app, window, name(vox, 0).selector);
	CHECK(app.waitUntil([&] { return has(element(app, window, strip(vox) + " .insert[slot=0]"), "open"); }));

	// Onto an output bus too.
	drag(name(vox, 1), name(busId(app, "output"), 0));
	REQUIRE(app.waitUntil([&] { return slotIds(app, busId(app, "output")) == Ids{eq}; }));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("the effect control panel and Side-Chain Routing panel set an effect's side-chain", "[ui]")
{
	// Reference manual pp. 559-561: the effect control panel's side-chain switch and routing panel, with every route
	// into the selected input listed, sources editable and routes read-only.
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "sidechain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForTestPlugin(app, "test:sidechain");
	app.appUi().showProject();
	const Added kick = addTrack(app, "audio", "Kick");
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const uint64_t slot = app.call("plugin.insert", {{"channel", bass.channel}, {"plugin", "test:sidechain"}})
							  .at("slot")
							  .at("id")
							  .get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return app.call("plugin.get", {{"slot", slot}}).at("slot").at("status") == "active"; },
		std::chrono::seconds(30)));
	app.call("audio.updatePlugins");

	const auto slotJson = [&] { return app.call("plugin.get", {{"slot", slot}}).at("slot"); };
	const auto routing = [&] { return app.call("plugin.sideChainRouting", {{"slot", slot}}); };
	REQUIRE(app.waitUntil([&] { return routing().at("inputs").size() == 1; }, std::chrono::seconds(30)));

	REQUIRE(app.appUi().openChannelSettings(bass.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(bass.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-name").size() == 1; }));
	openGenericEditor(app, window, first);
	const std::string controls = first + " .insert-sidechain";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, controls);
			return found.size() == 1 && !has(found[0], "hidden");
		},
		std::chrono::seconds(30)));
	const std::string toggle = controls + " .insert-sidechain-enabled";
	CHECK(!element(app, window, toggle).at("attributes").contains("checked"));
	CHECK(routing().at("enabled") == false);

	// The control panel's switch turns side-chaining on and off, keeping the slot's routes.
	click(app, window, toggle);
	REQUIRE(app.waitUntil([&] { return slotJson().at("sideChainEnabled") == true; }));
	REQUIRE(app.waitUntil([&] { return element(app, window, toggle).at("attributes").contains("checked"); }));
	click(app, window, toggle);
	REQUIRE(app.waitUntil([&] { return slotJson().at("sideChainEnabled") == false; }));
	REQUIRE(app.waitUntil([&] { return !element(app, window, toggle).at("attributes").contains("checked"); }));

	// The Side-Chain Routing panel lists the plugin's side-chain input.
	click(app, window, controls + " .insert-sidechain-routing");
	const std::string dialog = "#sidechain-routing-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	const std::string input = dialog + " #sidechain-input";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json options = test::selectOptions(app, input, window);
			return options.size() == 1 && options[0].at("text") == "Side-chain In";
		}));
	CHECK(element(app, window, input).at("attributes").contains("disabled"));

	// Add Kick as a side-chain source, with a level, pre-fader and disabled.
	const std::string add = dialog + " #sidechain-add";
	const std::string sourceRow = dialog + " .sidechain-row[type=source]";
	choose(app, window, add, std::to_string(kick.channel));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json sources = slotJson().value("sideChain", Json::array());
			return sources.size() == 1 && sources.at(0).at("channel") == kick.channel;
		}));
	REQUIRE(app.waitUntil([&] { return elements(app, window, sourceRow).size() == 1; }));
	CHECK(element(app, window, sourceRow + " .sidechain-row-name").at("text") == "Kick");
	CHECK(element(app, window, sourceRow + " .sidechain-row-type").at("text") == "Side-Chain Source");
	CHECK(element(app, window, sourceRow + " .sidechain-row-enabled").at("attributes").contains("checked"));
	CHECK(element(app, window, sourceRow + " .sidechain-row-pre").at("text") == "Post");
	const auto offers = [&](uint64_t channel)
	{
		const Json options = test::selectOptions(app, add, window);
		return std::any_of(options.begin(), options.end(),
			[&](const Json& option) { return option.at("value") == std::to_string(channel); });
	};
	REQUIRE(app.waitUntil([&] { return !offers(kick.channel); }));
	CHECK(offers(guitar.channel));
	type(app, window, sourceRow + " .sidechain-row-level", "-6");
	REQUIRE(app.waitUntil([&] { return slotJson().at("sideChain").at(0).at("level") == -6.0; }));

	// Dragging the level keeps the row, so the drag goes on, and the whole gesture is one undo step.
	const int64_t position = app.call("history.get").at("position").get<int64_t>();
	test::LateDrag drag(app, window, sourceRow + " .sidechain-row-level");
	const double dragged = drag.move(5, 1);
	CHECK(dragged < -6.0);
	drag.release();
	REQUIRE(app.waitUntil(
		[&] { return slotJson().at("sideChain").at(0).at("level") == Catch::Approx(dragged).margin(0.001); }));
	CHECK(app.call("history.get").at("position").get<int64_t>() == position + 1);
	REQUIRE(app.waitUntil(
		[&]
		{
			return test::controlValue(app, window, sourceRow + " .sidechain-row-level") ==
				Catch::Approx(dragged).margin(0.001);
		}));
	// Two presses of an arrow key: the field keeps the focus, and each press is a step of its own.
	const Json firstKey = app.ui().key(window, "Down");
	REQUIRE(
		app.waitUntil([&] { return test::controlValue(app, window, sourceRow + " .sidechain-row-level") < dragged; }));
	CHECK(has(firstKey.at("focus"), "valuefield-text"));
	const double stepped = test::controlValue(app, window, sourceRow + " .sidechain-row-level");
	const Json secondKey = app.ui().key(window, "Down");
	REQUIRE(
		app.waitUntil([&] { return test::controlValue(app, window, sourceRow + " .sidechain-row-level") < stepped; }));
	CHECK(has(secondKey.at("focus"), "valuefield-text"));
	CHECK(app.call("history.get").at("position").get<int64_t>() == position + 3);
	REQUIRE(app.waitUntil([&] { return slotJson().at("sideChain").at(0).at("level") < stepped; }));
	click(app, window, sourceRow + " .sidechain-row-pre");
	REQUIRE(app.waitUntil([&] { return slotJson().at("sideChain").at(0).at("preFader") == true; }));
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, sourceRow + " .sidechain-row-pre").at("attributes").contains("checked"); }));
	click(app, window, sourceRow + " .sidechain-row-enabled");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json sources = slotJson().at("sideChain");
			return sources.size() == 1 && sources.at(0).at("enabled") == false;
		}));
	REQUIRE(app.waitUntil([&]
		{ return !element(app, window, sourceRow + " .sidechain-row-enabled").at("attributes").contains("checked"); }));

	// The panel's switch activates side-chaining, then silences it and keeps the source.
	click(app, window, dialog + " #sidechain-enabled");
	REQUIRE(app.waitUntil([&] { return slotJson().at("sideChainEnabled") == true; }));
	REQUIRE(app.waitUntil([&] { return routing().at("enabled") == true; }));
	click(app, window, dialog + " #sidechain-enabled");
	REQUIRE(app.waitUntil([&] { return slotJson().at("sideChainEnabled") == false; }));
	REQUIRE(app.waitUntil([&] { return routing().at("enabled") == false; }));
	CHECK(slotJson().at("sideChain").size() == 1);
	click(app, window, dialog + " #sidechain-enabled");
	REQUIRE(app.waitUntil([&] { return slotJson().at("sideChainEnabled") == true; }));
	REQUIRE(app.waitUntil([&] { return routing().at("enabled") == true; }));

	// A fader on another channel refreshes the routing rows without reading the whole project.
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
	app.shell().step(std::chrono::milliseconds(0));
	size_t projectReads = 0;
	app.engine().setCommandRanHook(
		[&](const std::string& command)
		{
			if (command == "project.get")
				++projectReads;
		});
	for (const double level : {-6.0, -12.0})
	{
		app.call("channel.set", {{"channel", guitar.channel}, {"volume", level}});
		app.shell().step(std::chrono::milliseconds(0));
	}
	app.shell().step(std::chrono::milliseconds(0));
	app.engine().setCommandRanHook({});
	CHECK(projectReads == 0);

	// Kick's output route into the same input is a second, read-only row with Edit Channel Settings.
	app.call("channel.set", {{"channel", kick.channel}, {"output", slot}});
	const std::string kickRows = dialog + " .sidechain-row[channel=" + std::to_string(kick.channel) + "]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, kickRows).size() == 2; }));
	const std::string outputRow = dialog + " .sidechain-row[type=output]";
	REQUIRE(elements(app, window, outputRow).size() == 1);
	CHECK(element(app, window, outputRow + " .sidechain-row-name").at("text") == "Kick");
	CHECK(element(app, window, outputRow + " .sidechain-row-type").at("text") == "Output");
	CHECK(element(app, window, outputRow + " .sidechain-row-enabled").at("attributes").contains("disabled"));
	CHECK(elements(app, window, outputRow + " .sidechain-row-remove").size() == 1);
	CHECK(elements(app, window, outputRow + " valuefield").empty());
	click(app, window, outputRow + " .sidechain-row-edit");
	REQUIRE(app.waitUntil(
		[&]
		{
			const ui::Mixer* settings = app.appUi().channelSettings();
			return settings != nullptr && settings->track() == kick.track;
		}));

	// Remove the source in the panel; the output route stays.
	click(app, window, sourceRow + " .sidechain-row-remove");
	REQUIRE(app.waitUntil([&] { return !slotJson().contains("sideChain"); }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog + " .sidechain-row[type=output]").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, sourceRow).empty(); }));
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
}
TEST_CASE("the Side-Chain Routing panel opens when a track has only its second quick control assigned", "[ui]")
{
	// project.get writes each track's eight quick controls with nulls for the empty slots; the panel's Lua must
	// not receive them, or a gap closes the panel at once.
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "sidechain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForTestPlugin(app, "test:sidechain");
	app.appUi().showProject();
	const Added kick = addTrack(app, "audio", "Kick");
	const Added bass = addTrack(app, "audio", "Bass");
	const uint64_t slot = app.call("plugin.insert", {{"channel", bass.channel}, {"plugin", "test:sidechain"}})
							  .at("slot")
							  .at("id")
							  .get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return app.call("plugin.get", {{"slot", slot}}).at("slot").at("status") == "active"; },
		std::chrono::seconds(30)));
	app.call("audio.updatePlugins");
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.sideChainRouting", {{"slot", slot}}).at("inputs").size() == 1; },
			std::chrono::seconds(30)));
	// Only the second quick control, so project.get's quickControls list has a null in its first slot.
	app.call("quickControl.assign", {{"track", kick.track}, {"slot", 1}, {"target", {{"type", "volume"}}}});
	REQUIRE(app.appUi().openChannelSettings(bass.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(bass.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-name").size() == 1; }));
	openGenericEditor(app, window, first);
	const std::string controls = first + " .insert-sidechain";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, controls);
			return found.size() == 1 && !has(found[0], "hidden");
		},
		std::chrono::seconds(30)));
	click(app, window, controls + " .insert-sidechain-routing");
	const std::string dialog = "#sidechain-routing-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json options = test::selectOptions(app, dialog + " #sidechain-add", window);
			return std::any_of(options.begin(), options.end(),
				[&](const Json& option) { return option.at("value") == std::to_string(kick.channel); });
		}));
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
}
TEST_CASE("the effect's side-chain controls and routing panel are translated in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "sidechain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForTestPlugin(app, "test:sidechain");
	app.appUi().showProject();
	const Added kick = addTrack(app, "audio", "Kick");
	const Added bass = addTrack(app, "audio", "Bass");
	const uint64_t slot = app.call("plugin.insert", {{"channel", bass.channel}, {"plugin", "test:sidechain"}})
							  .at("slot")
							  .at("id")
							  .get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.sideChainRouting", {{"slot", slot}}).at("inputs").size() == 1; },
			std::chrono::seconds(30)));
	REQUIRE(app.appUi().openChannelSettings(bass.track) != nullptr);
	const Window window = app.appUi().channelSettingsWindow();
	const std::string first = strip(bass.channel) + " [section=inserts] .insert[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, first + " .insert-name").size() == 1; }));
	openGenericEditor(app, window, first);
	const std::string controls = first + " .insert-sidechain";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, controls);
			return found.size() == 1 && !has(found[0], "hidden");
		},
		std::chrono::seconds(30)));
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(test::translatedTree(found[0]));
	};
	audit(controls);
	click(app, window, controls + " .insert-sidechain-routing");
	const std::string dialog = "#sidechain-routing-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, dialog + " #sidechain-add", window).size() >= 2; }));
	audit(dialog);
	choose(app, window, dialog + " #sidechain-add", std::to_string(kick.channel));
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog + " .sidechain-row[type=source]").size() == 1; }));
	audit(dialog);
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
}
#endif

// The plugin editor's header (#69), above the editor's frame on Windows, macOS and X11.
#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	Json waitEditorOpen(test::UiApp& app, uint64_t slotId)
	{
		const Json opened = app.call("plugin.openEditor", {{"slot", slotId}});
		const uint64_t job = opened.at("job").at("id").get<uint64_t>();
		Json editor;
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json status = app.call("job.get", {{"job", job}}).at("job");
				if (status.at("state") == "running")
					return false;
				REQUIRE(status.at("state") == "done");
				editor = status.at("result");
				return true;
			},
			std::chrono::seconds(30)));
		return editor;
	}

	void auditHeaderWindow(test::UiApp& app, const Window window, const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(test::translatedTree(found[0]));
	}
}

TEST_CASE("the plugin editor's header follows its editor and offers its controls", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1024, 700}); // as small as on CI's monitors, where the transport bar's end is cut off
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return !app.call("plugin.presets", {{"slot", slotId}}).at("pending").get<bool>(); },
		std::chrono::seconds(30)));

	// The header opens in a slim window above the editor's frame, as wide as it, once the editor is open.
	const Json editor = waitEditorOpen(app, slotId);
	REQUIRE(editor.contains("frame"));
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	const ui::Rect bounds = app.shell().bounds(header);
	const Json& frame = editor.at("frame");
	CHECK(bounds.x == frame.at("x").get<int>());
	CHECK(bounds.y + bounds.height == frame.at("y").get<int>());
	CHECK(bounds.width == frame.at("width").get<int>());
	CHECK(bounds.height == 32);
	// A new size of the editor is its frame's and the header's too.
	app.call("plugin.resizeEditor", {{"slot", slotId}, {"width", 720}, {"height", 480}});
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header).width == bounds.width + 80; }));
	CHECK(app.shell().bounds(header).x == bounds.x);
	// A move of the editor's frame moves the header with it.
	if (desktop.move(hostProcess(app), frame.at("x").get<int>() + 50, frame.at("y").get<int>() + 40))
		REQUIRE(app.waitUntil(
			[&]
			{
				const ui::Rect moved = app.shell().bounds(header);
				return moved.x == frame.at("x").get<int>() + 50 &&
					moved.y + moved.height == frame.at("y").get<int>() + 40;
			}));

	// It stays with its frame, in the layer the plugin hosts keep their windows in (#69): topmost while GNUbase is the
	// active application, so that the project window doesn't come in front of it, and put away while GNUbase is
	// minimized, as the host puts its frames away.
#ifdef _WIN32
	const HWND headerWindow = hwndOf(header);
	const HWND projectWindow = hwndOf(app.main().id());
	REQUIRE(headerWindow != nullptr);
	REQUIRE(projectWindow != nullptr);
	// Every process hears such a notice, and the last one counts: another application's, or that of a test that runs
	// at the same time, can come right after this one. So it is repeated until the header has followed it.
	REQUIRE(app.waitUntil(
		[&]
		{
			if (app.shell().windowSystem().frameLayer(header).topmost)
				return true;
			notifyForeground(projectWindow);
			return false;
		}));
	CHECK(topmostWindow(headerWindow));
	CHECK(inFrontOf(headerWindow, projectWindow));
	REQUIRE(app.waitUntil(
		[&]
		{
			if (app.shell().windowSystem().frameLayer(header).putAway)
				return true;
			notifyMinimize(projectWindow, true);
			return false;
		}));
	notifyMinimize(projectWindow, false);
	REQUIRE(app.waitUntil([&] { return !app.shell().windowSystem().frameLayer(header).putAway; }));
#endif
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-active").size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));

	// Activate, bypass and automation, as the slot has them.
	CHECK(element(app, header, "#plugin-header-active").at("attributes").contains("checked"));
	CHECK(!element(app, header, "#plugin-header-bypass").at("attributes").contains("checked"));
	CHECK(has(element(app, header, "#plugin-header-sidechain"), "hidden"));
	CHECK(element(app, header, "#plugin-header-write").at("attributes").contains("disabled"));
	click(app, header, "#plugin-header-bypass");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel)[0].at("bypass") == true; }));
	REQUIRE(app.waitUntil(
		[&] { return element(app, header, "#plugin-header-bypass").at("attributes").contains("checked"); }));
	click(app, header, "#plugin-header-bypass");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel)[0].at("bypass") == false; }));
	click(app, header, "#plugin-header-active");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel)[0].at("active") == false; }));
	REQUIRE(app.waitUntil(
		[&] { return !element(app, header, "#plugin-header-active").at("attributes").contains("checked"); }));
	click(app, header, "#plugin-header-active");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel)[0].at("active") == true; }));

	// A/B settings switch and show which bank is active, and so does the apply button: it copies the active bank into
	// the other one, B into A while B is active and A into B otherwise.
	click(app, header, "#plugin-header-ab");
	REQUIRE(app.waitUntil(
		[&] { return slotsOf(app, guitar.channel)[0].at("settingsB") == true; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return headerText(app, header, "#plugin-header-ab") == "B"; }));
	REQUIRE(app.waitUntil([&] { return headerText(app, header, "#plugin-header-ab-apply") == "B\u2192A"; }));
	click(app, header, "#plugin-header-ab");
	REQUIRE(app.waitUntil(
		[&] { return slotsOf(app, guitar.channel)[0].value("settingsB", false) == false; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return headerText(app, header, "#plugin-header-ab") == "A"; }));
	REQUIRE(app.waitUntil([&] { return headerText(app, header, "#plugin-header-ab-apply") == "A\u2192B"; }));

	// Previous and next program load the factory presets, and the field names the current one.
	click(app, header, "#plugin-header-step-next");
	REQUIRE(app.waitUntil(
		[&] { return headerText(app, header, "#plugin-header-preset") == "Unity"; }, std::chrono::seconds(30)));
	click(app, header, "#plugin-header-step-next");
	REQUIRE(app.waitUntil(
		[&] { return headerText(app, header, "#plugin-header-preset") == "Loud"; }, std::chrono::seconds(30)));

	// The Preset Management menu lists the presets, loads one and saves and removes user presets.
	const std::string presetMenu = "#plugin-header-preset-menu";
	click(app, header, "#plugin-header-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, header, presetMenu + ".open").size() == 1; }));
	REQUIRE(app.waitUntil(
		[&] { return elements(app, header, presetMenu + " menuitem.plugin-header-preset-item").size() == 3; }));
	click(app, header,
		presetMenu + R"( menuitem.plugin-header-preset-item[preset-source="plugin"][preset-name="Unity"])");
	REQUIRE(app.waitUntil(
		[&] { return headerText(app, header, "#plugin-header-preset") == "Unity"; }, std::chrono::seconds(30)));
	click(app, header, "#plugin-header-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, header, presetMenu + ".open").size() == 1; }));
	click(app, header, presetMenu + " .plugin-header-preset-save");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#plugin-preset-save-dialog").size() == 1; }));
	CHECK(element(app, std::nullopt, "#plugin-preset-save-ok").at("attributes").contains("disabled"));
	click(app, std::nullopt, "#plugin-preset-save-name");
	app.ui().text(std::nullopt, "Stage");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json ok = elements(app, std::nullopt, "#plugin-preset-save-ok");
			return ok.size() == 1 && !ok[0].at("attributes").contains("disabled");
		}));
	click(app, std::nullopt, "#plugin-preset-save-ok");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json list = app.call("plugin.presets", {{"slot", slotId}}).at("presets");
			return std::any_of(list.begin(), list.end(),
				[](const Json& preset) { return preset.at("source") == "user" && preset.at("name") == "Stage"; });
		},
		std::chrono::seconds(30)));
	click(app, header, "#plugin-header-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, header, presetMenu + ".open").size() == 1; }));
	const std::string removeStage = presetMenu + R"( menuitem.plugin-header-preset-remove[preset-name="Stage"])";
	REQUIRE(app.waitUntil([&] { return elements(app, header, removeStage).size() == 1; }));
	app.ui().move(header, {presetMenu + " .plugin-header-preset-delete", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return element(app, header, removeStage).at("visible").get<bool>(); }));
	click(app, header, removeStage);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json list = app.call("plugin.presets", {{"slot", slotId}}).at("presets");
			return std::none_of(list.begin(), list.end(),
				[](const Json& preset) { return preset.at("source") == "user" && preset.at("name") == "Stage"; });
		}));

	// The Functions menu's Allow Window to be Resized keeps the setting per plugin and shows it checked.
	const ui::Rect still = app.shell().bounds(header); // where the header is now, above the frame it followed
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").size() == 1; }));
	const std::string allowItem = "#plugin-header-functions-menu #plugin-header-allow-resize";
	CHECK(!has(element(app, header, allowItem), "checked"));
	// A menu needs more room than the header's 32 dp: its window grows to the menu's height, so that every item
	// shows, and gets its bounds back once the menu closes (#69, as a floating strip's window does, #2443).
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header).height > 32; }));
	const ui::Rect grown = app.shell().bounds(header);
	CHECK(grown.y == still.y); // it grows down, over the editor
	CHECK(grown.x == still.x);
	CHECK(grown.width == still.width);
	for (const char* item : {".plugin-header-open-presets", ".plugin-header-copy-settings",
			 ".plugin-header-paste-settings", ".plugin-header-switch-settings", ".plugin-header-apply-settings",
			 "#plugin-header-scaling", "#plugin-header-allow-resize", "#plugin-header-generic-editor"})
	{
		INFO(item);
		const std::string found = std::string("#plugin-header-functions-menu ") + item;
		CHECK(element(app, header, found).at("visible").get<bool>());
	}
	// Nothing of the menu is out of the window, which would make it scroll.
	CHECK(!has(element(app, header, "#plugin-header-functions-menu"), "scrolls"));
	// User Interface Scaling keeps a factor per plugin too, whose item in the submenu is checked.
	const std::string scaleItem = "#plugin-header-scaling .plugin-header-scale";
	CHECK(has(element(app, header, scaleItem + "[scale=\"1\"]"), "checked"));
	app.ui().move(header, {"#plugin-header-scaling", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return element(app, header, scaleItem + "[scale=\"2\"]").at("visible").get<bool>(); }));
	click(app, header, scaleItem + "[scale=\"1.5\"]");
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("settings.get", {{"key", "plugins.editorScale"}}).at("value") == Json{{"test:gain", 1.5}};
		}));
	REQUIRE(app.waitUntil([&] { return has(element(app, header, scaleItem + "[scale=\"1.5\"]"), "checked"); }));
	CHECK(!has(element(app, header, scaleItem + "[scale=\"1\"]"), "checked"));
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").empty(); }));
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header) == still; }));
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").size() == 1; }));
	click(app, header, allowItem);
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("settings.get", {{"key", "plugins.allowWindowResize"}}).at("value") ==
				Json{{"test:gain", true}};
		}));
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, header, allowItem), "checked"); }));
	app.ui().key(header, "Escape");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").empty(); }));
	// No menu is open any more: the window has the header's 32 dp again.
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header) == still; }));

	// The header never has the keyboard focus, so a click into the editor or another window would leave its menu
	// open: it closes it, as a click outside the menu in it does (#69).
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").size() == 1; }));
	click(app, std::nullopt, "#track-list");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").empty(); }));
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header) == still; }));
	// Its window is no window of GNUbase's to activate, minimize or close: Window > Windows leaves it out.
	const Json listed = app.ui().windows().at("windows");
	CHECK(std::none_of(listed.begin(), listed.end(),
		[header](const Json& window) { return window.at("id").get<ui::WindowId>() == header; }));

	// Window > Hide Plug-in Windows hides the header with the editor and shows it again.
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !pluginEditorHeader(app).has_value(); }));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }));
	// Close All Plug-in Windows closes it with the editor.
	app.keys().run("window.closePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !pluginEditorHeader(app).has_value(); }));
}

TEST_CASE("the plugin editor's header switches side-chaining and opens its routing panel", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "sidechain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForTestPlugin(app, "test:sidechain");
	app.appUi().showProject();
	const Added bass = addTrack(app, "audio", "Bass");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", bass.channel}, {"plugin", "test:sidechain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.sideChainRouting", {{"slot", slotId}}).at("inputs").size() == 1; },
			std::chrono::seconds(30)));
	waitEditorOpen(app, slotId);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json button = elements(app, header, "#plugin-header-sidechain");
			return button.size() == 1 && !has(button[0], "hidden");
		},
		std::chrono::seconds(30)));
	click(app, header, "#plugin-header-sidechain");
	REQUIRE(app.waitUntil([&]
		{ return app.call("plugin.get", {{"slot", slotId}}).at("slot").value("sideChainEnabled", false) == true; }));
	click(app, header, "#plugin-header-sidechain-routing");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#sidechain-routing-dialog").size() == 1; }));
	click(app, std::nullopt, "#sidechain-routing-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#sidechain-routing-dialog").empty(); }));
}

TEST_CASE("the plugin editor's header is the instrument header for a hosted instrument's own editor", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "synth.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForTestPlugin(app, "test:synth");
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "instrument"}, {"name", "Lead"}, {"instrument", "test:synth"}});
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	engine::Client client(app.engine());
	app.call("audio.updatePlugins");
	test::waitForInstrument(client, channel);
	waitEditorOpen(app, channel);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-active").size() == 1; }));
	// An instrument has no bypass, and its active switch toggles the instrument's active state.
	CHECK(has(element(app, header, "#plugin-header-bypass"), "hidden"));
	CHECK(element(app, header, "#plugin-header-active").at("attributes").contains("checked"));
	click(app, header, "#plugin-header-active");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("channels"))
				if (each.at("id") == channel)
					return each.at("instrumentActive") == false;
			return false;
		}));
	click(app, header, "#plugin-header-active");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("channels"))
				if (each.at("id") == channel)
					return each.at("instrumentActive") == true;
			return false;
		}));
	app.call("plugin.closeEditor", {{"slot", channel}});
	REQUIRE(app.waitUntil([&] { return !pluginEditorHeader(app).has_value(); }));
}

TEST_CASE("the plugin editor's header has no panel to switch to for a bus without a track", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	addTrack(app, "audio", "Vox");
	const uint64_t main = busId(app, "output");
	const uint64_t slotId = insertEffect(app, main, "test:gain");
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return !app.call("plugin.presets", {{"slot", slotId}}).at("pending").get<bool>(); },
		std::chrono::seconds(30)));
	waitEditorOpen(app, slotId);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, header, "#plugin-header-functions").size() == 1; }, std::chrono::seconds(30)));
	// Switch to Generic Editor opens the rack's control panel on the slot's track, or the instrument panel: a bus
	// has no track, so there is no panel to open, and the item says so instead of doing nothing.
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").size() == 1; }));
	CHECK(element(app, header, "#plugin-header-generic-editor").at("attributes").contains("disabled"));
	app.call("plugin.closeEditor", {{"slot", slotId}});
	REQUIRE(app.waitUntil([&] { return !pluginEditorHeader(app).has_value(); }));
}

TEST_CASE("the plugin editor's header has no untranslated text in pseudo mode", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1280, 800}, true);
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return !app.call("plugin.presets", {{"slot", slotId}}).at("pending").get<bool>(); },
		std::chrono::seconds(30)));
	waitEditorOpen(app, slotId);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, header, "#plugin-header-preset").size() == 1; }, std::chrono::seconds(30)));
	app.shell().step(std::chrono::milliseconds(0));
	auditHeaderWindow(app, header, "#plugin-editor-header");
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-functions-menu.open").size() == 1; }));
	auditHeaderWindow(app, header, "#plugin-header-functions-menu");
	app.ui().key(header, "Escape");
	click(app, header, "#plugin-header-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-preset-menu.open").size() == 1; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, header, "#plugin-header-preset-menu menuitem.plugin-header-preset-item").size() == 3;
		}));
	auditHeaderWindow(app, header, "#plugin-header-preset-menu");
	click(app, header, "#plugin-header-preset-menu .plugin-header-preset-save");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#plugin-preset-save-dialog").size() == 1; }));
	auditHeaderWindow(app, std::nullopt, "#plugin-preset-save-dialog");
	click(app, std::nullopt, "#plugin-preset-save-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#plugin-preset-save-dialog").empty(); }));
}

TEST_CASE("the plugin editor's header closes a menu with a press outside it, not with a move", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1024, 700}); // as small as on CI's monitors, where the transport bar's end is cut off
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	waitEditorOpen(app, slotId);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	const std::string menu = "#plugin-header-functions-menu";
	REQUIRE(app.waitUntil(
		[&] { return elements(app, header, "#plugin-header-functions").size() == 1; }, std::chrono::seconds(30)));
	const ui::Rect normal = app.shell().bounds(header);
	const auto open = [&] { return elements(app, header, menu + ".open").size() == 1; };
	const auto grown = [&] { return app.shell().bounds(header).height > normal.height; };

	// A move over another window of GNUbase's leaves the menu open, as a move leaves a menu of the window's own
	// open.
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil(open));
	REQUIRE(app.waitUntil(grown));
	const ui::Rect tall = app.shell().bounds(header);
	app.ui().move(app.main().id(), {"#track-list", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(open());
	CHECK(app.shell().bounds(header) == tall);

	// A press there closes it, as one outside a menu does, and the window gets its bounds back.
	click(app, std::nullopt, "#track-list");
	REQUIRE(app.waitUntil([&] { return elements(app, header, menu + ".open").empty(); }));
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header) == normal; }));

	// A click into the editor belongs to its host process, which reports the press: the menu closes too, where the
	// grown window would stay over the editor otherwise (#69).
	// On macOS a test can press nothing in another process's window: tests/au_adapter_tests.mm has the frame's
	// part.
#ifndef __APPLE__
	// The mouse pointer only gets to what is on the screen.
	REQUIRE(desktop.move(hostProcess(app), 100, 200));
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header).y + app.shell().bounds(header).height == 200; }));
	const ui::Rect there = app.shell().bounds(header);
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil(open));
	REQUIRE(app.waitUntil(grown));
	REQUIRE(desktop.press(hostProcess(app)));
	REQUIRE(app.waitUntil([&] { return elements(app, header, menu + ".open").empty(); }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header) == there; }));
#endif
}

TEST_CASE("the plugin editor's header grows for a menu and gets its own bounds back", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return !app.call("plugin.presets", {{"slot", slotId}}).at("pending").get<bool>(); },
		std::chrono::seconds(30)));
	waitEditorOpen(app, slotId);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, header, "#plugin-header-functions").size() == 1; }, std::chrono::seconds(30)));
	const ui::Rect normal = app.shell().bounds(header);
	const auto open = [&](const std::string& menu) { return elements(app, header, menu + ".open").size() == 1; };

	// A second menu that opens before the step gave the window its bounds back keeps the header's own, so that
	// closing it leaves the header 32 dp high, not as tall as the menu before.
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil([&] { return open("#plugin-header-functions-menu"); }));
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header).height > normal.height; }));
	click(app, header, "#plugin-header-presets");
	REQUIRE(app.waitUntil([&] { return open("#plugin-header-preset-menu"); }));
	app.ui().key(header, "Escape");
	REQUIRE(app.waitUntil([&] { return !open("#plugin-header-preset-menu"); }));
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header) == normal; }));

	// Hide Plug-in Windows with a menu open closes the header's window, which forgets a menu's bounds: the next
	// header follows the frame where it is now, not where the closed one was.
	click(app, header, "#plugin-header-functions");
	REQUIRE(app.waitUntil([&] { return open("#plugin-header-functions-menu"); }));
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(header).height > normal.height; }));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !pluginEditorHeader(app).has_value(); }));
	const bool movable = desktop.move(hostProcess(app), normal.x + 60, normal.y + normal.height + 40);
	const int by = movable ? 1 : 0; // on macOS a test can't move another process's window
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId again = requirePluginEditorHeader(app);
	REQUIRE(app.waitUntil(
		[&]
		{
			const ui::Rect now = app.shell().bounds(again);
			return now.x == normal.x + (by * 60) && now.y + now.height == normal.y + normal.height + (by * 40);
		},
		std::chrono::seconds(30)));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.shell().bounds(again).height == normal.height);
}

TEST_CASE("the plugin editor's header shows the newer of two changes that arrive together", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	waitEditorOpen(app, slotId);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	REQUIRE(app.waitUntil([&] { return headerText(app, header, "#plugin-header-ab") == "A"; }));

	// The window takes no step between the two changes, as when a busy machine draws slowly: the switch to B is
	// there while the header still handles the change before it, whose slot has the A settings.
	engine::Client client(app.engine());
	app.call("plugin.set", {{"slot", slotId}, {"bypass", true}});
	const Json compare = app.call("plugin.compare", {{"slot", slotId}}).at("job");
	REQUIRE(test::waitForJob(client, compare.at("id").get<uint64_t>()).at("state") == "done");
	REQUIRE(app.call("plugin.get", {{"slot", slotId}}).at("slot").at("settingsB") == true);
	REQUIRE(app.waitUntil([&] { return headerText(app, header, "#plugin-header-ab") == "B"; }));
	REQUIRE(app.waitUntil([&] { return headerText(app, header, "#plugin-header-ab-apply") == "B\u2192A"; }));
	CHECK(element(app, header, "#plugin-header-bypass").at("attributes").contains("checked"));
}

TEST_CASE("the plugin editor's header is a window with a title bar where no window can be glued to another", "[ui]")
{
	test::UiApp app({1280, 800});
	app.appUi().windows().setWindowPositionsKnown(false); // as on native Wayland
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	waitEditorOpen(app, slotId);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	SDL_Window* const window = ui::SdlWindowSystem::sdlWindow(header);
	CHECK((SDL_GetWindowFlags(window) & SDL_WINDOW_BORDERLESS) == 0);
	CHECK(std::string(SDL_GetWindowTitle(window)).find("GNUbase Test Gain") != std::string::npos);
	REQUIRE(app.waitUntil([&] { return elements(app, header, "#plugin-header-bypass").size() == 1; }));
	click(app, header, "#plugin-header-bypass");
	REQUIRE(app.waitUntil([&] { return slotsOf(app, guitar.channel)[0].at("bypass") == true; }));
	// It doesn't follow a frame that it may know of.
	const ui::Rect bounds = app.shell().bounds(header);
	app.call("plugin.resizeEditor", {{"slot", slotId}, {"width", 800}, {"height", 480}});
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !pluginEditorHeader(app).has_value(); }));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }));
	CHECK(app.shell().bounds(requirePluginEditorHeader(app)).width == bounds.width);
	app.call("plugin.closeEditor", {{"slot", slotId}});
	REQUIRE(app.waitUntil([&] { return !pluginEditorHeader(app).has_value(); }));

	// A hosted instrument's is named after the plug-in, too.
	const std::filesystem::path synthFile = dir.path() / "synth.test";
	std::ofstream(synthFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({synthFile.u8string()})}, {"timeout", 30000}});
	waitForTestPlugin(app, "test:synth");
	const Json added = app.call("track.add", {{"type", "instrument"}, {"name", "Lead"}, {"instrument", "test:synth"}});
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	engine::Client client(app.engine());
	app.call("audio.updatePlugins");
	test::waitForInstrument(client, channel);
	CHECK(waitEditorOpen(app, channel).at("name") == "GNUbase Test Synth");
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	CHECK(std::string(SDL_GetWindowTitle(ui::SdlWindowSystem::sdlWindow(requirePluginEditorHeader(app))))
			  .find("GNUbase Test Synth") != std::string::npos);
}

TEST_CASE("the plugin editor's header names the preset another client loads", "[ui]")
{
	const test::FrameDesktop desktop;
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "gain.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	app.call("plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	waitForGainPlugin(app);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t slotId = app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<uint64_t>();
	REQUIRE(
		app.waitUntil([&] { return app.call("plugin.get", {{"slot", slotId}}).at("slot").at("status") == "active"; },
			std::chrono::seconds(30)));
	waitEditorOpen(app, slotId);
	REQUIRE(app.waitUntil([&] { return pluginEditorHeader(app).has_value(); }, std::chrono::seconds(30)));
	const ui::WindowId header = requirePluginEditorHeader(app);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, header, "#plugin-header-preset").size() == 1; }, std::chrono::seconds(30)));
	const auto named = [&](const std::string& preset)
	{ return headerText(app, header, "#plugin-header-preset") == preset; };
	REQUIRE(
		app.waitUntil([&] { return named(app.appUi().strings().text("inserts.noPreset")); }, std::chrono::seconds(30)));

	// A name alone picks a preset from the plugin's list, which is there once its host has read it.
	REQUIRE(app.waitUntil([&] { return !app.call("plugin.presets", {{"slot", slotId}}).at("pending").get<bool>(); },
		std::chrono::seconds(30)));

	// The header's own jobs refresh the field, and so does a load that another client starts, as the preset browser
	// that the field opens does: plugin.changed says that a preset loaded (#69).
	app.call("plugin.loadPreset", {{"slot", slotId}, {"source", "plugin"}, {"name", "Loud"}});
	REQUIRE(app.waitUntil([&] { return named("Loud"); }, std::chrono::seconds(30)));
	app.call("plugin.loadPreset", {{"slot", slotId}, {"source", "plugin"}, {"name", "Unity"}});
	REQUIRE(app.waitUntil([&] { return named("Unity"); }, std::chrono::seconds(30)));
}
#endif
