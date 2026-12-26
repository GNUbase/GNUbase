// SPDX-License-Identifier: GPL-3.0-or-later
// The video player window and the video entries in the menus (#198, reference manual pp. 166, 1533-1534), driven
// through the app's automation API: Studio > Video Player (window.videoPlayer) opens the window, which shows the
// timecode of the frame that plays at the project cursor (video.frameAt), and whose context menu sets the window's
// size and aspect ratio mode in the video settings (video.set). Decoding the pictures needs a codec library GNUbase
// doesn't have yet, so the frame area shows where the picture goes. docs/features/video.md describes the feature.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"
#include "ui/automation.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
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

	void put32(std::vector<uint8_t>& out, uint32_t value)
	{
		for (int i = 0; i < 4; ++i)
			out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xff));
	}

	void putBytes(std::vector<uint8_t>& out, const char* text)
	{
		out.insert(out.end(), text, text + std::strlen(text));
	}

	// An AVI chunk: id, size, content, padded to an even size.
	void chunk(std::vector<uint8_t>& out, const char* id, const std::vector<uint8_t>& content)
	{
		putBytes(out, id);
		put32(out, static_cast<uint32_t>(content.size()));
		out.insert(out.end(), content.begin(), content.end());
		if (content.size() % 2 != 0)
			out.push_back(0);
	}

	void list(std::vector<uint8_t>& out, const char* id, const std::vector<uint8_t>& content)
	{
		std::vector<uint8_t> listContent;
		putBytes(listContent, id);
		listContent.insert(listContent.end(), content.begin(), content.end());
		chunk(out, "LIST", listContent);
	}

	std::vector<uint8_t> strh(const char* type, uint32_t scale, uint32_t rate, uint32_t length)
	{
		std::vector<uint8_t> out(56, 0);
		std::memcpy(out.data(), type, 4);
		auto at = [&out](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				out[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		at(20, scale);
		at(24, rate);
		at(32, length);
		return out;
	}

	// An AVI file with a video stream of the given size, frame rate and frame count, and a PCM audio stream of one
	// second, so that the audio reader opens it too.
	std::vector<uint8_t> makeAvi(int width, int height, uint32_t scale, uint32_t rate, uint32_t frames)
	{
		std::vector<uint8_t> videoStrf(40, 0);
		auto at32 = [&videoStrf](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				videoStrf[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		at32(0, 40);
		at32(4, static_cast<uint32_t>(width));
		at32(8, static_cast<uint32_t>(height));
		videoStrf[12] = 1;  // planes
		videoStrf[14] = 24; // bits

		std::vector<uint8_t> audioStrf(16, 0);
		auto a32 = [&audioStrf](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				audioStrf[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		a32(0, 1);          // PCM
		audioStrf[2] = 2;   // channels
		a32(4, 48000);      // sample rate
		a32(8, 48000 * 4);  // byte rate
		audioStrf[12] = 4;  // block align
		audioStrf[14] = 16; // bits

		std::vector<uint8_t> videoStrl;
		chunk(videoStrl, "strh", strh("vids", scale, rate, frames));
		chunk(videoStrl, "strf", videoStrf);
		std::vector<uint8_t> audioStrl;
		chunk(audioStrl, "strh", strh("auds", 1, 48000, 48000));
		chunk(audioStrl, "strf", audioStrf);

		std::vector<uint8_t> hdrl;
		chunk(hdrl, "avih", std::vector<uint8_t>(56, 0));
		list(hdrl, "strl", videoStrl);
		list(hdrl, "strl", audioStrl);

		std::vector<uint8_t> movi;
		chunk(movi, "01wb", std::vector<uint8_t>(48000 * 4, 0)); // one second of silence
		std::vector<uint8_t> moviList;
		list(moviList, "movi", movi);

		std::vector<uint8_t> riffContent;
		putBytes(riffContent, "AVI ");
		list(riffContent, "hdrl", hdrl);
		riffContent.insert(riffContent.end(), moviList.begin(), moviList.end());
		std::vector<uint8_t> out;
		chunk(out, "RIFF", riffContent);
		return out;
	}

	void writeFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes)
	{
		std::ofstream out(path, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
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
	writeFile(avi, makeAvi(320, 240, 1, 25, 100));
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
