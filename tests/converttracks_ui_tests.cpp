// SPDX-License-Identifier: GPL-3.0-or-later
// The Channel Configuration buttons and the Project > Convert Tracks dialogs (#169, reference manual pp. 209-212,
// docs/features/multichannel-tracks.md), driven with ui::Automation as MCP's UI tools drive them.
#include "testutils/testutils.h"
#include "uiapp.h"

#include "engine/engine.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/tracklist.h"

#include <catch2/catch_test_macros.hpp>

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

	void click(test::UiApp& app, Window window, const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	std::string row(uint64_t track)
	{
		return "#track-list listitem[value=\"" + std::to_string(track) + "\"]";
	}

	Json channelOf(test::UiApp& app, uint64_t channel)
	{
		const Json project = app.call("project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == channel)
				return item;
		FAIL("no channel " << channel);
	}

	std::vector<std::string> trackNames(test::UiApp& app)
	{
		std::vector<std::string> names;
		const Json project = app.call("project.get");
		for (const Json& track : project.at("tracks"))
			names.push_back(track.at("name").get<std::string>());
		return names;
	}

	uint64_t trackNamed(test::UiApp& app, const std::string& name)
	{
		const Json project = app.call("project.get");
		for (const Json& track : project.at("tracks"))
			if (track.at("name") == name)
				return track.at("id").get<uint64_t>();
		FAIL("no track " << name);
	}
}

TEST_CASE("the Channel Configuration button of the track list switches the channel between mono and stereo", "[ui]")
{
	test::UiApp app({1000, 500});
	app.appUi().showProject();
	const Json audio = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}});
	const uint64_t track = audio.at("track").at("id").get<uint64_t>();
	const uint64_t channel = audio.at("channel").at("id").get<uint64_t>();
	const Json group = app.call("track.add", {{"type", "group"}, {"name", "Bus"}});
	const Json surround = app.call("track.add", {{"type", "audio"}, {"name", "Room"}, {"format", "5.1"}});
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#track-list listitem").size() == 3; }));

	// The button shows the channel's count, and a click switches the channel (reference manual p. 209).
	const std::string button = row(track) + " button[control=channelConfiguration]";
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, button).size() == 1; }));
	CHECK(element(app, std::nullopt, button).at("text") == "2");
	click(app, std::nullopt, button);
	REQUIRE(app.waitUntil([&] { return channelOf(app, channel).at("format") == "mono"; }));
	REQUIRE(app.waitUntil([&] { return element(app, std::nullopt, button).at("text") == "1"; }));
	click(app, std::nullopt, button);
	REQUIRE(app.waitUntil([&] { return channelOf(app, channel).at("format") == "stereo"; }));
	REQUIRE(app.waitUntil([&] { return element(app, std::nullopt, button).at("text") == "2"; }));

	// A group channel switches, too; a surround one's button is disabled and shows its format.
	const std::string groupButton =
		row(group.at("track").at("id").get<uint64_t>()) + " button[control=channelConfiguration]";
	click(app, std::nullopt, groupButton);
	REQUIRE(app.waitUntil(
		[&] { return channelOf(app, group.at("channel").at("id").get<uint64_t>()).at("format") == "mono"; }));
	const std::string surroundButton =
		row(surround.at("track").at("id").get<uint64_t>()) + " button[control=channelConfiguration]";
	REQUIRE(app.waitUntil(
		[&] { return element(app, std::nullopt, surroundButton).at("attributes").contains("disabled"); }));
	CHECK(element(app, std::nullopt, surroundButton).at("text") == "5.1");
}

TEST_CASE("the Channel Configuration button of the mixer's fader section switches the channel", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Json audio = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}});
	const uint64_t channel = audio.at("channel").at("id").get<uint64_t>();
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window mixer = app.appUi().mixerWindow(1);

	const std::string button =
		".mixer-channel[channel=\"" + std::to_string(channel) + "\"] button[control=channelConfiguration]";
	REQUIRE(app.waitUntil([&] { return elements(app, mixer, button).size() == 1; }));
	CHECK(element(app, mixer, button).at("text") == "2");
	click(app, mixer, button);
	REQUIRE(app.waitUntil([&] { return channelOf(app, channel).at("format") == "mono"; }));
	REQUIRE(app.waitUntil([&] { return element(app, mixer, button).at("text") == "1"; }));
}

TEST_CASE("Project > Convert Tracks opens the split and merge dialogs, which convert the tracks", "[ui]")
{
	test::UiApp app({1000, 500});
	app.appUi().showProject();
	// The split and merged files go into the saved project's media folder.
	const test::TempDir dir;
	app.call("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}});
	const Json guitar = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}, {"format", "stereo"}});
	const Json bass = app.call("track.add", {{"type", "audio"}, {"name", "Bass"}, {"format", "stereo"}});
	const uint64_t guitarChannel = guitar.at("channel").at("id").get<uint64_t>();
	const uint64_t bassTrack = bass.at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#track-list listitem").size() == 2; }));

	// The menu item is there, and enabled with a multichannel track.
	const std::string splitItem = "#project-menu [command=\"project.convertSplitToMono\"]";
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, std::nullopt, splitItem).size() == 1 &&
				!elements(app, std::nullopt, splitItem).at(0).at("attributes").contains("disabled");
		}));

	// Selected Tracks splits only the selected one (reference manual p. 210).
	app.appUi().trackList()->select({bassTrack});
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList()->selection() == std::vector<uint64_t>{bassTrack}; }));
	app.keys().run("project.convertSplitToMono", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").size() == 1; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#split-ok");
	REQUIRE(app.waitUntil(
		[&] { return trackNames(app) == std::vector<std::string>{"Guitar", "Bass", "Bass L", "Bass R"}; }));
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").empty(); }));

	// Selected Tracks with Mute Source Tracks splits the selected one and mutes its channel.
	const uint64_t guitarTrack = guitar.at("track").at("id").get<uint64_t>();
	app.appUi().trackList()->select({guitarTrack});
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList()->selection() == std::vector<uint64_t>{guitarTrack}; }));
	app.keys().run("project.convertSplitToMono", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").size() == 1; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#source-mute");
	click(app, std::nullopt, "#split-ok");
	REQUIRE(app.waitUntil(
		[&]
		{
			return trackNames(app) ==
				std::vector<std::string>{"Guitar", "Guitar L", "Guitar R", "Bass", "Bass L", "Bass R"};
		}));
	REQUIRE(app.waitUntil([&] { return channelOf(app, guitarChannel).at("mute") == true; }));

	// The merge dialog's Destination Format starts at stereo (reference manual p. 212); Selected Tracks merges the
	// two mono tracks of the split, into one stereo track below them.
	app.appUi().trackList()->select({trackNamed(app, "Guitar L"), trackNamed(app, "Guitar R")});
	REQUIRE(app.waitUntil(
		[&]
		{
			const std::vector<uint64_t> selection = app.appUi().trackList()->selection();
			return selection.size() == 2;
		}));
	app.keys().run("project.convertMergeToMultiChannel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#merge-to-multichannel-dialog").size() == 1; }));
	CHECK(element(app, std::nullopt, "#destination-format").at("attributes").at("value") == "stereo");
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#merge-ok");
	REQUIRE(app.waitUntil(
		[&]
		{
			return trackNames(app) ==
				std::vector<std::string>{"Guitar", "Guitar L", "Guitar R", "Guitar", "Bass", "Bass L", "Bass R"};
		}));
	const Json merged = app.call("project.get").at("tracks")[3];
	CHECK(channelOf(app, merged.at("channel").get<uint64_t>()).at("format") == "stereo");

	// A merge the engine refuses (one track doesn't fill a stereo format) shows its message in the dialog.
	app.appUi().trackList()->select({trackNamed(app, "Bass L")});
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList()->selection().size() == 1; }));
	app.keys().run("project.convertMergeToMultiChannel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#merge-to-multichannel-dialog").size() == 1; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#merge-ok");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = element(app, std::nullopt, "#merge-message");
			return message.at("text").get<std::string>().find("evenly") != std::string::npos;
		}));
	click(app, std::nullopt, "#merge-to-multichannel-dialog button[result=\"cancel\"]");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#merge-to-multichannel-dialog").empty(); }));
}
