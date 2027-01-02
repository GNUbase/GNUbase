// SPDX-License-Identifier: GPL-3.0-or-later
// Context help (#1869, docs/features/context-help.md): the help panel tells what the element under the mouse does, with
// its key command, in the left zone or a window of its own. The tests move the mouse with ui::Automation, as MCP's
// ui_move does, and read the panel's DOM.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/helppanel.h"
#include "ui/localization.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	std::string textOf(test::UiApp& app, const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		// An element with children has its text in its first child.
		if (found[0].contains("children") && !found[0].at("children").empty())
			return found[0].at("children")[0].value("text", std::string());
		return found[0].value("text", std::string());
	}

	bool shown(test::UiApp& app, const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		return found.size() == 1 && found[0].at("visible").get<bool>();
	}

	void hover(test::UiApp& app, const std::string& selector)
	{
		app.ui().move(std::nullopt, {selector, 0, std::nullopt});
	}

	void openHelp(test::UiApp& app)
	{
		app.appUi().showProject();
		app.keys().run("window.help", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return shown(app, ".help-panel .help-empty"); }));
	}
}

TEST_CASE("the help panel shows what the control under the mouse does", "[ui]")
{
	test::UiApp app({1200, 800});
	openHelp(app);
	CHECK(app.appUi().docking().showing("help"));
	CHECK(shown(app, "#left-zone"));
	CHECK(!shown(app, ".help-panel .help-content"));

	// A toolbar button: its tooltip names it, its tool attribute implies its command, and the section it is in says
	// what it does.
	hover(app, "#toolbar button[tool=split]");
	REQUIRE(shown(app, ".help-panel .help-content"));
	CHECK(!shown(app, ".help-panel .help-empty"));
	CHECK(textOf(app, ".help-panel .help-name") == "Split");
	CHECK_THAT(textOf(app, ".help-panel .help-description"), ContainsSubstring("tool"));
	REQUIRE(shown(app, ".help-panel .help-command"));
	const std::vector<std::string> splitKeys = app.keys().keysFor("tool.split");
	REQUIRE(!splitKeys.empty());
	CHECK(textOf(app, ".help-panel .help-keys") == splitKeys.front());

	// A zone toggle and a nudge button: the commands their toggle and nudge attributes imply. The toolbar hides
	// these sections when the window is narrow, so ask helpFor directly.
	Rml::ElementDocument* project = app.main().context().GetDocument(0);
	REQUIRE(project != nullptr);
	Rml::Element* leftZoneToggle = project->GetElementById("show-left-zone");
	REQUIRE(leftZoneToggle != nullptr);
	const ui::Help leftZoneHelp = ui::helpFor(*leftZoneToggle, app.keys());
	CHECK(leftZoneHelp.name == "Show/Hide Left Zone");
	CHECK(leftZoneHelp.command == "window.leftZone");
	CHECK(leftZoneHelp.keys == app.keys().keysFor("window.leftZone"));
	Rml::Element* nudge = project->QuerySelector("button[nudge='edit.nudgeLeft']");
	REQUIRE(nudge != nullptr);
	const ui::Help nudgeHelp = ui::helpFor(*nudge, app.keys());
	CHECK(nudgeHelp.command == "edit.nudgeLeft");
	CHECK(nudgeHelp.keys == app.keys().keysFor("edit.nudgeLeft"));

	// A menu item: its command's description, and the keys bound to it now.
	app.ui().click(std::nullopt, {"#menu-bar button[menu=file-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	hover(app, "menuitem[command='file.save']");
	CHECK(textOf(app, ".help-panel .help-name") == "Save");
	CHECK(textOf(app, ".help-panel .help-description") == app.keys().description("file.save"));
	REQUIRE(shown(app, ".help-panel .help-command"));
	const std::vector<std::string> keys = app.keys().keysFor("file.save");
	REQUIRE(!keys.empty());
	CHECK(textOf(app, ".help-panel .help-keys") == keys.front());

	// The keys are the ones assigned when the mouse comes to the item, and their absence is said.
	app.keys().bind({"Mod+Shift+F9", "file.save"});
	hover(app, "menuitem[command='file.saveAs']");
	hover(app, "menuitem[command='file.save']");
	CHECK_THAT(textOf(app, ".help-panel .help-keys"), ContainsSubstring("F9"));
	app.ui().key(std::nullopt, "Escape");
	app.ui().click(std::nullopt, {"#menu-bar button[menu=help-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	hover(app, "menuitem[command='window.help']");
	CHECK(textOf(app, ".help-panel .help-name") == "Context Help");
	CHECK(textOf(app, ".help-panel .help-keys") == "none assigned");
}

TEST_CASE("the help panel keeps what it shows while the mouse is in it, and its link opens the docs", "[ui]")
{
	test::UiApp app({1200, 800});
	std::vector<std::string> opened;
	app.appUi().openUrlWith([&opened](const std::string& url) { opened.push_back(url); });
	openHelp(app);
	CHECK(shown(app, ".help-panel .help-empty"));

	hover(app, "#toolbar button[tool=split]");
	CHECK(!shown(app, ".help-panel .help-link"));
	hover(app, "#left-zone");
	CHECK(textOf(app, ".help-panel .help-name") == "Split");
	hover(app, "#toolbar #auto-scroll-settings");
	REQUIRE(shown(app, ".help-panel .help-link"));
	// The help panel's own tab has only a name: the way to the link crosses it and keeps the link's page.
	hover(app, "#left-zone tab[panel=help]");
	CHECK(textOf(app, ".help-panel .help-name") == "Select Auto-Scroll Settings");
	REQUIRE(shown(app, ".help-panel .help-link"));
	app.ui().click(std::nullopt, {".help-panel .help-link", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(opened.size() == 1);
	CHECK_THAT(opened[0], ContainsSubstring("docs/features/event-display.md"));
	CHECK(textOf(app, ".help-panel .help-name") == "Select Auto-Scroll Settings");
}

TEST_CASE("the help panel follows the mouse over other windows too, also in a window of its own", "[ui]")
{
	test::UiApp app({1200, 800});
	openHelp(app);
	app.appUi().docking().setFloating("help", true);
	const ui::Window* window = app.appUi().docking().windowOf("help");
	REQUIRE(window != nullptr);
	REQUIRE(window->id() != app.main().id());
	hover(app, "#toolbar button[tool=split]");
	const Json name = app.ui().dom(window->id(), ".help-panel .help-name", 0).at("elements");
	REQUIRE(name.size() == 1);
	CHECK(name[0].value("text", std::string()) == "Split");

	// The panel's own window is all part of the panel: its Dock button and the empty part around the text keep the
	// control's help and link, so the link still opens the control's page.
	hover(app, "#toolbar #auto-scroll-settings");
	const Json link = app.ui().dom(window->id(), ".help-panel .help-link", 0).at("elements");
	REQUIRE(link.size() == 1);
	CHECK(link[0].at("visible").get<bool>());
	app.ui().move(window->id(), {"#dock", 0, std::nullopt});
	app.ui().move(window->id(), {"#panel-content", 0, std::nullopt});
	const Json shownName = app.ui().dom(window->id(), ".help-panel .help-name", 0).at("elements");
	REQUIRE(shownName.size() == 1);
	CHECK(shownName[0].value("text", std::string()) == "Select Auto-Scroll Settings");
	const Json shownLink = app.ui().dom(window->id(), ".help-panel .help-link", 0).at("elements");
	REQUIRE(shownLink.size() == 1);
	CHECK(shownLink[0].at("visible").get<bool>());
}

TEST_CASE("window.help shows the panel and hides it again", "[ui]")
{
	test::UiApp app({1200, 800});
	app.appUi().showProject();
	CHECK(!app.appUi().docking().showing("help"));
	app.keys().run("window.help", Json::object(), app.main(), nullptr);
	CHECK(app.appUi().docking().showing("help"));
	app.keys().run("window.help", Json::object(), app.main(), nullptr);
	CHECK(!app.appUi().docking().showing("help"));
	app.keys().run("window.help", Json::object(), app.main(), nullptr);
	CHECK(app.appUi().docking().showing("help"));

	// In the Help menu, where the way to it lives; the Window menu no longer has it.
	app.ui().click(std::nullopt, {"#menu-bar button[menu=help-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(shown(app, "#help-menu menuitem[command='window.help']"));
	app.ui().key(std::nullopt, "Escape");
	app.ui().click(std::nullopt, {"#menu-bar button[menu=window-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(!shown(app, "#window-menu menuitem[command='window.help']"));
	app.ui().key(std::nullopt, "Escape");
}

TEST_CASE("the project window's menu bar ends with the Help menu", "[ui]")
{
	test::UiApp app({1200, 800});
	app.appUi().showProject();
	const Json buttons = app.ui().dom(std::nullopt, "#menu-bar button", 32).at("elements");
	REQUIRE(buttons.size() >= 2);
	CHECK(buttons.back().at("attributes").at("menu") == "help-menu");
	CHECK(textOf(app, "#menu-bar button[menu=help-menu]") == "Help");
	// The menu itself says what it holds.
	Rml::ElementDocument* project = app.main().context().GetDocument(0);
	REQUIRE(project != nullptr);
	const Rml::Element* menu = project->GetElementById("help-menu");
	REQUIRE(menu != nullptr);
	CHECK(ui::helpFor(*menu, app.keys()).description == app.appUi().strings().text("help.helpMenu"));
}

TEST_CASE("the C++-built panels have help texts", "[ui]")
{
	test::UiApp app({1200, 800});
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}});
	// The list builds the row once the display has taken the project read the add asks for; the engine
	// answers that on its own thread, so the step right after the call may not have handed it on yet (it
	// lost that race on CI's loaded Linux runners). Wait for the row, as the tests that read the track
	// list do.
	REQUIRE(app.waitUntil(
		[&app] { return app.ui().dom(std::nullopt, ".track-list listitem", 0).at("elements").size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	Rml::ElementDocument* project = app.main().context().GetDocument(0);
	REQUIRE(project != nullptr);

	// The track list's rows: the name field and every control of the track controls preset.
	const Rml::Element* nameField = project->QuerySelector(".track-list .track-name-field");
	REQUIRE(nameField != nullptr);
	CHECK(ui::helpFor(*nameField, app.keys()).description == app.appUi().strings().text("help.trackList.name"));
	Rml::ElementList controls;
	project->QuerySelectorAll(controls, ".track-list .track-controls [control]");
	REQUIRE(!controls.empty());
	for (const Rml::Element* control : controls)
	{
		const auto name = control->GetAttribute<Rml::String>("control", "");
		INFO(name);
		const std::string id = "help.trackControl." + name;
		const ui::Help help = ui::helpFor(*control, app.keys());
		CHECK(help.description == app.appUi().strings().text(id));
		CHECK(help.description != id); // an unknown id returns the id itself
	}

	// Every control that ui.trackControls can show, not only an audio track's defaults, has a text that isn't its id.
	const Json shown = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	std::set<std::string> everyControl;
	for (const auto& [type, list] : shown.items())
		for (const Json& control : list)
			everyControl.insert(control.get<std::string>());
	REQUIRE(!everyControl.empty());
	for (const std::string& name : everyControl)
	{
		INFO(name);
		const std::string id = "help.trackControl." + name;
		CHECK(app.appUi().strings().text(id) != id);
	}

	// The inspector's sections and their controls: a control with a text of its own, and the input chooser, which
	// has one since it names the control room's external inputs and its talkback too.
	app.appUi().docking().open("inspector");
	app.ui().click(std::nullopt, {".track-list .track-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	const Rml::Element* mute = project->QuerySelector(".inspector [section=basics] [control=mute]");
	REQUIRE(mute != nullptr);
	CHECK(ui::helpFor(*mute, app.keys()).description == app.appUi().strings().text("help.trackControl.mute"));
	const Rml::Element* input = project->QuerySelector(".inspector [section=routing] [control=input]");
	REQUIRE(input != nullptr);
	CHECK(ui::helpFor(*input, app.keys()).description == app.appUi().strings().text("help.trackControl.input"));
	const Rml::Element* basics = project->QuerySelector(".inspector [section=basics]");
	REQUIRE(basics != nullptr);
	CHECK(ui::helpFor(*basics, app.keys()).description == app.appUi().strings().text("help.inspector.basics"));

	// One of the inspector's pop-up menus, whose help text is on the <menu> itself.
	const Rml::Element* sendMenu = project->GetElementById("inspector-send-menu");
	REQUIRE(sendMenu != nullptr);
	const std::string sendMenuId = "help.inspector.sendMenu";
	CHECK(ui::helpFor(*sendMenu, app.keys()).description == app.appUi().strings().text(sendMenuId));
	CHECK(ui::helpFor(*sendMenu, app.keys()).description != sendMenuId);

	// The mixer's strips, in a mixer window: the sections and their buttons.
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId mixerWindow = app.appUi().mixerWindow(1);
	REQUIRE(app.waitUntil(
		[&app, mixerWindow]
		{
			const Json found = app.ui().dom(mixerWindow, ".mixer-channel", 0).at("elements");
			return !found.empty() && found[0].at("visible") == true;
		}));
	Rml::ElementDocument* mixerDoc = app.shell().find(mixerWindow)->context().GetDocument(0);
	REQUIRE(mixerDoc != nullptr);
	const Rml::Element* stripMute = mixerDoc->QuerySelector(".mixer-channel [control=mute]");
	REQUIRE(stripMute != nullptr);
	CHECK(ui::helpFor(*stripMute, app.keys()).description == app.appUi().strings().text("help.trackControl.mute"));
	Rml::ElementList sections;
	mixerDoc->QuerySelectorAll(sections, ".mixer-channel .mixer-section");
	REQUIRE(!sections.empty());
	for (const Rml::Element* section : sections)
	{
		const auto name = section->GetAttribute<Rml::String>("section", "");
		INFO(name);
		const std::string id = "help.mixer." + name;
		const ui::Help help = ui::helpFor(*section, app.keys());
		CHECK(help.description == app.appUi().strings().text(id));
		CHECK(help.description != id); // an unknown id returns the id itself
	}
	const Rml::Element* fader = mixerDoc->QuerySelector(".mixer-channel fader");
	REQUIRE(fader != nullptr);
	CHECK(ui::helpFor(*fader, app.keys()).description == app.appUi().strings().text("help.mixer.faderKnob"));
}

TEST_CASE("the editors' C++-built toolbars and menus have help texts", "[ui]")
{
	test::UiApp app({1024, 640});
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}}).at("part").at("id");
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	Rml::ElementDocument* editor = app.shell().find(app.appUi().editorWindowId())->context().GetDocument(0);
	REQUIRE(editor != nullptr);

	// The toolbar's sections: each says what its controls do, and the toolbar itself does too.
	const Rml::Element* toolbar = editor->QuerySelector(".key-editor-toolbar");
	REQUIRE(toolbar != nullptr);
	CHECK(ui::helpFor(*toolbar, app.keys()).description == app.appUi().strings().text("help.keyEditor.toolbar"));
	Rml::ElementList sections;
	editor->QuerySelectorAll(sections, ".key-editor-toolbar .toolbar-section");
	REQUIRE(!sections.empty());
	for (const Rml::Element* section : sections)
	{
		const auto name = section->GetAttribute<Rml::String>("section", "");
		INFO(name);
		const std::string id = "help.keyEditor." + name;
		const ui::Help help = ui::helpFor(*section, app.keys());
		CHECK(help.description == app.appUi().strings().text(id));
		CHECK(help.description != id); // an unknown id returns the id itself
	}
	// A button that runs a command shows the command's description; the rest of a section's buttons take its text.
	const Rml::Element* snap = editor->QuerySelector(".key-editor-toolbar [setting=snap]");
	REQUIRE(snap != nullptr);
	const ui::Help snapHelp = ui::helpFor(*snap, app.keys());
	CHECK(snapHelp.command == "edit.snap");
	CHECK(snapHelp.description == app.keys().description("edit.snap"));
	const Rml::Element* soloEditor = editor->QuerySelector(".key-editor-toolbar [setting=soloEditor]");
	REQUIRE(soloEditor != nullptr);
	CHECK(ui::helpFor(*soloEditor, app.keys()).description == app.appUi().strings().text("help.keyEditor.soloEditor"));
	Rml::ElementList menus;
	editor->GetElementsByTagName(menus, "menu");
	const Rml::Element* noteMenu = nullptr;
	for (const Rml::Element* menu : menus)
		if (menu->GetId().rfind("key-note-menu", 0) == 0)
			noteMenu = menu;
	REQUIRE(noteMenu != nullptr);
	CHECK(ui::helpFor(*noteMenu, app.keys()).description == app.appUi().strings().text("help.keyEditor.menu"));

	// One of the MIDI editor's pop-up menus, whose help text is on the <menu> itself.
	const Rml::Element* editingModeMenu = editor->GetElementById("editor-editing-mode-menu");
	REQUIRE(editingModeMenu != nullptr);
	const std::string menuId = "help.midiEditor.menu";
	CHECK(ui::helpFor(*editingModeMenu, app.keys()).description == app.appUi().strings().text(menuId));
	CHECK(ui::helpFor(*editingModeMenu, app.keys()).description != menuId); // an unknown id returns the id itself
}

namespace
{
	// The interactive elements of a document: what a user can point at to do something.
	constexpr const char* g_interactive =
		"button, menuitem, input, select, valuefield, slider, tab, colorpicker, fader, [onclick], [ondblclick]";

	std::vector<std::filesystem::path> documents()
	{
		std::vector<std::filesystem::path> files;
		for (const auto& entry :
			std::filesystem::directory_iterator(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "ui"))
			if (entry.path().extension() == ".rml")
				files.push_back(entry.path());
		std::sort(files.begin(), files.end());
		return files;
	}
}

TEST_CASE("every interactive element of every UI document has a help text", "[ui]")
{
	test::UiApp app({1200, 800});
	// Each document as its file has it, in a window of its own that the app doesn't fill: what C++ adds to the
	// project window's document later, such as the panels' controls, brings its own help.
	ui::WindowSpec spec;
	spec.hidden = true;
	const ui::WindowId window = app.shell().open(spec).id();
	Rml::Context& context = app.shell().find(window)->context();
	const std::vector<std::filesystem::path> files = documents();
	REQUIRE(files.size() > 100);
	std::vector<std::string> missing;
	size_t controls = 0;
	for (const std::filesystem::path& file : files)
	{
		INFO(file.filename().u8string());
		// A file without <rml> is a fragment that C++ fills into another document, as AppUi::transportControls
		// does: into a body, where it is localized, like there.
		const std::string text = test::readText(file);
		Rml::ElementDocument* document = nullptr;
		if (text.find("<rml") == std::string::npos)
		{
			document = context.LoadDocumentFromMemory("<rml><body/></rml>");
			REQUIRE(document != nullptr);
			document->SetInnerRML(text);
			ui::localize(*document, app.appUi().strings());
		}
		else
		{
			document = context.LoadDocument(file.generic_u8string());
		}
		REQUIRE(document != nullptr);
		Rml::ElementList found;
		document->QuerySelectorAll(found, g_interactive);
		controls += found.size();
		for (const Rml::Element* control : found)
		{
			const ui::Help help = ui::helpFor(*control, app.keys());
			if (help.description.empty())
				missing.push_back(file.filename().u8string() + ": " + control->GetTagName() + "#" + control->GetId() +
					" " + help.name);
			else if (!help.command.empty() && app.keys().description(help.command).empty())
				missing.push_back(file.filename().u8string() + ": " + help.command + " has no description");
		}
		document->Close();
	}
	app.shell().close(window);
	CHECK(controls > 1500);
	CHECK(missing == std::vector<std::string>{});
}

TEST_CASE("the dialogs' controls describe themselves instead of sharing their dialog's help", "[ui]")
{
	test::UiApp app({1200, 800});
	ui::WindowSpec spec;
	spec.hidden = true;
	const ui::WindowId window = app.shell().open(spec).id();
	Rml::Context& context = app.shell().find(window)->context();
	// The dialogs whose controls have help texts of their own; the other dialogs follow the same way.
	const std::vector<std::string> dialogs = {
		"add-rack-instrument.rml",
		"add-workspace.rml",
		"backup-progress.rml",
		"bounce-extension.rml",
		"bounce-selection.rml",
		"calculate-tempo.rml",
		"cleanup.rml",
		"confirm.rml",
		"controller-lane-preset.rml",
		"delete-template.rml",
		"discard-changes.rml",
		"empty-trash.rml",
		"follow-chord-track.rml",
		"freeze-options.rml",
		"insert-preset.rml",
		"insert-signature.rml",
		"insert-tempo.rml",
		"link-group-automation.rml",
		"load-warnings.rml",
		"lock-record.rml",
		"map-to-chord-track.rml",
		"musical-scales.rml",
		"plugin-failed.rml",
		"prepare-archive.rml",
		"project-error.rml",
		"quick-control-preset.rml",
		"remove-clips.rml",
		"remove-tracks.rml",
		"rename-version.rml",
		"render-progress.rml",
		"replace-file.rml",
		"revert-files.rml",
		"sample-editor-shared-copy.rml",
		"save-template.rml",
		"setup-preset.rml",
		"statistics.rml",
		"unfreeze-options.rml",
		"visibility-configuration.rml",
		"zoom-preset.rml",
	};
	std::vector<std::string> problems;
	size_t controls = 0;
	for (const std::string& name : dialogs)
	{
		INFO(name);
		const std::filesystem::path file = std::filesystem::path(GNUBASE_RESOURCES_DIR) / "ui" / name;
		Rml::ElementDocument* document = context.LoadDocument(file.generic_u8string());
		REQUIRE(document != nullptr);
		const auto dialogHelp = document->GetAttribute<Rml::String>("help", "");
		REQUIRE(!dialogHelp.empty());
		Rml::ElementList found;
		document->QuerySelectorAll(found, g_interactive);
		CHECK(!found.empty());
		for (const Rml::Element* control : found)
		{
			++controls;
			const ui::Help help = ui::helpFor(*control, app.keys());
			const std::string where = name + ": " + control->GetTagName() + "#" + control->GetId();
			if (help.description.empty() || help.description == dialogHelp)
				problems.push_back(where + " uses its dialog's help");
			if (help.name.empty())
				problems.push_back(where + " has no name");
		}
		document->Close();
	}
	app.shell().close(window);
	CHECK(controls > 90);
	CHECK(problems == std::vector<std::string>{});
}

TEST_CASE("every docs link of a help text names a page of the docs", "[unit]")
{
	const std::regex link(R"re(help-link="([^"]+)")re");
	const std::filesystem::path docs = std::filesystem::path(GNUBASE_RESOURCES_DIR).parent_path() / "docs" / "features";
	size_t found = 0;
	for (const std::filesystem::path& file : documents())
	{
		const std::string text = test::readText(file);
		for (auto it = std::sregex_iterator(text.begin(), text.end(), link); it != std::sregex_iterator();
			++it, ++found)
		{
			INFO(file.filename().u8string() << ": " << (*it)[1].str());
			CHECK(std::filesystem::exists(docs / (*it)[1].str()));
		}
	}
	CHECK(found > 20);
}

TEST_CASE("an item that passes parameters is described by the help around it, not by its command", "[ui]")
{
	test::UiApp app({1200, 800});
	openHelp(app);
	app.ui().click(
		std::nullopt, {"#menu-bar button[menu=transport-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	hover(app, "#audio-record-mode-submenu");
	hover(app, "#audio-record-mode-keep-history");
	CHECK(textOf(app, ".help-panel .help-name") == "Keep History");
	CHECK(textOf(app, ".help-panel .help-description") == app.appUi().strings().text("help.audioRecordMode"));
	// Its command is still the one whose keys are shown.
	CHECK(shown(app, ".help-panel .help-command"));
}
