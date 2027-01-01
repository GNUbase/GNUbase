// SPDX-License-Identifier: GPL-3.0-or-later
// The video player window and the video entries in the menus (#198, reference manual pp. 166, 1533-1534), driven
// through the app's automation API: Studio > Video Player (window.videoPlayer) opens the window, which shows the
// timecode of the frame that plays at the project cursor (video.frameAt), and whose context menu sets the window's
// size and aspect ratio mode in the video settings (video.set). Decoding the pictures needs a codec library Kuhbeat
// doesn't have yet, so the frame area says that the picture can't be shown yet. docs/features/video.md describes it.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/moviefiles.h"
#include "testutils/pseudoaudit.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/pseudolocale.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::optional<ui::WindowId>& window, const std::string& selector)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	bool checked(test::UiApp& app, const std::optional<ui::WindowId>& window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found[0].value("attributes", Json::object()).contains("checked");
	}

	void click(test::UiApp& app, const std::optional<ui::WindowId>& window, const std::string& selector)
	{
		INFO(selector);
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Right-clicks the frame area until the video player window's context menu shows.
	void openVideoMenu(test::UiApp& app, ui::WindowId window)
	{
		app.ui().click(window, {"#video-area", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json found = elements(app, window, "#video-menu menuitem[command='video.playerSizeDouble']");
				return found.size() == 1 && found[0].at("visible") == true;
			}));
	}

	void chooseVideoMenuItem(test::UiApp& app, ui::WindowId window, const std::string& selector)
	{
		openVideoMenu(app, window);
		click(app, window, selector);
	}

	void chooseAspect(test::UiApp& app, ui::WindowId window, const std::string& aspect)
	{
		openVideoMenu(app, window);
		app.ui().move(window, {"#video-aspect-submenu", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		const std::string item = "#video-menu menuitem[parameters*='" + aspect + "']";
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json found = elements(app, window, item);
				return found.size() == 1 && found[0].at("visible") == true;
			}));
		click(app, window, item);
	}
}

TEST_CASE("Studio > Video Player opens the window, which shows the frame at the cursor and whose context menu sets "
		  "the video settings (#198)",
	"[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();

	// The Studio and Transport menus have the video entries (reference manual pp. 1533-1534), and F8 opens the
	// window (p. 1562).
	CHECK(elements(app, std::nullopt, "#studio-menu menuitem[command='window.videoPlayer']").size() == 1);
	CHECK(elements(app, std::nullopt, "#transport-menu menuitem[parameters*='videoFollowsEditing']").size() == 1);
	CHECK(app.keys().keysFor("window.videoPlayer") == std::vector<std::string>{"F8"});

	// Video Follows Editing shows its check mark while it is on.
	CHECK(!checked(app, std::nullopt, "#video-follows-editing"));
	app.call("transport.toggle", {{"setting", "videoFollowsEditing"}});
	REQUIRE(app.waitUntil([&] { return checked(app, std::nullopt, "#video-follows-editing"); }));
	app.call("transport.toggle", {{"setting", "videoFollowsEditing"}});
	REQUIRE(app.waitUntil([&] { return !checked(app, std::nullopt, "#video-follows-editing"); }));

	// A video track with an event of a 4 s, 25 fps movie at the start.
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const uint64_t media = app.call("media.add", {{"path", avi.u8string()}}).at("media").at("id").get<uint64_t>();
	const uint64_t track =
		app.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	app.call("videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}});

	// window.videoPlayer opens the window; run again, it closes it. The frame area says that the picture can't be
	// shown yet.
	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().videoPlayerWindow();
	CHECK(elements(app, window, "#video-area").size() == 1);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-picture-missing");
			return found.size() == 1 && found[0].value("text", std::string()) == "Kuhbeat can't show the picture yet";
		}));
	CHECK(elements(app, window, "#video-picture-missing")[0].at("visible") == true);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#video-timecode").size() == 1; }));

	// The timecode of the frame at the cursor: at 48000 samples (1 s at 48 kHz) the movie is at frame 25.
	app.call("transport.locate", {{"position", 48000}});
	const std::string timecode = "00:00:01:00";
	const auto timecodeShows = [&](const std::string& text)
	{
		const Json found = elements(app, window, "#video-timecode");
		return found.size() == 1 && found[0].value("text", std::string()) == text;
	};
	REQUIRE(app.waitUntil([&] { return timecodeShows(timecode); }));
	// With Show Timecode off by default, the timecode stays hidden.
	CHECK(elements(app, window, "#video-timecode")[0].at("visible") == false);
	// Switched on in the top left, it is visible there.
	app.call("video.set", {{"showTimecode", true}, {"timecodePosition", "topLeft"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-timecode");
			if (found.size() != 1 || found[0].at("visible") != true)
				return false;
			const Json classes = found[0].value("classes", Json::array());
			const Json area = elements(app, window, "#video-area").at(0).at("box");
			const Json box = found[0].at("box");
			return std::find(classes.begin(), classes.end(), "topLeft") != classes.end() &&
				box.at("x").get<double>() - area.at("x").get<double>() < area.at("width").get<double>() / 2.0 &&
				box.at("y").get<double>() - area.at("y").get<double>() < area.at("height").get<double>() / 2.0;
		}));
	CHECK(timecodeShows(timecode));

	// Muting the video track stops the frame showing; unmuting brings it back.
	app.call("track.set", {{"track", track}, {"mute", true}});
	REQUIRE(app.waitUntil([&] { return timecodeShows("No video plays at the project cursor"); }));
	app.call("track.set", {{"track", track}, {"mute", false}});
	REQUIRE(app.waitUntil([&] { return timecodeShows(timecode); }));

	// The context menu shows the size and aspect ratio that are set: the size items are commands of their own so
	// that choosing the size that is set resizes the window as well, and Aspect Ratio is a submenu of video.set.
	CHECK(elements(app, window, "#video-menu menuitem[command='video.set']").size() == 3);
	CHECK(elements(app, window, "#video-menu menuitem[command='video.playerSizeDouble']").size() == 1);
	CHECK(elements(app, window, "#video-menu menuitem[parameters*='fullscreen']").empty());
	openVideoMenu(app, window);
	REQUIRE(app.waitUntil(
		[&]
		{
			return checked(app, window, "#video-menu menuitem[command='video.playerSizeActual']") &&
				checked(app, window, "#video-menu menuitem[parameters*='internal']");
		}));
	click(app, window, "#video-menu menuitem[command='video.playerSizeDouble']");
	REQUIRE(app.waitUntil([&] { return app.call("video.get").at("playerSize") == "double"; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return checked(app, window, "#video-menu menuitem[command='video.playerSizeDouble']") &&
				!checked(app, window, "#video-menu menuitem[command='video.playerSizeActual']");
		}));
	chooseAspect(app, window, "external");
	REQUIRE(app.waitUntil([&] { return app.call("video.get").at("playerAspect") == "external"; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return checked(app, window, "#video-menu menuitem[parameters*='external']") &&
				!checked(app, window, "#video-menu menuitem[parameters*='internal']");
		}));

	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	CHECK(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) == nullptr; }));
}

TEST_CASE("the video player window resizes to the chosen size, keeps it when the aspect ratio changes, resizes again "
		  "when the same size is chosen, and keeps a dragged size when reopened (#198)",
	"[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const uint64_t media = app.call("media.add", {{"path", avi.u8string()}}).at("media").at("id").get<uint64_t>();
	const uint64_t track =
		app.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	app.call("videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}});

	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().videoPlayerWindow();
	// Actual Size is the movie's own size, 320 x 240.
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(window).size() == ui::Size{320, 240}; }));
	// Double Size doubles it to 640 x 480.
	chooseVideoMenuItem(app, window, "#video-menu menuitem[command='video.playerSizeDouble']");
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("video.get").at("playerSize") == "double" &&
				app.shell().bounds(window).size() == ui::Size{640, 480};
		}));
	// Choosing an aspect ratio doesn't resize the window.
	chooseAspect(app, window, "external");
	REQUIRE(app.waitUntil([&] { return app.call("video.get").at("playerAspect") == "external"; }));
	CHECK(app.shell().bounds(window).size() == ui::Size{640, 480});
	// After the user drags the border, choosing the same size again resizes the window.
	app.shell().setBounds(window, {120, 90, 500, 300});
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(window).size() == ui::Size{500, 300}; }));
	chooseVideoMenuItem(app, window, "#video-menu menuitem[command='video.playerSizeDouble']");
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(window).size() == ui::Size{640, 480}; }));
	// A dragged size is kept when the window closes and opens again.
	app.shell().setBounds(window, {120, 90, 500, 300});
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(window).size() == ui::Size{500, 300}; }));
	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) == nullptr; }));
	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) != nullptr; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.shell().bounds(app.appUi().videoPlayerWindow()).size() == ui::Size{500, 300});
}

TEST_CASE("choosing a video player size restores a maximized window and applies the size (#198)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const uint64_t media = app.call("media.add", {{"path", avi.u8string()}}).at("media").at("id").get<uint64_t>();
	const uint64_t track =
		app.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	app.call("videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}});
	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().videoPlayerWindow();
	REQUIRE(app.waitUntil([&] { return app.shell().bounds(window).size() == ui::Size{320, 240}; }));
	// A maximized window ignores new bounds until it is restored, so choosing a size restores it first.
	app.shell().setMaximized(window, true);
	if (!app.shell().maximized(window))
		SKIP("this window system cannot maximize windows");
	chooseVideoMenuItem(app, window, "#video-menu menuitem[command='video.playerSizeDouble']");
	REQUIRE(app.waitUntil(
		[&] { return !app.shell().maximized(window) && app.shell().bounds(window).size() == ui::Size{640, 480}; }));
}

TEST_CASE("undoing videoEvent.add shows the no-video text in the video player window (#198)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	app.call("video.set", {{"showTimecode", true}, {"timecodePosition", "topRight"}});
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const uint64_t media = app.call("media.add", {{"path", avi.u8string()}}).at("media").at("id").get<uint64_t>();
	const uint64_t track =
		app.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	app.call("videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}});
	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().videoPlayerWindow();
	app.call("transport.locate", {{"position", 48000}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-timecode");
			return found.size() == 1 && found[0].value("text", std::string()) == "00:00:01:00";
		}));
	// Undo of videoEvent.add announces history.changed, not videoEvent.removed; the window follows it.
	app.call("history.undo");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-timecode");
			return found.size() == 1 && found[0].value("text", std::string()) == "No video plays at the project cursor";
		}));
}

TEST_CASE("the video player window and its menu have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1000, 700}, true);
	app.appUi().showProject();
	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().videoPlayerWindow();
	const auto translated = [&](const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		REQUIRE(found.size() == 1);
		INFO(found[0].dump());
		CHECK(test::translatedTree(found[0]));
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-picture-missing");
			return found.size() == 1 &&
				found[0].value("text", std::string()) == ui::pseudoLocalize("Kuhbeat can't show the picture yet");
		}));
	translated("#video-area");
	const ui::Window* opened = app.shell().find(window);
	REQUIRE(opened != nullptr);
	CHECK(opened->title().find(ui::pseudoLocalize("Video Player")) != std::string::npos);
	openVideoMenu(app, window);
	app.ui().move(window, {"#video-aspect-submenu", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-menu menuitem[parameters*='external']");
			return found.size() == 1 && found[0].at("visible") == true;
		}));
	translated("#video-menu");
}

TEST_CASE("a video track's controls in the track list set its mute, lock, thumbnails and frame numbers (#198)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const uint64_t track =
		app.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const std::string row = "#track-list listitem[value=\"" + std::to_string(track) + "\"]";
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, row).size() == 1; }));

	// The defaults: mute, lock, Show Thumbnails (checked) and Show Frame Numbers (unchecked).
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, std::nullopt, row + " button[control=mute]").size() == 1 &&
				elements(app, std::nullopt, row + " button[control=lock]").size() == 1 &&
				elements(app, std::nullopt, row + " button[control=showThumbnails]").size() == 1 &&
				elements(app, std::nullopt, row + " button[control=showFrameNumbers]").size() == 1;
		}));
	const auto checked = [&](const std::string& control)
	{
		const Json found = elements(app, std::nullopt, row + " button[control=" + control + "]");
		if (found.size() != 1)
			return false;
		const Json classes = found[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "checked") != classes.end();
	};
	REQUIRE(app.waitUntil([&] { return checked("showThumbnails"); }));
	CHECK(!checked("showFrameNumbers"));

	click(app, std::nullopt, row + " button[control=showThumbnails]");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").at(0).at("showThumbnails") == false; }));
	click(app, std::nullopt, row + " button[control=showFrameNumbers]");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").at(0).at("showFrameNumbers") == true; }));
	click(app, std::nullopt, row + " button[control=lock]");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").at(0).at("lock") == true; }));
	click(app, std::nullopt, row + " button[control=mute]");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").at(0).at("mute") == true; }));
	CHECK(app.call("project.get").at("tracks").at(0).at("type") == "video");
}

TEST_CASE("the Add Track dialog's Video page adds a named video track (#198)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	click(app, std::nullopt, "#add-track");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#add-track-dialog").size() == 1; }));
	click(app, std::nullopt, "#type-video");
	REQUIRE(app.waitUntil(
		[&] { return elements(app, std::nullopt, "#track-types").at(0).at("attributes").at("value") == "video"; }));
	REQUIRE(elements(app, std::nullopt, "#track-name").size() == 1);
	click(app, std::nullopt, "#track-name");
	app.ui().text(std::nullopt, "Film");
	click(app, std::nullopt, "#add-track-confirm");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#add-track-dialog").empty(); }));
	const Json tracks = app.call("project.get").at("tracks");
	REQUIRE(tracks.size() == 1);
	CHECK(tracks.at(0).at("type") == "video");
	CHECK(tracks.at(0).at("name") == "Film");
}

TEST_CASE("File > Export > Video replaces the audio in a video event's file (#198)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const auto movie = dir.path() / "clip.mp4";
	test::writeBytes(movie, test::makeH264Mp4(320, 240, 1000, 40, 50)); // 25 fps, 2 s
	const uint64_t media = app.call("media.add", {{"path", movie.u8string()}}).at("media").at("id").get<uint64_t>();
	const uint64_t track =
		app.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const uint64_t event =
		app.call("videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}, {"end", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	CHECK(elements(app, std::nullopt, "#file-menu menuitem[command='file.exportVideo']").size() == 1);

	app.keys().run("file.exportVideo", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#export-video-dialog").size() == 1; }));
	REQUIRE(app.waitUntil(
		[&] { return elements(app, std::nullopt, "#export-video-event-" + std::to_string(event)).size() == 1; }));
	const Json files = elements(app, std::nullopt, "#export-video-files div");
	REQUIRE(files.size() == 1);
	CHECK(files[0].value("text", std::string()) == "clip.mp4");

	const std::string out = (dir.path() / "out").u8string();
	click(app, std::nullopt, "#export-video-folder");
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, out);
	click(app, std::nullopt, "#export-video-suffix");
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, " - mixed");
	click(app, std::nullopt, "#export-video-dialog .dialog-titlebar");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json listed = elements(app, std::nullopt, "#export-video-files div");
			return listed.size() == 1 && listed[0].value("text", std::string()) == "clip - mixed.mp4";
		}));
	click(app, std::nullopt, "#export-video-replace");
	REQUIRE(app.waitUntil([&]
		{ return std::filesystem::is_regular_file(std::filesystem::u8path(out) / "clip - mixed.mp4"); },
		std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#export-video-dialog").empty(); }));
}
