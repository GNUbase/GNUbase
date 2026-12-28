// SPDX-License-Identifier: GPL-3.0-or-later
// The video player window and the video entries in the menus (#198, reference manual pp. 166, 1533-1534), driven
// through the app's automation API: Studio > Video Player (window.videoPlayer) opens the window, which shows the
// timecode of the frame that plays at the project cursor (video.frameAt), and whose context menu sets the window's
// size and aspect ratio mode in the video settings (video.set). Decoding the pictures needs a codec library Kuhbeat
// doesn't have yet, so the frame area shows where the picture goes. docs/features/video.md describes the feature.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/moviefiles.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"
#include "ui/automation.h"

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

	void click(test::UiApp& app, const std::optional<ui::WindowId>& window, const std::string& selector)
	{
		INFO(selector);
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("Studio > Video Player opens the window, which shows the frame at the cursor and whose context menu sets "
		  "the video settings (#198)",
	"[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();

	// The Studio and Transport menus have the video entries (reference manual pp. 1533-1534).
	CHECK(elements(app, std::nullopt, "#studio-menu menuitem[command='window.videoPlayer']").size() == 1);
	CHECK(elements(app, std::nullopt, "#transport-menu menuitem[parameters*='videoFollowsEditing']").size() == 1);

	// A video track with an event of a 4 s, 25 fps movie at the start.
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const uint64_t media = app.call("media.add", {{"path", avi.u8string()}}).at("media").at("id").get<uint64_t>();
	const uint64_t track =
		app.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	app.call("videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}});

	// window.videoPlayer opens the window; run again, it closes it.
	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().videoPlayerWindow();
	CHECK(elements(app, window, "#video-area").size() == 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#video-timecode").size() == 1; }));

	// The timecode of the frame at the cursor: at 48000 samples (1 s at 48 kHz) the movie is at frame 25.
	app.call("transport.locate", {{"position", 48000}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-timecode");
			return found.size() == 1 && found[0].value("text", std::string()) == "00:00:01:00";
		}));

	// Muting the video track stops the frame showing; unmuting brings it back.
	app.call("track.set", {{"track", track}, {"mute", true}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-timecode");
			return found.size() == 1 && found[0].value("text", std::string()) == "No video plays at the project cursor";
		}));
	app.call("track.set", {{"track", track}, {"mute", false}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-timecode");
			return found.size() == 1 && found[0].value("text", std::string()) == "00:00:01:00";
		}));

	// The context menu sets the window's size and aspect ratio mode in the video settings (video.set).
	CHECK(elements(app, window, "#video-menu menuitem[command='video.set']").size() == 8);
	// Right-click the frame area to open it, then click its items.
	app.ui().click(window, {"#video-area", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-menu menuitem[parameters*='double']");
			return found.size() == 1 && found[0].at("visible") == true;
		}));
	click(app, window, "#video-menu menuitem[parameters*='double']");
	REQUIRE(app.waitUntil([&] { return app.call("video.get").at("playerSize") == "double"; }));
	app.ui().click(window, {"#video-area", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#video-menu menuitem[parameters*='external']");
			return found.size() == 1 && found[0].at("visible") == true;
		}));
	click(app, window, "#video-menu menuitem[parameters*='external']");
	REQUIRE(app.waitUntil([&] { return app.call("video.get").at("playerAspect") == "external"; }));

	app.keys().run("window.videoPlayer", Json::object(), app.main(), nullptr);
	CHECK(app.waitUntil([&] { return app.shell().find(app.appUi().videoPlayerWindow()) == nullptr; }));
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
