// SPDX-License-Identifier: GPL-3.0-or-later
// Context help (#1869, docs/features/context-help.md): the help panel tells what the element under the mouse does, with
// its key command, in the left zone or a window of its own. The tests move the mouse with ui::Automation, as MCP's
// ui_move does, and read the panel's DOM.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/helppanel.h"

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

	// Every element of the main window's documents that the selector matches.
	std::vector<Rml::Element*> inDocuments(test::UiApp& app, const std::string& selector)
	{
		std::vector<Rml::Element*> found;
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
		{
			Rml::ElementList list;
			context.GetDocument(i)->QuerySelectorAll(list, selector);
			found.insert(found.end(), list.begin(), list.end());
		}
		return found;
	}
}

TEST_CASE("the help panel shows what the control under the mouse does", "[ui]")
{
	test::UiApp app({1200, 800});
	openHelp(app);
	CHECK(app.appUi().docking().showing("help"));
	CHECK(shown(app, "#left-zone"));
	CHECK(!shown(app, ".help-panel .help-content"));

	// A toolbar button: its tooltip names it, and the section it is in says what it does.
	hover(app, "#toolbar button[tool=split]");
	REQUIRE(shown(app, ".help-panel .help-content"));
	CHECK(!shown(app, ".help-panel .help-empty"));
	CHECK(textOf(app, ".help-panel .help-name") == "Split");
	CHECK_THAT(textOf(app, ".help-panel .help-description"), ContainsSubstring("tool"));
	CHECK(!shown(app, ".help-panel .help-command"));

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
	app.ui().click(std::nullopt, {".help-panel .help-link", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(opened.size() == 1);
	CHECK_THAT(opened[0], ContainsSubstring("docs/features/"));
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

TEST_CASE("every interactive element of the project window's menus and toolbar has a help text", "[ui]")
{
	test::UiApp app({1200, 800});
	app.appUi().showProject();
	// The menus that project.rml declares, and the menu bar and toolbar. Menus that code makes later, such as the
	// docking system's tab menus, belong to the windows and panels that make them.
	const std::string document = test::readText(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "ui/project.rml");
	std::string selector = "#menu-bar button, #toolbar button, #toolbar input, #toolbar select, #toolbar valuefield";
	const std::regex menus(R"re(<menu id="([^"]+)")re");
	for (auto it = std::sregex_iterator(document.begin(), document.end(), menus); it != std::sregex_iterator(); ++it)
		selector += ", #" + (*it)[1].str() + " menuitem, #" + (*it)[1].str() + " button";
	const std::vector<Rml::Element*> controls = inDocuments(app, selector);
	REQUIRE(controls.size() > 300);
	std::vector<std::string> missing;
	for (const Rml::Element* control : controls)
	{
		const ui::Help help = ui::helpFor(*control, app.keys());
		if (help.description.empty())
			missing.push_back(control->GetTagName() + "#" + control->GetId() + " " + help.name);
		else if (!help.command.empty())
			CHECK(!app.keys().description(help.command).empty());
	}
	CHECK(missing == std::vector<std::string>{});
}
