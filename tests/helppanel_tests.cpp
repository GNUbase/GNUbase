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
	app.ui().click(std::nullopt, {"#menu-bar button[menu=window-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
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

	// In the Window menu, the way to it that the reference's Help menu would have.
	app.ui().click(std::nullopt, {"#menu-bar button[menu=window-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(shown(app, "menuitem[command='window.help']"));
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
