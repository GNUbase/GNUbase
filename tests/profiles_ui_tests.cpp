// SPDX-License-Identifier: GPL-3.0-or-later
// The Profile Manager in the app (#163, docs/features/profiles.md), driven with ui::Automation as MCP's UI tools drive
// it, on the user settings in UiApp's temporary folder.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// The profiles the dialog lists, with a * for the active one.
	std::vector<std::string> listed(test::UiApp& app)
	{
		std::vector<std::string> result;
		for (const Json& item : elements(app, "#profiles-list listitem"))
		{
			const auto classes = item.value("classes", Json::array());
			const bool active = std::find(classes.begin(), classes.end(), "active") != classes.end();
			result.push_back(item.at("attributes").at("profile").get<std::string>() + (active ? "*" : ""));
		}
		return result;
	}

	void typeName(test::UiApp& app, const std::string& name)
	{
		click(app, "#profile-name");
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, name);
	}
}

TEST_CASE("the Profile Manager adds, duplicates, renames, deletes and activates profiles", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	// Edit > Profile Manager
	click(app, "#menu-bar button[menu=edit-menu]");
	click(app, "#edit-menu menuitem[command=window.profiles]");
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default*"}; }));

	typeName(app, "Studio");
	click(app, "#profile-new");
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default*", "Studio"}; }));
	typeName(app, "Laptop");
	click(app, "#profile-duplicate"); // of Studio, which New selected
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default*", "Laptop", "Studio"}; }));
	typeName(app, "Travel");
	click(app, "#profile-rename"); // Laptop, which Duplicate selected
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default*", "Studio", "Travel"}; }));
	click(app, "#profile-delete");
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default*", "Studio"}; }));

	// A name that is taken says why.
	typeName(app, "Studio");
	click(app, "#profile-new");
	REQUIRE(app.waitUntil(
		[&app]
		{
			return elements(app, "#profile-message").at(0).value("text", "").find("there is a profile") !=
				std::string::npos;
		}));

	// Activate Profile waits for the next start, and says so.
	click(app, "#profiles-list listitem[profile=Studio]");
	click(app, "#profile-activate");
	REQUIRE(app.waitUntil([&app] { return app.call("profile.list").at("next") == "Studio"; }));
	REQUIRE(app.waitUntil(
		[&app]
		{
			return elements(app, "#profile-message").at(0).value("text", "").find("Studio becomes active") !=
				std::string::npos;
		}));
	CHECK(listed(app) == std::vector<std::string>{"Default*", "Studio"});
	click(app, "#profile-close");
}

TEST_CASE("the Profile Manager exports and imports profiles through the file dialogs", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	app.keys().run("window.profiles", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default*"}; }));
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "Default.json";
	// Answers the file dialog with the file, as the user would; the dialog's title says which it is.
	const auto answer = [&app, &file](const std::string& title)
	{
		REQUIRE(app.waitUntil([&app] { return !app.shell().fileDialogs().empty(); }));
		const auto dialogs = app.shell().fileDialogs();
		CHECK(dialogs.begin()->second.title == title);
		app.shell().answerFileDialog(dialogs.begin()->first, {file});
	};

	// Export saves the selected profile in the file chosen.
	click(app, "#profiles-list listitem[profile=Default]");
	click(app, "#profile-export");
	answer("Export Profile");
	REQUIRE(app.waitUntil([&file] { return std::filesystem::exists(file); }));

	// Import adds the profile under the name the file has, here after the profile was renamed.
	typeName(app, "Home");
	click(app, "#profile-rename");
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Home*"}; }));
	click(app, "#profile-import");
	answer("Import Profile");
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default", "Home*"}; }));
	click(app, "#profile-close");
}

TEST_CASE("the Profile Manager opens after the start when a profile switch couldn't be finished or undone", "[ui]")
{
	test::UiApp app({1000, 700});
	// What a switch whose files couldn't be put back keeps (docs/features/profiles.md).
	std::filesystem::create_directories(app.engine().settingsDirectory() / "profile-switch" / "active");
	app.appUi().showProject();
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json message = elements(app, "#profile-message");
			return !message.empty() && message.at(0).value("text", "").find("didn't finish") != std::string::npos;
		}));
	click(app, "#profile-close");
}

TEST_CASE("the Profile Manager has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1000, 700}, true);
	app.appUi().showProject();
	click(app, "#menu-bar button[menu=edit-menu]");
	click(app, "#edit-menu menuitem[command=window.profiles]");
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default*"}; }));
	typeName(app, "Studio");
	click(app, "#profile-new");
	REQUIRE(app.waitUntil([&app] { return listed(app) == std::vector<std::string>{"Default*", "Studio"}; }));
	const auto audit = [&app]
	{
		const Json elements = app.ui().dom(std::nullopt, "#profiles-dialog", 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements[0].dump());
		CHECK(test::translatedTree(elements[0]));
	};
	audit();

	// A taken name's error is the engine's text, marked as user data.
	typeName(app, "Studio");
	click(app, "#profile-new");
	REQUIRE(app.waitUntil(
		[&app] { return !elements(app, "#profile-message").at(0).value("text", std::string()).empty(); }));
	audit();

	// Activate Profile names the profile in a translated message.
	click(app, "#profiles-list listitem[profile=Studio]");
	click(app, "#profile-activate");
	REQUIRE(app.waitUntil([&app] { return app.call("profile.list").at("next") == "Studio"; }));
	REQUIRE(app.waitUntil(
		[&app]
		{
			return elements(app, "#profile-message").at(0).value("text", std::string()).find("Studio") !=
				std::string::npos;
		}));
	audit();

	// Export and Import open native file dialogs with translated titles and filter names.
	click(app, "#profiles-list listitem[profile=Default]");
	const auto checkDialog = [&app](const std::string& button)
	{
		click(app, button);
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		const auto dialog = app.shell().fileDialogs().begin()->second;
		CHECK(test::translated(dialog.title));
		for (const auto& filter : dialog.filters)
		{
			INFO(filter.name);
			CHECK(test::translated(filter.name));
		}
		REQUIRE(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {}));
		app.shell().step(std::chrono::milliseconds(0));
	};
	checkDialog("#profile-export");
	checkDialog("#profile-import");
	click(app, "#profile-close");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#profiles-dialog").empty(); }));
}

TEST_CASE("the Profile Manager's unfinished switch message has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1000, 700}, true);
	std::filesystem::create_directories(app.engine().settingsDirectory() / "profile-switch" / "active");
	app.appUi().showProject();
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json message = elements(app, "#profile-message");
			return !message.empty() && message.at(0).value("text", std::string()).find("Default") != std::string::npos;
		}));
	const Json elements = app.ui().dom(std::nullopt, "#profiles-dialog", 32).at("elements");
	REQUIRE(elements.size() == 1);
	INFO(elements[0].dump());
	CHECK(test::translatedTree(elements[0]));
	click(app, "#profile-close");
}
