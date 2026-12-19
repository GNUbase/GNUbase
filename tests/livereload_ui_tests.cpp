// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of live reload (ui/livereload.h) in the app: what AppUi fills outside the docking system's panels, the
// transport bar and the event display of the project window, the mixer, editor and transport panel windows and the
// time display, is filled again in the documents that live reload loads again.
#include "uiapp.h"

#include "engine/time/tempomap.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/livereload.h"
#include "ui/transport.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	// A copy of the resources, whose files the test can change.
	struct Resources
	{
		Resources()
		{
			std::filesystem::copy(GNUBASE_RESOURCES_DIR, folder.path(), std::filesystem::copy_options::recursive);
		}

		// Loads the document of a file again, as live reload does once the file changed.
		void touch(test::UiApp& app, const std::string& file) const
		{
			const std::filesystem::path path = folder.path() / "ui" / file;
			std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) + std::chrono::seconds(3));
			CHECK(ui::reloadChangedDocuments(app.appUi().rmlui().files(), app.shell()) >= 1);
			app.shell().step(std::chrono::milliseconds(0));
		}

		test::TempDir folder;
	};
}

TEST_CASE("live reload fills the project window's transport bar, event display and track list again", "[ui]")
{
	const Resources resources;
	test::UiApp app({1000, 700}, resources.folder.path());
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}, {"name", "Before"}});
	const size_t bar = elements(app, "#transport-bar button").size();
	const size_t display = elements(app, "#event-display .event-area").size();
	REQUIRE(bar > 0);
	REQUIRE(display == 1);
	REQUIRE(app.waitUntil([&app] { return elements(app, ".track-list listitem").size() == 1; }));

	for (int round = 0; round < 2; ++round)
	{
		INFO("reload " << round);
		resources.touch(app, "project.rml");
		// The new document has its transport bar and its event display, filled as the first one was.
		CHECK(app.appUi().transportBar() != nullptr);
		CHECK(elements(app, "#transport-bar button").size() == bar);
		CHECK(elements(app, "#event-display .event-area").size() == display);
		REQUIRE(app.waitUntil(
			[&app, round] { return elements(app, ".track-list listitem").size() == 1 + static_cast<size_t>(round); }));
		// The display reads the project again and follows what changes in it.
		app.call("track.add", {{"type", "audio"}, {"name", "After"}});
		REQUIRE(app.waitUntil(
			[&app, round] { return elements(app, ".track-list listitem").size() == 2 + static_cast<size_t>(round); }));
	}
	CHECK(elements(app, "#event-display .event-area").size() == display);
}

TEST_CASE("live reload fills the transport panel, the time display, the mixer and the editor windows again", "[ui]")
{
	const Resources resources;
	test::UiApp app({1200, 700}, resources.folder.path());
	app.appUi().showProject();
	app.call("track.add", {{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t track = app.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const uint64_t part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	app.keys().run("window.transportPanel", Json::object(), app.main(), nullptr);
	app.keys().run("window.timeDisplay", Json::object(), app.main(), nullptr);
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr && app.appUi().editorWindow() != nullptr; }));
	REQUIRE(app.appUi().transportPanel() != nullptr);
	REQUIRE(app.appUi().timeDisplay() != nullptr);
	const ui::WindowId panel = app.appUi().transportPanel()->id();
	const ui::WindowId timeDisplay = app.appUi().timeDisplay()->id();
	const ui::WindowId mixer = app.appUi().mixerWindow(1);
	const ui::WindowId editor = app.appUi().editorWindowId();
	const auto counts = [&app, panel, timeDisplay, mixer, editor]
	{
		return std::vector<size_t>{elements(app, "#transport button", panel).size(),
			elements(app, "#time-display", timeDisplay).size(), elements(app, "#mixer .mixer-channel", mixer).size(),
			elements(app, "#midi-editor *", editor).size()};
	};
	REQUIRE(app.waitUntil([&counts] { return counts()[2] >= 3 && counts()[3] > 1; }));
	const std::vector<size_t> before = counts();
	for (const size_t count : before)
		REQUIRE(count > 0);

	const auto timeText = [&app, timeDisplay]
	{
		const Json found = elements(app, "#time-display", timeDisplay);
		return found.empty() ? std::string() : found.at(0).value("text", std::string());
	};
	REQUIRE(!timeText().empty());
	int64_t position = 0;
	for (const char* file : {"transport-panel.rml", "time-display.rml", "mixer.rml", "editor.rml"})
	{
		INFO(file);
		resources.touch(app, file);
		REQUIRE(app.waitUntil([&counts, &before] { return counts() == before; }));
		// The controls belong to the new documents: they still work. The time display follows the cursor.
		CHECK(app.appUi().mixer(1) != nullptr);
		CHECK(app.appUi().editorWindow() != nullptr);
		CHECK(app.appUi().transportPanel() != nullptr);
		CHECK(app.appUi().timeDisplay() != nullptr);
		const std::string shown = timeText();
		position += 2 * time::g_ticksPerQuarter;
		app.call("transport.locate", {{"position", position}});
		CHECK(app.waitUntil([&timeText, &shown] { return timeText() != shown; }));
	}
	// The editor window's menu bar is made again: its Edit menu opens and lists its commands.
	const auto shownIn = [&app, editor](const std::string& selector)
	{
		const Json found = elements(app, selector, editor);
		return !found.empty() && found.at(0).value("visible", false);
	};
	const std::string item = "menuitem[command=\"edit.mute\"]";
	REQUIRE(!shownIn(item));
	// The menu bar is hidden where the title bar shows the menu (#2092): show it.
	if (!elements(app, "#menu-bar.hidden", editor).empty())
		app.keys().run("window.menuBar", Json::object(), *app.shell().find(editor), nullptr);
	REQUIRE(app.waitUntil([&shownIn] { return shownIn("#menu-bar button[menu=edit-menu]"); }));
	app.ui().click(editor, {"#menu-bar button[menu=edit-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.waitUntil([&shownIn, &item] { return shownIn(item); }));
	// The project window's own panels stay as they were.
	CHECK(counts() == before);
}
