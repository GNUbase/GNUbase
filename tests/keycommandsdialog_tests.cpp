// SPDX-License-Identifier: GPL-3.0-or-later
// The key commands dialog and macros (#161, docs/features/key-commands.md): the user's key commands and macros in the
// user settings, which the key commands follow, their presets and files in the engine, and the dialog that edits them
// in the app's UI, driven with ui::Automation as MCP's UI tools drive it.
#include "uiapp.h"

#include "engine/engine.h"
#include "platform/files.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/enginebinding.h"
#include "ui/keycommands.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;
using ui::Platform;
using Strings = std::vector<std::string>;

namespace
{
	Json run(engine::Client& client, const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(engine::Client& client, const std::string& command, Json parameters)
	{
		const engine::Result result = client.call(command, std::move(parameters));
		REQUIRE(!result.ok());
		return result.error;
	}

	Json setting(engine::Client& client, const std::string& key)
	{
		return run(client, "settings.get", {{"key", key}}).at("value");
	}

	// The entry of commands() for the command with these parameters.
	Json entryOf(const Json& commands, const std::string& command, const Json& parameters = Json::object())
	{
		for (const Json& entry : commands)
			if (entry.at("command") == command && entry.at("parameters") == parameters)
				return entry;
		return nullptr;
	}

	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		INFO(selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	std::string text(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).value("text", std::string());
	}

	// The click scrolls the element into view first, as a user would: in a short window, as on CI's macOS runner (684
	// pixels tall), the dialog's body scrolls.
	void click(test::UiApp& app, const std::string& selector, const Strings& modifiers = {})
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// A double click, which RmlUi reports as a dblclick event (Automation::click holds its clock still for it).
	void doubleClick(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
		app.shell().step(std::chrono::milliseconds(0));
	}

	void press(test::UiApp& app, const std::string& keys)
	{
		app.ui().key(std::nullopt, keys);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Opens a drop-down list, moves the selection that many options down with the arrow keys, and closes it.
	void choose(test::UiApp& app, const std::string& select, int down)
	{
		click(app, select);
		for (int i = 0; i < std::abs(down); ++i)
			app.ui().key(std::nullopt, down > 0 ? "Down" : "Up");
		click(app, select);
	}

	bool open(test::UiApp& app)
	{
		return !elements(app, "#key-commands").empty();
	}

	void openDialog(test::UiApp& app)
	{
		app.keys().run("dialog.keyCommands", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return open(app); }));
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool closed(test::UiApp& app)
	{
		return app.waitUntil([&app] { return !open(app); });
	}

	// The command rows that the list shows, by their kc-command attribute.
	Strings shownCommands(test::UiApp& app)
	{
		Strings shown;
		for (const Json& row : elements(app, "#keycommands-list listitem.command"))
			if (row.at("visible") == true)
				shown.push_back(row.at("attributes").at("kc-command").get<std::string>());
		return shown;
	}

	// Searches for a command, or for search, and selects the first row of the command.
	void select(test::UiApp& app, const std::string& command, const std::string& search = {})
	{
		type(app, "#keycommands-search", search.empty() ? command : search);
		for (const Json& row : elements(app, "#keycommands-list listitem.command"))
			if (row.at("attributes").at("kc-command") == command && row.at("visible") == true)
			{
				click(app, "#" + row.at("id").get<std::string>());
				return;
			}
		FAIL("no row for " << command);
	}

	// The keys the dialog shows for the selected command.
	Strings shownKeys(test::UiApp& app)
	{
		Strings keys;
		for (const Json& row : elements(app, "#keycommands-keys listitem"))
			keys.push_back(row.value("text", std::string()));
		return keys;
	}

	// A key as this platform shows it: "Mod+Z" is Ctrl+Z on Windows and Linux and Cmd+Z on macOS, Alt is Opt there.
	std::string shown(const std::string& keys)
	{
		return ui::keyName(ui::parseKeys(keys));
	}

	void hover(test::UiApp& app, const std::string& selector)
	{
		app.ui().move(std::nullopt, {selector, 0, std::nullopt});
	}

	// Whether the document's tooltip shows the text.
	bool tooltipShows(test::UiApp& app, const std::string& text)
	{
		return app.waitUntil(
			[&app, &text]
			{
				const Json found = elements(app, "tooltip");
				return found.size() == 1 && found[0].value("visible", false) &&
					found[0].value("text", std::string()) == text;
			});
	}

	// Presses keys into the dialog's key field, which assigns them to the selected command.
	void assign(test::UiApp& app, const std::string& keys)
	{
		click(app, "#keycommands-assign");
		press(app, keys);
	}

	// Presses keys down one after the other, the key they modify, and them up again into the dialog's key field, as a
	// user does: Ctrl down, Shift down, F12, Shift up, Ctrl up.
	void assignHeld(test::UiApp& app, const Strings& down, const std::string& keys)
	{
		click(app, "#keycommands-assign");
		for (const std::string& each : down)
		{
			app.ui().key(std::nullopt, each, ui::KeyAction::Down);
			app.shell().step(std::chrono::milliseconds(0));
		}
		press(app, keys);
		for (auto each = down.rbegin(); each != down.rend(); ++each)
		{
			app.ui().key(std::nullopt, *each, ui::KeyAction::Up);
			app.shell().step(std::chrono::milliseconds(0));
		}
	}

	void ok(test::UiApp& app)
	{
		click(app, "#keycommands-ok");
		REQUIRE(closed(app));
	}

	// Clicks the confirmation dialog's OK button (confirm.rml), which Remove Key Command, Defaults and the tool
	// modifiers' Assign open before they change anything.
	void confirm(test::UiApp& app)
	{
		REQUIRE(app.waitUntil([&app] { return !elements(app, "#confirm-ok").empty(); }));
		click(app, "#confirm-ok");
	}

	// Clicks the confirmation dialog's Cancel, which leaves everything as it was.
	void cancelConfirm(test::UiApp& app)
	{
		REQUIRE(app.waitUntil([&app] { return !elements(app, "#confirm-cancel").empty(); }));
		click(app, "#confirm-cancel");
		REQUIRE(app.waitUntil([&app] { return elements(app, "#confirm-dialog").empty(); }));
	}
}

TEST_CASE("keys are written for the user settings the same way on every platform", "[unit]")
{
	CHECK(ui::keySetting(ui::parseKeys("Ctrl+Shift+K", Platform::Windows), Platform::Windows) == "Mod+Shift+K");
	CHECK(ui::keySetting(ui::parseKeys("Cmd+Shift+K", Platform::Mac), Platform::Mac) == "Mod+Shift+K");
	CHECK(ui::keySetting(ui::parseKeys("Ctrl+K", Platform::Mac), Platform::Mac) == "Ctrl+K");
	CHECK(ui::keySetting(ui::parseKeys("Shift+Alt+Meta+F5", Platform::Linux), Platform::Linux) == "Alt+Shift+Meta+F5");
	CHECK(ui::keySetting(ui::parseKeys("Alt", Platform::Windows), Platform::Windows) == "Alt");
	for (const Platform platform : {Platform::Windows, Platform::Mac, Platform::Linux})
		for (const char* keys : {"Space", "Mod+Num1", "Mod+Shift+Z", "Mod+Alt+Num6", "Shift+Num/"})
		{
			INFO(keys);
			CHECK(ui::keySetting(ui::parseKeys(keys, platform), platform) == keys);
		}
}

TEST_CASE("the user's key commands replace a command's default keys, and macros run as commands", "[unit]")
{
	engine::Engine engine;
	ui::EngineBinding binding(engine);
	ui::KeyCommands keys(engine, binding, Platform::Windows);
	keys.add({"test.first", "A command of the UI's own.", {}});
	keys.bind({"F7", "test.first", Json::object(), "project"});

	// All its keys, in the zone of its first default binding.
	keys.customize(Json::array({{{"command", "transport.toggle"}, {"keys", {"Mod+Shift+P", "F8"}}},
					   {{"command", "test.first"}, {"keys", {"F9"}}}}),
		Json::array());
	CHECK(keys.keysFor("transport.toggle") == Strings{"Ctrl+Shift+P", "F8"});
	CHECK(keys.keysFor("test.first") == Strings{"F9"});
	// Others keep theirs; a key taken from another command in the same zone is gone there.
	CHECK(keys.keysFor("transport.stop") == Strings{"Num0"});
	keys.customize(Json::array({{{"command", "history.redo"}, {"parameters", Json::object()}, {"keys", {"Mod+Z"}}}}),
		Json::array());
	CHECK(keys.keysFor("history.undo").empty());
	CHECK(keys.keysFor("history.redo") == Strings{"Ctrl+Z"});
	CHECK(keys.keysFor("transport.toggle") == Strings{"Space"}); // back to its defaults
	// Without keys a command has none; with parameters it is that binding only.
	keys.customize(
		Json::array({{{"command", "transport.toggle"}, {"parameters", {{"setting", "cycle"}}}}}), Json::array());
	CHECK(keys.keysFor("transport.toggle", {{"setting", "cycle"}}).empty());
	CHECK(keys.keysFor("transport.toggle") == Strings{"Space"});

	// What doesn't fit is left out, the rest stays.
	keys.customize(
		Json::array({{{"command", "no.such"}, {"keys", {"F7"}}}, {{"command", "marker.add"}, {"keys", {"Nope"}}},
			{{"command", "transport.stop"}, {"keys", {"F11"}}}}),
		Json::array());
	CHECK(keys.keysFor("marker.add") == Strings{"Insert"});
	CHECK(keys.keysFor("transport.stop") == Strings{"F11"});

	// Macros are commands that keys and menus run, as long as they exist.
	const Json macros = Json::array({{{"name", "Stop and Back"},
		{"commands",
			{{{"command", "transport.stop"}},
				{{"command", "transport.locate"}, {"parameters", {{"target", "projectStart"}}}}}}}});
	keys.customize(Json::array({{{"command", "macro.Stop and Back"}, {"keys", {"Mod+Alt+B"}}}}), macros);
	CHECK(keys.keysFor("macro.Stop and Back") == Strings{"Ctrl+Alt+B"});
	CHECK_NOTHROW(keys.check("macro.Stop and Back", Json::object()));
	CHECK_THROWS_AS(keys.check("macro.Other", Json::object()), std::invalid_argument);
	CHECK_THROWS_AS(keys.add({"macro.Mine", "A UI command can't be a macro.", {}}), std::invalid_argument);
	keys.customize(Json::array(), Json::array());
	CHECK_THROWS_AS(keys.check("macro.Stop and Back", Json::object()), std::invalid_argument);
	CHECK(keys.keysFor("history.undo") == Strings{"Ctrl+Z"});
}

TEST_CASE("the key commands list every command a key can run with its default keys", "[unit]")
{
	engine::Engine engine;
	ui::EngineBinding binding(engine);
	ui::KeyCommands keys(engine, binding, Platform::Mac);
	keys.add({"test.first", "A command of the UI's own.", {}});
	keys.bind({"F7", "test.first", Json::object(), "project"});
	const Json commands = keys.commands();
	CHECK(entryOf(commands, "test.first") ==
		Json({{"command", "test.first"}, {"parameters", Json::object()}, {"description", "A command of the UI's own."},
			{"zone", "project"}, {"keys", {"F7"}}}));
	CHECK(entryOf(commands, "transport.toggle", {{"setting", "cycle"}}).at("keys") == Json({"Num/"}));
	CHECK(entryOf(commands, "transport.set", {{"left", "cursor"}}).at("keys") == Json({"Mod+Num1"}));
	CHECK(entryOf(commands, "history.undo").at("keys") == Json({"Mod+Z"}));
	CHECK(entryOf(commands, "track.add").is_null());   // needs parameters
	CHECK(entryOf(commands, "project.get").is_null()); // only reads
	// Commands that need one of their parameters, though none is required, aren't listed without (#971).
	CHECK(entryOf(commands, "chordPads.trigger").is_null());
	CHECK(entryOf(commands, "marker.locate").is_null());
	CHECK(entryOf(commands, "marker.setLocators").is_null());
	CHECK_FALSE(entryOf(commands, "transport.play").is_null());
	// Trigger Arranger Event 1 to 9 (reference manual p. 411) are listed without keys, for the user to give some.
	CHECK(entryOf(commands, "arranger.trigger").is_null());
	CHECK(entryOf(commands, "arranger.trigger", {{"number", 1}}).at("keys") == Json::array());
	CHECK_FALSE(entryOf(commands, "arranger.trigger", {{"number", 9}}).is_null());
	CHECK(entryOf(commands, "arranger.trigger", {{"number", 10}}).is_null());
	// Lock Record and Unlock Record (p. 356) too (#645).
	CHECK(entryOf(commands, "transport.set", {{"lockRecord", true}}).at("keys") == Json::array());
	CHECK(entryOf(commands, "transport.set", {{"lockRecord", false}}).at("keys") == Json::array());
	// The track visibility configurations at the first eight positions have none either (p. 455): Mod+Alt with a digit
	// types a character on many keyboards.
	for (int position = 1; position <= 8; ++position)
		CHECK(entryOf(commands, "trackVisibility.set", {{"configurationPosition", position}}).at("keys") ==
			Json::array());
	CHECK(entryOf(commands, "trackVisibility.set", {{"configurationPosition", 9}}).is_null());
	// Save Mixer Snapshot runs without parameters and is listed without keys (pp. 451-453). Recall Snapshot 1 to 10
	// are UI commands of the app (mixer.recallSnapshot1 to mixer.recallSnapshot10), which ask before deleting plug-in
	// automation, so the engine's mixer.recallSnapshot with a number isn't listed here.
	CHECK(entryOf(commands, "mixer.saveSnapshot").at("keys") == Json::array());
	CHECK(entryOf(commands, "mixer.recallSnapshot").is_null());
	CHECK(entryOf(commands, "mixer.recallSnapshot", {{"snapshot", 1}}).is_null());
	keys.customize(Json::array({{{"command", "arranger.trigger"}, {"parameters", {{"number", 2}}}, {"keys", {"F8"}}}}),
		Json::array());
	CHECK(keys.keysFor("arranger.trigger", {{"number", 2}}) == Strings{"F8"});
}

TEST_CASE("key commands presets and files are kept by the engine", "[unit]")
{
	// Reference manual p. 1559: presets of the key commands and macros, and files to take them to another computer.
	const test::TempDir dir;
	engine::Engine engine(audio::makeBackends(), dir.path());
	engine::Client client(engine);
	const Json mine = Json::array({{{"command", "transport.stop"}, {"keys", {"F11"}}}});
	const Json macros = Json::array({{{"name", "Stop"}, {"commands", {{{"command", "transport.stop"}}}}}});
	run(client, "settings.set", {{"values", {{"ui.keyCommands", mine}, {"ui.macros", macros}}}});
	CHECK_THAT(reject(client, "settings.set", {{"key", "ui.keyCommands"}, {"value", {{{"keys", {"F1"}}}}}}),
		ContainsSubstring("command"));

	// A preset holds the settings' key commands and macros, or those given.
	run(client, "keyCommands.savePreset", {{"name", "Mine"}});
	run(client, "keyCommands.savePreset",
		{{"name", "Empty"}, {"keyCommands", Json::array()}, {"macros", Json::array()}});
	CHECK(setting(client, "ui.keyCommandPresets") ==
		Json({{"Mine", {{"keyCommands", mine}, {"macros", macros}}},
			{"Empty", {{"keyCommands", Json::array()}, {"macros", Json::array()}}}}));
	CHECK_THAT(reject(client, "keyCommands.savePreset", {{"name", ""}}), ContainsSubstring("name"));
	CHECK_THAT(reject(client, "keyCommands.savePreset", {{"name", "Bad"}, {"keyCommands", {{{"keys", "F1"}}}}}),
		ContainsSubstring("preset"));
	run(client, "keyCommands.removePreset", {{"name", "Empty"}});
	CHECK_THAT(reject(client, "keyCommands.removePreset", {{"name", "Empty"}}), ContainsSubstring("Empty"));
	CHECK(setting(client, "ui.keyCommandPresets").size() == 1);

	// A file of them, read back as a preset.
	const std::string file = (dir.path() / "keys.json").u8string();
	run(client, "keyCommands.export", {{"path", file}});
	run(client, "keyCommands.import", {{"path", file}, {"name", "Imported"}});
	CHECK(setting(client, "ui.keyCommandPresets").at("Imported") == Json({{"keyCommands", mine}, {"macros", macros}}));
	{
		std::ofstream other(dir.path() / "other.json");
		other << R"({"version": 1})";
	}
	CHECK_THAT(reject(client, "keyCommands.import", {{"path", (dir.path() / "other.json").u8string()}, {"name", "X"}}),
		ContainsSubstring("no key commands file"));
	// A format or version of another type is the readable message, not the JSON library's type error.
	{
		std::ofstream format(dir.path() / "format.json");
		format << R"({"format": 1, "version": 1})";
		std::ofstream version(dir.path() / "version.json");
		version << R"({"format": "gnubase.keyCommands", "version": "1"})";
	}
	CHECK_THAT(reject(client, "keyCommands.import", {{"path", (dir.path() / "format.json").u8string()}, {"name", "X"}}),
		ContainsSubstring("no key commands file"));
	CHECK_THAT(
		reject(client, "keyCommands.import", {{"path", (dir.path() / "version.json").u8string()}, {"name", "X"}}),
		ContainsSubstring("another version"));
	CHECK_THAT(reject(client, "keyCommands.import", {{"path", (dir.path() / "none.json").u8string()}, {"name", "X"}}),
		ContainsSubstring("can't read"));
}

TEST_CASE("the user's key commands and macros take effect in the app and the Edit menu", "[ui]")
{
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	// Each menu item shows its keys once, also after the menu was built again for the macros.
	const auto menuKeys = [&app]
	{
		Strings shown;
		for (const Json& found :
			elements(app, "#transport-menu > menuitem[command=\"transport.toggle\"]:not([parameters]) .menu-keys"))
			shown.push_back(found.value("text", std::string()));
		return shown;
	};
	CHECK(menuKeys() == Strings{"Space"});
	CHECK(elements(app, "menuitem[command] .menu-keys").size() == elements(app, "menuitem[command]").size());
	app.call("settings.set",
		{{"values",
			{{"ui.keyCommands", {{{"command", "transport.toggle"}, {"keys", {"F11"}}}}},
				{"ui.macros", {{{"name", "Play"}, {"commands", {{{"command", "transport.play"}}}}}}}}}});
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("transport.toggle") == Strings{"F11"}; }));
	CHECK(app.waitUntil([&menuKeys] { return menuKeys() == Strings{"F11"}; }));
	CHECK(elements(app, "menuitem[command] .menu-keys").size() == elements(app, "menuitem[command]").size());
	press(app, "F11");
	CHECK(app.waitUntil([&app] { return app.call("transport.get").at("playing") == true; }));
	app.call("transport.stop");
	// Edit > Macros runs the macro.
	REQUIRE(elements(app, "#macros-menu menuitem[command=\"macro.Play\"]").size() == 1);
	app.keys().run("macro.Play", Json::object(), app.main(), nullptr);
	CHECK(app.waitUntil([&app] { return app.call("transport.get").at("playing") == true; }));
	app.call("transport.stop");

	// The next start keeps them.
	app.restart();
	CHECK(app.keys().keysFor("transport.toggle") == Strings{"F11"});
	CHECK_NOTHROW(app.keys().check("macro.Play", Json::object()));
}

TEST_CASE("tooltips show the keys bound to their control's command and follow assignments", "[ui]")
{
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.shell().step(std::chrono::milliseconds(0));

	const auto menuKeys = [&app]() -> Json
	{
		const Json found = elements(app, "#transport-menu > menuitem[command=\"transport.play\"] .menu-keys");
		return found.size() == 1 ? found[0].value("text", std::string()) : Json();
	};
	CHECK(menuKeys() == "NumEnter");

	// Menus and tooltips show all the keys of a command, the same way, as the platform writes them.
	hover(app, "#start");
	REQUIRE(tooltipShows(app, "Start (NumEnter)"));
	hover(app, "#toolbar button[tool=objectSelection]");
	REQUIRE(tooltipShows(app, "Object Selection (1)"));
	hover(app, "#snap");
	REQUIRE(tooltipShows(app, "Snap On/Off (J)"));
	CHECK(element(app, "#snap").value("attributes", Json::object()).value("title", std::string()) == "Snap On/Off");

	// A command without a key shows the reference's trailing exclamation mark (reference manual p. 1554).
	hover(app, "#toolbar button[tool=comp]");
	REQUIRE(tooltipShows(app, "Comp!"));

	// A track control whose command the UI knows shows its key too.
	Json controls = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["midi"].push_back("editInPlace");
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil(
		[&app] { return elements(app, "#track-list .track-controls button[control=editInPlace]").size() == 1; }));
	hover(app, "#track-list .track-controls button[control=editInPlace]");
	REQUIRE(tooltipShows(app, "Edit In-Place (" + shown("Mod+Shift+I") + ")"));

	// The tooltip follows the user's key commands: all keys show, and a command with none shows the exclamation mark.
	hover(app, "#snap");
	REQUIRE(tooltipShows(app, "Snap On/Off (J)"));
	app.call("settings.set",
		{{"values",
			{{"ui.keyCommands",
				Json::array({{{"command", "edit.snap"}, {"keys", {"F5", "Mod+Alt+J"}}},
					{{"command", "tool.objectSelection"}, {"keys", Json::array()}},
					{{"command", "transport.play"}, {"keys", {"F7", "Mod+Alt+P"}}}})}}}});
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("edit.snap").size() == 2; }));
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json found = elements(app, "tooltip");
			return found.size() == 1 && found[0].value("visible", false) &&
				found[0].value("text", std::string()) == "Snap On/Off (F5, " + shown("Mod+Alt+J") + ")";
		}));
	REQUIRE(app.waitUntil([&menuKeys] { return menuKeys() == "F7, " + shown("Mod+Alt+P"); }));
	hover(app, "#start");
	REQUIRE(tooltipShows(app, "Start (F7, " + shown("Mod+Alt+P") + ")"));
	hover(app, "#toolbar button[tool=objectSelection]");
	REQUIRE(tooltipShows(app, "Object Selection!"));

	app.call("settings.set",
		{{"values", {{"ui.keyCommands", Json::array({{{"command", "edit.snap"}, {"keys", Json::array()}}})}}}});
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("edit.snap").empty(); }));
	hover(app, "#snap");
	REQUIRE(tooltipShows(app, "Snap On/Off!"));
}

TEST_CASE("the key commands dialog finds, assigns, removes and resets keys", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);

	// Searching by name filters the list; the categories are the commands' areas.
	type(app, "#keycommands-search", "transport.st");
	const Strings found = shownCommands(app);
	CHECK(std::find(found.begin(), found.end(), "transport.stop") != found.end());
	CHECK(std::find(found.begin(), found.end(), "history.undo") == found.end());
	CHECK(element(app, "#kc-area-transport").at("visible") == true);
	click(app, "#keycommands-reset-search");
	CHECK(shownCommands(app).empty()); // the categories are collapsed
	click(app, "#keycommands-expand");
	CHECK(shownCommands(app).size() > found.size());

	// A key pressed into the key field is added to the selected command's keys.
	select(app, "transport.stop");
	CHECK(shownKeys(app) == Strings{"Num0"});
	assign(app, "Mod+Shift+F12");
	CHECK(shownKeys(app) == Strings{"Num0", shown("Mod+Shift+F12")});
	// A key another command has moves to this one.
	select(app, "history.redo");
	assign(app, "Mod+Z");
	CHECK_THAT(text(app, "#keycommands-message"), ContainsSubstring("history.undo"));
	ok(app);
	CHECK(app.call("settings.get", {{"key", "ui.keyCommands"}}).at("value") ==
		Json::array({{{"command", "history.redo"}, {"keys", {"Mod+Shift+Z", "Mod+Z"}}}, {{"command", "history.undo"}},
			{{"command", "transport.stop"}, {"keys", {"Num0", "Mod+Shift+F12"}}}}));
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("transport.stop").size() == 2; }));
	CHECK(app.keys().keysFor("history.undo").empty());

	// Press Key: the commands with the key pressed.
	openDialog(app);
	click(app, "#keycommands-press-key");
	click(app, "#keycommands-key-search");
	press(app, "Mod+Shift+F12");
	CHECK(shownCommands(app) == Strings{"transport.stop"});
	click(app, "#keycommands-press-key");

	// The filters: customized, assigned and unassigned commands.
	choose(app, "#keycommands-filter", 2); // Customized
	CHECK(shownCommands(app) == Strings{"history.redo", "history.undo", "transport.stop"});
	choose(app, "#keycommands-filter", -1); // Assigned
	Strings assigned = shownCommands(app);
	CHECK(std::find(assigned.begin(), assigned.end(), "history.undo") == assigned.end());
	CHECK(std::find(assigned.begin(), assigned.end(), "transport.stop") != assigned.end());
	choose(app, "#keycommands-filter", 2); // Unassigned
	Strings unassigned = shownCommands(app);
	CHECK(std::find(unassigned.begin(), unassigned.end(), "history.undo") != unassigned.end());
	choose(app, "#keycommands-filter", -3); // All

	// Remove takes away the selected key, but asks first; Cancel keeps it. Reset brings back the defaults.
	select(app, "transport.stop");
	click(app, "#keycommands-keys listitem:last-child");
	click(app, "#keycommands-remove");
	cancelConfirm(app);
	CHECK(shownKeys(app) == Strings{"Num0", shown("Mod+Shift+F12")});
	click(app, "#keycommands-remove");
	confirm(app);
	CHECK(shownKeys(app) == Strings{"Num0"});
	select(app, "history.undo");
	click(app, "#keycommands-reset");
	CHECK(shownKeys(app) == Strings{shown("Mod+Z")});
	ok(app);
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("transport.stop") == Strings{"Num0"}; }));
	CHECK(app.keys().keysFor("history.undo") == Strings{shown("Mod+Z")});

	// Clear All removes every key, also of an entry the dialog doesn't list (a command with parameters no default
	// binding has); Defaults brings them back, but asks first, and Cancel drops what changed.
	app.call("settings.set",
		{{"values",
			{{"ui.keyCommands",
				Json::array({{{"command", "transport.locate"}, {"parameters", {{"target", "projectEnd"}}},
					{"keys", {"F13"}}}})}}}});
	REQUIRE(app.waitUntil(
		[&app] { return app.keys().keysFor("transport.locate", {{"target", "projectEnd"}}) == Strings{"F13"}; }));
	openDialog(app);
	click(app, "#keycommands-clear-all");
	select(app, "transport.toggle");
	CHECK(shownKeys(app).empty());
	ok(app);
	// Clear All removed the unlisted entry's keys too.
	REQUIRE(
		app.waitUntil([&app] { return app.keys().keysFor("transport.locate", {{"target", "projectEnd"}}).empty(); }));
	openDialog(app);
	click(app, "#keycommands-defaults");
	cancelConfirm(app);
	select(app, "transport.toggle");
	CHECK(shownKeys(app).empty()); // Cancel left it cleared
	click(app, "#keycommands-defaults");
	confirm(app);
	ok(app);
	CHECK(app.call("settings.get", {{"key", "ui.keyCommands"}}).at("value") == Json::array());
	CHECK(app.waitUntil([&app] { return app.keys().keysFor("history.redo") == Strings{shown("Mod+Shift+Z")}; }));
}

TEST_CASE("a modifier pressed into the key field on its own assigns no key, so Ctrl+F12 stays one key (#188)", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);

	// F12 has no default key, so that the key after the modifier is the only one the two commands get.
	// A user presses Ctrl down, F12 and Ctrl up in the key field: the two presses of Ctrl are no keys of their own, so
	// the command takes Ctrl+F12 alone, and no command runs at every press of Ctrl afterwards.
	select(app, "transport.stop");
	CHECK(shownKeys(app) == Strings{"Num0"});
	assignHeld(app, {"Ctrl"}, "Ctrl+F12");
	CHECK(shownKeys(app) == Strings{"Num0", shown("Ctrl+F12")});
	// The same with Shift.
	select(app, "transport.play");
	CHECK(shownKeys(app) == Strings{"NumEnter"});
	assignHeld(app, {"Shift"}, "Shift+F12");
	CHECK(shownKeys(app) == Strings{"NumEnter", shown("Shift+F12")});
	// Shift pressed while Ctrl is held is no key either: the press arrives as the key Shift with Ctrl and Shift, which
	// the settings would write as "Mod+Shift+Shift" and read back as a key, so that every later press of Ctrl+Shift ran
	// the command. The command takes the F12 alone.
	select(app, "history.redo");
	CHECK(shownKeys(app) == Strings{shown("Mod+Shift+Z")});
	assignHeld(app, {"Ctrl", "Ctrl+Shift"}, "Ctrl+Shift+F12");
	CHECK(shownKeys(app) == Strings{shown("Mod+Shift+Z"), shown("Ctrl+Shift+F12")});
	// Ctrl+Alt is the same, and the Alt key no longer needs a rule of its own for it.
	select(app, "history.undo");
	CHECK(shownKeys(app) == Strings{shown("Mod+Z")});
	assignHeld(app, {"Ctrl", "Ctrl+Alt"}, "Ctrl+Alt+F12");
	CHECK(shownKeys(app) == Strings{shown("Mod+Z"), shown("Ctrl+Alt+F12")});
	ok(app);
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("transport.stop") == Strings{"Num0", "Ctrl+F12"}; }));
	CHECK(app.keys().keysFor("transport.play") == Strings{"NumEnter", "Shift+F12"});
	CHECK(app.keys().keysFor("history.redo") == Strings{shown("Mod+Shift+Z"), shown("Ctrl+Shift+F12")});
	CHECK(app.keys().keysFor("history.undo") == Strings{shown("Mod+Z"), shown("Ctrl+Alt+F12")});

	// The search by key waits for the key after the modifier in the same way: Ctrl on its own names no key, so the
	// field keeps its prompt until the F12 comes.
	openDialog(app);
	click(app, "#keycommands-press-key");
	click(app, "#keycommands-key-search");
	const std::string prompt = text(app, "#keycommands-key-search");
	app.ui().key(std::nullopt, "Ctrl", ui::KeyAction::Down);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, "#keycommands-key-search") == prompt);
	press(app, "Ctrl+F12");
	CHECK(text(app, "#keycommands-key-search") == shown("Ctrl+F12"));
	CHECK(shownCommands(app) == Strings{"transport.stop"});
	app.ui().key(std::nullopt, "Ctrl", ui::KeyAction::Up);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, "#keycommands-key-search") == shown("Ctrl+F12"));
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));

	// With Ctrl and Shift held, it keeps its prompt until the F12 too.
	openDialog(app);
	click(app, "#keycommands-press-key");
	click(app, "#keycommands-key-search");
	CHECK(text(app, "#keycommands-key-search") == prompt);
	app.ui().key(std::nullopt, "Ctrl", ui::KeyAction::Down);
	app.ui().key(std::nullopt, "Ctrl+Shift", ui::KeyAction::Down);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, "#keycommands-key-search") == prompt);
	press(app, "Ctrl+Shift+F12");
	CHECK(text(app, "#keycommands-key-search") == shown("Ctrl+Shift+F12"));
	CHECK(shownCommands(app) == Strings{"history.redo"});
	app.ui().key(std::nullopt, "Ctrl+Shift", ui::KeyAction::Up);
	app.ui().key(std::nullopt, "Ctrl", ui::KeyAction::Up);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, "#keycommands-key-search") == shown("Ctrl+Shift+F12"));
}

TEST_CASE("the key commands dialog sets up macros", "[ui]")
{
	test::UiApp app({1000, 684});
	app.appUi().showProject();
	openDialog(app);
	click(app, "#keycommands-show-macros");
	click(app, "#keycommands-new-macro");
	type(app, "#keycommands-macro-name", "Restart");
	click(app, "#keycommands-rename-macro");
	select(app, "transport.locate", "transport.locate (target: leftLocator)");
	CHECK(shownKeys(app) == Strings{"Num1"});
	click(app, "#keycommands-add-command");
	select(app, "transport.stop");
	click(app, "#keycommands-add-command");
	select(app, "transport.play");
	click(app, "#keycommands-add-command");
	CHECK(elements(app, "#keycommands-macro-commands listitem").size() == 3);
	// Commands go after the selected one, and move up and down.
	click(app, "#keycommands-macro-commands listitem:first-child");
	click(app, "#keycommands-command-down");
	click(app, "#keycommands-macro-commands listitem:last-child");
	click(app, "#keycommands-remove-command");
	// The macro is a command in the list, and gets keys.
	select(app, "macro.Restart");
	assign(app, "Mod+Alt+R");
	click(app, "#keycommands-duplicate-macro");
	click(app, "#keycommands-delete-macro");
	ok(app);
	const Json macros = app.call("settings.get", {{"key", "ui.macros"}}).at("value");
	REQUIRE(macros.size() == 1);
	CHECK(macros[0].at("name") == "Restart");
	CHECK(macros[0].at("commands") ==
		Json::array({{{"command", "transport.stop"}},
			{{"command", "transport.locate"}, {"parameters", {{"target", "leftLocator"}}}}}));
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("macro.Restart") == Strings{shown("Mod+Alt+R")}; }));

	// Run Macro runs what the dialog shows; Edit > Macros has it.
	app.call("transport.play");
	openDialog(app);
	click(app, "#keycommands-show-macros");
	click(app, "#keycommands-macros listitem:first-child");
	click(app, "#keycommands-run-macro");
	CHECK(app.waitUntil([&app] { return app.call("transport.get").at("playing") == false; }));
	click(app, "#keycommands-cancel");
	CHECK(elements(app, "#macros-menu menuitem[command=\"macro.Restart\"]").size() == 1);

	// A deleted macro's keys go with it: a new macro of its name has none.
	openDialog(app);
	click(app, "#keycommands-show-macros");
	click(app, "#keycommands-new-macro");
	select(app, "macro.Macro 1");
	assign(app, "Mod+Alt+M");
	click(app, "#keycommands-delete-macro");
	click(app, "#keycommands-new-macro");
	select(app, "macro.Macro 1");
	CHECK(shownKeys(app).empty());
	assign(app, "Mod+Alt+M");
	ok(app);
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("macro.Macro 1") == Strings{shown("Mod+Alt+M")}; }));
	openDialog(app);
	click(app, "#keycommands-show-macros");
	click(app, "#keycommands-macros listitem:last-child");
	click(app, "#keycommands-delete-macro");
	ok(app);
	const Json saved = app.call("settings.get", {{"key", "ui.keyCommands"}}).at("value");
	for (const Json& entry : saved)
		CHECK(entry.at("command") != "macro.Macro 1");
	openDialog(app);
	click(app, "#keycommands-show-macros");
	click(app, "#keycommands-new-macro");
	select(app, "macro.Macro 1");
	CHECK(shownKeys(app).empty());
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("a macro is renamed by double-clicking it and pressing Return", "[ui]")
{
	// Reference manual p. 1558: double-click the macro, enter a name for it, and press Return to confirm it. Return is
	// the dialog's OK, which commits the rename of the selected macro to the name in its field first.
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	openDialog(app);
	click(app, "#keycommands-show-macros");
	click(app, "#keycommands-new-macro"); // Macro 1, selected
	REQUIRE(elements(app, "#keycommands-macros listitem").size() == 1);
	// Double-clicking it focuses its name field; that the typed text lands there shows the double-click focused it.
	doubleClick(app, "#keycommands-macros listitem");
	CHECK(element(app, "#keycommands-macro-name").at("value") == "Macro 1");
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "Restart");
	press(app, "Enter"); // Return: the dialog's OK renames the macro and closes
	REQUIRE(closed(app));
	Json macros = app.call("settings.get", {{"key", "ui.macros"}}).at("value");
	REQUIRE(macros.size() == 1);
	CHECK(macros[0].at("name") == "Restart");

	// A name another macro has is refused: Return leaves the dialog open with the message and renames nothing.
	openDialog(app);
	click(app, "#keycommands-show-macros");
	click(app, "#keycommands-new-macro"); // Macro 1, selected, after Restart
	doubleClick(app, "#keycommands-macros listitem:last-child");
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "Restart"); // taken by the first macro
	press(app, "Enter");
	CHECK(open(app)); // refused, so the dialog stayed open
	CHECK_THAT(text(app, "#keycommands-message"), ContainsSubstring("already"));
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));
	macros = app.call("settings.get", {{"key", "ui.macros"}}).at("value");
	REQUIRE(macros.size() == 1);
	CHECK(macros[0].at("name") == "Restart"); // Cancel dropped the new macro
}

TEST_CASE("the key commands dialog saves, loads, deletes, exports and imports presets", "[ui]")
{
	test::UiApp app({1000, 760});
	app.shell().showOsFileDialogs(false);
	openDialog(app);
	select(app, "transport.stop");
	assign(app, "F12");
	type(app, "#keycommands-preset-name", "Mine");
	click(app, "#keycommands-save-preset"); // applies, then saves
	const Json mine = Json::array({{{"command", "transport.stop"}, {"keys", {"Num0", "F12"}}}});
	CHECK(app.call("settings.get", {{"key", "ui.keyCommands"}}).at("value") == mine);
	CHECK(app.call("settings.get", {{"key", "ui.keyCommandPresets"}}).at("value") ==
		Json({{"Mine", {{"keyCommands", mine}, {"macros", Json::array()}}}}));
	CHECK(element(app, "#keycommands-preset").at("value") == "Mine");
	click(app, "#keycommands-defaults");
	confirm(app);
	ok(app);
	CHECK(app.call("settings.get", {{"key", "ui.keyCommands"}}).at("value") == Json::array());

	// Loading a preset replaces the key commands and macros in the dialog; OK applies them.
	openDialog(app);
	choose(app, "#keycommands-preset", 1);
	select(app, "transport.stop");
	CHECK(shownKeys(app) == Strings{"Num0", "F12"});
	ok(app);
	CHECK(app.call("settings.get", {{"key", "ui.keyCommands"}}).at("value") == mine);

	// Export and Import through the file dialogs.
	const test::TempDir dir;
	const auto answer = [&app](const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&app] { return !app.shell().fileDialogs().empty(); }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
	};
	openDialog(app);
	click(app, "#keycommands-export");
	answer(dir.path() / "Studio.json");
	REQUIRE(app.waitUntil([&dir] { return std::filesystem::exists(dir.path() / "Studio.json"); }));
	click(app, "#keycommands-import");
	answer(dir.path() / "Studio.json");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("settings.get", {{"key", "ui.keyCommandPresets"}}).at("value").contains("Studio"); }));
	app.shell().step(std::chrono::milliseconds(0)); // the presets list follows

	choose(app, "#keycommands-preset", 1); // Mine
	click(app, "#keycommands-delete-preset");
	CHECK(app.call("settings.get", {{"key", "ui.keyCommandPresets"}}).at("value").size() == 1);
	click(app, "#keycommands-cancel");
	CHECK(closed(app));
}

TEST_CASE("File > Export > Key Command Assignments writes an HTML list of every key", "[ui]")
{
	// Reference manual pp. 1559-1560: a file that lists all key command assignments, exported as .html.
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	app.shell().showOsFileDialogs(false);
	// The menu item is there, and a customized key shows up as the platform writes it.
	REQUIRE(elements(app, "menuitem[command=\"keyCommands.exportAssignments\"]").size() == 1);
	app.call("settings.set",
		{{"values", {{"ui.keyCommands", Json::array({{{"command", "transport.stop"}, {"keys", {"F11"}}}})}}}});
	REQUIRE(app.waitUntil([&app] { return app.keys().keysFor("transport.stop") == Strings{"F11"}; }));

	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "assignments";
	app.keys().run("keyCommands.exportAssignments", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return !app.shell().fileDialogs().empty(); }));
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Save);
	app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
	// A file without an extension gets .html.
	const std::filesystem::path written = dir.path() / "assignments.html";
	REQUIRE(app.waitUntil([&written] { return std::filesystem::exists(written); }));

	const std::optional<std::string> html = files::readFile(written);
	REQUIRE(html.has_value());
	const std::string content = html.value_or(std::string());
	CHECK_THAT(content, ContainsSubstring("<title>Key Command Assignments</title>"));
	// Every assignment: the category, the command and the keys, including the customized one and a default.
	CHECK_THAT(content, ContainsSubstring("<td>transport</td>"));
	CHECK_THAT(content, ContainsSubstring("transport.stop"));
	CHECK_THAT(content, ContainsSubstring("F11"));
	CHECK_THAT(content, ContainsSubstring("Space")); // transport.toggle's default key
	CHECK_THAT(content, ContainsSubstring("</html>"));
	// Each assignment carries what the list shows and nothing else.
	for (const Json& entry : app.keys().assignments())
		CHECK(entry.size() == 3);
}

TEST_CASE("the exported assignments list takes its text from the string table", "[ui]")
{
	// The document's title, heading and column heads are messages of the table, so a translation and pseudo mode
	// reach them (#52).
	test::UiApp app({1000, 760}, true);
	app.appUi().showProject();
	app.shell().showOsFileDialogs(false);
	const test::TempDir dir;
	const std::filesystem::path written = dir.path() / "assignments.html";
	app.keys().run("keyCommands.exportAssignments", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return !app.shell().fileDialogs().empty(); }));
	app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {written});
	REQUIRE(app.waitUntil([&written] { return std::filesystem::exists(written); }));

	const std::optional<std::string> html = files::readFile(written);
	REQUIRE(html.has_value());
	const std::string content = html.value_or(std::string());
	const ui::StringTable& strings = app.appUi().strings();
	for (const char* id : {"keyCommands.assignmentsTitle", "keyCommands.assignmentsCategory",
			 "keyCommands.assignmentsCommand", "keyCommands.assignmentsKey"})
	{
		INFO(id);
		CHECK(strings.contains(id));
		CHECK_THAT(content, ContainsSubstring(strings.text(id)));
	}
	// In pseudo mode the English words are gone, so the document's text came from the table and not from its code.
	CHECK_THAT(content, !ContainsSubstring("<h1>Key Command Assignments</h1>"));
	CHECK_THAT(content, !ContainsSubstring("<th>Category</th>"));
	CHECK_THAT(content, !ContainsSubstring("<th>Command</th>"));
	CHECK_THAT(content, !ContainsSubstring("<th>Key</th>"));
}

TEST_CASE("a key commands file or assignments list that can't be written or read tells the user why", "[ui]")
{
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	app.shell().showOsFileDialogs(false);
	const test::TempDir dir;
	// A file where the folder to write into would be, so that nothing can be written under it.
	const std::filesystem::path blocker = dir.path() / "blocker";
	std::ofstream(blocker) << "not a folder";
	const std::filesystem::path other = dir.path() / "other.json";
	std::ofstream(other) << "{}";
	const auto answer = [&app](const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&app] { return !app.shell().fileDialogs().empty(); }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
	};
	const auto message = [&app] { return text(app, "#keycommands-message"); };

	// The key commands dialog's Export and Import show the engine's error in the dialog's message.
	openDialog(app);
	click(app, "#keycommands-export");
	answer(blocker / "Studio.json");
	REQUIRE(app.waitUntil([&] { return message().find("can't write the key commands file") != std::string::npos; }));
	click(app, "#keycommands-import");
	answer(other);
	REQUIRE(app.waitUntil([&] { return message().find("is no key commands file") != std::string::npos; }));
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));

	// File > Export > Key Command Assignments, which has no dialog of its own, shows the error in an error dialog.
	app.keys().run("keyCommands.exportAssignments", Json::object(), app.main(), nullptr);
	answer(blocker / "assignments");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#project-error-dialog").empty(); }));
	CHECK(text(app, "#project-error-title") == "Export Key Command Assignments");
	// The message is the write's own error, which says what went wrong, not a sentence of the UI's around it.
	const std::string error = text(app, "#project-error-message");
	CHECK_THAT(error, !ContainsSubstring("Can't write"));
	// A path is in the error once, not twice (the error from the file system already carries it).
	const std::string name = blocker.u8string();
	const auto first = error.find(name);
	CHECK(first != std::string::npos);
	CHECK(error.find(name, first + 1) == std::string::npos);
	click(app, "#project-error-dialog button[result=ok]");
	CHECK(app.waitUntil([&app] { return elements(app, "#project-error-dialog").empty(); }));
}

TEST_CASE("a key commands file error goes away when the next Export or Import starts", "[ui]")
{
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	app.shell().showOsFileDialogs(false);
	const test::TempDir dir;
	const std::filesystem::path blocker = dir.path() / "blocker";
	std::ofstream(blocker) << "not a folder";
	const auto answer = [&app](const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&app] { return !app.shell().fileDialogs().empty(); }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
	};
	const auto message = [&app] { return text(app, "#keycommands-message"); };

	openDialog(app);
	click(app, "#keycommands-export");
	answer(blocker / "Studio.json");
	REQUIRE(app.waitUntil([&] { return !message().empty(); }));

	// Exporting again, somewhere that works, takes the old error away.
	const std::filesystem::path good = dir.path() / "good.json";
	click(app, "#keycommands-export");
	REQUIRE(message().empty());
	answer(good);
	REQUIRE(app.waitUntil([&good] { return std::filesystem::exists(good); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(message().empty());

	// The same for Import: a failure, then a retry that works.
	const std::filesystem::path bad = dir.path() / "bad.json";
	std::ofstream(bad) << "{}";
	click(app, "#keycommands-import");
	answer(bad);
	REQUIRE(app.waitUntil([&] { return !message().empty(); }));
	click(app, "#keycommands-import");
	REQUIRE(message().empty());
	answer(good);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.waitUntil([&app] { return app.shell().fileDialogs().empty(); }));
	CHECK(message().empty());
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("a key commands file command that worked takes another message away", "[ui]")
{
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	app.shell().showOsFileDialogs(false);
	const test::TempDir dir;
	const auto answer = [&app](const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&app] { return !app.shell().fileDialogs().empty(); }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
	};
	const auto message = [&app] { return text(app, "#keycommands-message"); };
	// A message from something else, which the file commands, run without the dialog's buttons, don't clear at start.
	const auto someMessage = [&]
	{
		click(app, "#keycommands-save-preset"); // without a name
		REQUIRE(!message().empty());
	};
	const std::filesystem::path good = dir.path() / "good.json";

	openDialog(app);
	someMessage();
	app.keys().run("keyCommands.exportFile", Json::object(), app.main(), nullptr);
	answer(good);
	CHECK(app.waitUntil([&] { return message().empty(); }));
	REQUIRE(std::filesystem::exists(good));

	someMessage();
	app.keys().run("keyCommands.importFile", Json::object(), app.main(), nullptr);
	answer(good);
	CHECK(app.waitUntil([&] { return message().empty(); }));
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));
}

namespace
{
	// A file that is in the way of an export: a name without a space, which can't wrap at a word, in a path that is no
	// folder, so that the export fails with an error that carries the whole path.
	std::filesystem::path blockedExport(const test::TempDir& dir)
	{
		const std::filesystem::path blocker = dir.path() / std::string(120, 'k');
		std::ofstream(blocker) << "not a folder";
		return blocker / "Studio.json";
	}

	// Clicks Export and answers its file dialog with the file; the message shows what the export said.
	void exportInto(test::UiApp& app, const std::filesystem::path& file)
	{
		click(app, "#keycommands-export");
		REQUIRE(app.waitUntil([&app] { return !app.shell().fileDialogs().empty(); }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
		REQUIRE(app.waitUntil([&app] { return !text(app, "#keycommands-message").empty(); }));
	}

	Json boxOf(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).at("box");
	}

	// The element of RmlUi's tree with this id, in any document of the main window.
	Rml::Element* rmlElement(test::UiApp& app, const std::string& id)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* found = context.GetDocument(i)->GetElementById(id))
				return found;
		return nullptr;
	}

	double bottom(const Json& box)
	{
		return box.at("y").get<double>() + box.at("height").get<double>();
	}

	double right(const Json& box)
	{
		return box.at("x").get<double>() + box.at("width").get<double>();
	}
}

TEST_CASE("a long file path in the key commands message stays inside the dialog and off the buttons", "[ui]")
{
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	app.shell().showOsFileDialogs(false);
	const test::TempDir dir;
	openDialog(app);
	// The row's height with a message of one line: Save without a preset name.
	click(app, "#keycommands-save-preset");
	REQUIRE(app.waitUntil([&app] { return !text(app, "#keycommands-message").empty(); }));
	const double oneLine = boxOf(app, "#keycommands-message").at("height").get<double>();
	REQUIRE(oneLine > 0.0);
	exportInto(app, blockedExport(dir));
	const Json message = boxOf(app, "#keycommands-message");
	const Json dialog = boxOf(app, "#key-commands");
	const Json apply = boxOf(app, "#keycommands-apply");
	// The path is broken into lines inside the message (an unbroken one ran on as a one-line row, past the buttons).
	CHECK(message.at("height").get<double>() > 2.0 * oneLine);
	CHECK(message.at("x").get<double>() >= dialog.at("x").get<double>());
	CHECK(right(message) <= apply.at("x").get<double>());
	CHECK(right(apply) <= right(dialog));
	CHECK(right(boxOf(app, "#keycommands-ok")) <= right(dialog));
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("the key commands dialog's buttons stay inside the window with the macros and a long error", "[ui]")
{
	const auto [width, height] = GENERATE(std::pair{1024, 600}, std::pair{1000, 760}, std::pair{1280, 720});
	INFO("window " << width << "x" << height);
	test::UiApp app({width, height});
	app.appUi().showProject();
	app.shell().showOsFileDialogs(false);
	const test::TempDir dir;
	openDialog(app);
	click(app, "#keycommands-show-macros");
	exportInto(app, blockedExport(dir));
	const Json dialog = boxOf(app, "#key-commands");
	CHECK(dialog.at("y").get<double>() >= 0.0);
	CHECK(bottom(dialog) <= height);
	// A long error takes no more than its cap, and scrolls.
	CHECK(boxOf(app, "#keycommands-message").at("height").get<double>() <= 66.0);
	for (const char* selector : {"#keycommands-apply", "#keycommands-cancel", "#keycommands-ok"})
	{
		const Json box = boxOf(app, selector);
		INFO(selector);
		CHECK(box.at("y").get<double>() >= 0.0);
		CHECK(bottom(box) <= height);
		CHECK(right(box) <= width);
	}
	// The dialog is capped at 85% of the window, so with the macros and a long error its body scrolls, above the
	// buttons.
	Rml::Element* body = rmlElement(app, "keycommands-body");
	REQUIRE(body != nullptr);
	CHECK(body->GetScrollHeight() > body->GetClientHeight());
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("the key commands message wraps at spaces and breaks only a word that doesn't fit a line", "[ui]")
{
	test::UiApp app({1000, 760});
	app.appUi().showProject();
	openDialog(app);
	Rml::Element* message = rmlElement(app, "keycommands-message");
	REQUIRE(message != nullptr);
	CHECK(message->GetComputedValues().word_break() == Rml::Style::WordBreak::BreakWord);
	click(app, "#keycommands-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("Cancel and Escape leave no question behind for the next confirmation", "[ui]")
{
	// confirm.rml clears the global ConfirmDialog however it closes, so that a later gnubase.ui.confirm{} without a
	// question of its own asks nothing stale and its OK runs no earlier caller's onOk.
	test::UiApp app({1000, 760});
	openDialog(app);
	select(app, "transport.stop");
	click(app, "#keycommands-keys listitem:last-child");
	for (const char* close : {"cancel", "escape"})
	{
		INFO(close);
		click(app, "#keycommands-remove");
		REQUIRE(app.waitUntil([&app] { return !elements(app, "#confirm-dialog").empty(); }));
		CHECK(text(app, "#confirm-title") == "Remove Key Command");
		if (std::string(close) == "cancel")
			click(app, "#confirm-cancel");
		else
			press(app, "Escape");
		REQUIRE(app.waitUntil([&app] { return elements(app, "#confirm-dialog").empty(); }));
		const std::optional<std::string> error = app.lua().run("gnubase.ui.confirm{}", "confirm");
		INFO(error.value_or(""));
		REQUIRE(!error.has_value());
		REQUIRE(app.waitUntil([&app] { return !elements(app, "#confirm-dialog").empty(); }));
		CHECK(text(app, "#confirm-title") == "Confirm");
		confirm(app);
		REQUIRE(app.waitUntil([&app] { return elements(app, "#confirm-dialog").empty(); }));
		CHECK(shownKeys(app) == Strings{"Num0"}); // the stale Remove didn't run
	}
	click(app, "#keycommands-cancel");
	CHECK(closed(app));
}

TEST_CASE("tool modifiers ask before an action takes another's keys, from Assign and from the list", "[ui]")
{
	// Reference manual pp. 1574 and 1602. By default dragDrop.copy is Alt and dragDrop.sharedCopy is Alt-Shift, both of
	// the Drag & Drop tool (ui/eventtools.cpp); the modifier list's choices are None, Ctrl, Alt, Shift, Ctrl-Alt,
	// Ctrl-Shift, Alt-Shift, Ctrl-Alt-Shift, in that order.
	test::UiApp app({1000, 760});
	app.keys().run("dialog.preferences", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#preferences").empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#pages-editing-tool-modifiers");
	CHECK(element(app, "#pref-tool-dragDrop-copy").at("value") == "alt");
	CHECK(element(app, "#pref-tool-dragDrop-sharedCopy").at("value") == "alt+shift");

	// Assign (p. 1574) Ctrl-Shift to copy, which nothing else of the tool has yet, so it doesn't ask.
	click(app, "#pref-tool-assign-dragDrop-copy", {"ctrl", "shift"});
	CHECK(element(app, "#pref-tool-dragDrop-copy").at("value") == "ctrl+shift");

	// The drop-down list (p. 1602): moving sharedCopy one step, from Alt-Shift onto copy's Ctrl-Shift, asks first.
	click(app, "#pref-tool-dragDrop-sharedCopy"); // opens the list
	press(app, "Up");                             // Alt-Shift -> Ctrl-Shift
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#confirm-ok").empty(); }));
	CHECK_THAT(text(app, "#confirm-message"), ContainsSubstring("Copy"));
	CHECK_THAT(text(app, "#confirm-message"), ContainsSubstring("Ctrl-Shift"));
	// Cancel puts the list back to what it showed; sharedCopy keeps its keys and copy keeps theirs.
	cancelConfirm(app);
	CHECK(element(app, "#pref-tool-dragDrop-sharedCopy").at("value") == "alt+shift");
	CHECK(element(app, "#pref-tool-dragDrop-copy").at("value") == "ctrl+shift");
	// Replace takes the keys and leaves copy without any.
	click(app, "#pref-tool-dragDrop-sharedCopy");
	press(app, "Up");
	confirm(app);
	CHECK(element(app, "#pref-tool-dragDrop-sharedCopy").at("value") == "ctrl+shift");
	CHECK(element(app, "#pref-tool-dragDrop-copy").at("value") == "");

	// Assign asks the same: copy takes the Ctrl-Shift keys sharedCopy has; Cancel keeps both, Replace takes them.
	click(app, "#pref-tool-assign-dragDrop-copy", {"ctrl", "shift"});
	cancelConfirm(app);
	CHECK(element(app, "#pref-tool-dragDrop-copy").at("value") == "");
	CHECK(element(app, "#pref-tool-dragDrop-sharedCopy").at("value") == "ctrl+shift");
	click(app, "#pref-tool-assign-dragDrop-copy", {"ctrl", "shift"});
	confirm(app);
	CHECK(element(app, "#pref-tool-dragDrop-copy").at("value") == "ctrl+shift");
	CHECK(element(app, "#pref-tool-dragDrop-sharedCopy").at("value") == "");

	click(app, "#preferences-ok");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#preferences").empty(); }));
	CHECK(app.call("settings.get", {{"key", "ui.toolModifiers"}}).at("value") ==
		Json({{"dragDrop.copy", "ctrl+shift"}, {"dragDrop.sharedCopy", ""}}));
}
