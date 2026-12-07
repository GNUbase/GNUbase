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
		[&] { return trackNames(app) == std::vector<std::string>{"Guitar", "Bass", "Bass-L", "Bass-R"}; }));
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
				std::vector<std::string>{"Guitar", "Guitar-L", "Guitar-R", "Bass", "Bass-L", "Bass-R"};
		}));
	REQUIRE(app.waitUntil([&] { return channelOf(app, guitarChannel).at("mute") == true; }));

	// The merge dialog's Destination Format starts at stereo (reference manual p. 212); Selected Tracks merges the
	// two mono tracks of the split, into one stereo track below them.
	app.appUi().trackList()->select({trackNamed(app, "Guitar-L"), trackNamed(app, "Guitar-R")});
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
				std::vector<std::string>{"Guitar", "Guitar-L", "Guitar-R", "Guitar", "Bass", "Bass-L", "Bass-R"};
		}));
	const Json merged = app.call("project.get").at("tracks")[3];
	CHECK(channelOf(app, merged.at("channel").get<uint64_t>()).at("format") == "stereo");

	// A merge the engine refuses (one track doesn't fill a stereo format) shows its message in the dialog.
	app.appUi().trackList()->select({trackNamed(app, "Bass-L")});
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

TEST_CASE("the Convert Tracks dialogs' Create New Project and the split dialog's Split File Name Format", "[ui]")
{
	test::UiApp app({1000, 500});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}});
	// A stereo track with a stereo file on it, so that the split writes files whose names the format chooses.
	const auto file = dir.path() / "guitar.wav";
	test::writeWav(file, {std::vector<float>(9600, 0.25f), 2, 48000});
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	const Json guitar = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}, {"format", "stereo"}});
	app.call(
		"audioEvent.add", {{"track", guitar.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"length", 4800}});
	app.call("track.add", {{"type", "audio"}, {"name", "Bass"}, {"format", "stereo"}});
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#track-list listitem").size() == 2; }));
	const auto splitFiles = [&app]
	{
		std::vector<std::string> names;
		const Json project = app.call("project.get");
		for (const Json& item : project.at("media"))
		{
			const std::string path = item.at("path").get<std::string>();
			if (path.find("Split") != std::string::npos)
				names.push_back(std::filesystem::path(path).filename().u8string());
		}
		return names;
	};

	// The Split File Name Format (reference manual p. 210) starts at dash and names the split files with the chosen
	// separator, as the import's Name Format does.
	const uint64_t guitarTrack = guitar.at("track").at("id").get<uint64_t>();
	app.appUi().trackList()->select({guitarTrack});
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList()->selection() == std::vector<uint64_t>{guitarTrack}; }));
	app.keys().run("project.convertSplitToMono", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").size() == 1; }));
	CHECK(test::selectOptions(app, "#split-name-format").size() == 4);
	CHECK(element(app, std::nullopt, "#split-name-format").at("attributes").at("value") == "dash");
	click(app, std::nullopt, "#split-name-format");
	app.ui().key(std::nullopt, "Down");
	app.shell().step(std::chrono::milliseconds(0));
	click(app, std::nullopt, "#split-name-format");
	REQUIRE(app.waitUntil(
		[&] { return element(app, std::nullopt, "#split-name-format").at("attributes").at("value") == "underscore"; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#split-ok");
	// The chosen underscore names the new tracks too (reference manual p. 211).
	REQUIRE(app.waitUntil(
		[&] { return trackNames(app) == std::vector<std::string>{"Guitar", "Guitar_L", "Guitar_R", "Bass"}; }));
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").empty(); }));
	CHECK(splitFiles() == std::vector<std::string>{"guitar_L.wav", "guitar_R.wav"});
	app.call("project.save", Json::object()); // so that the next Create New Project has nothing to ask about

	// Create New Project (reference manual pp. 210, 212): a new project, without a file, with only the resulting
	// tracks; the split files stay where they were written.
	app.appUi().trackList()->select({guitarTrack});
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList()->selection() == std::vector<uint64_t>{guitarTrack}; }));
	app.keys().run("project.convertSplitToMono", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").size() == 1; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#source-newproject");
	click(app, std::nullopt, "#split-ok");
	REQUIRE(app.waitUntil([&] { return trackNames(app) == std::vector<std::string>{"Guitar-L", "Guitar-R"}; }));
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").empty(); }));
	CHECK(app.call("project.location").at("file").is_null());
	// The dialog starts at dash again, so this split wrote guitar-L.wav and guitar-R.wav, and the new project plays
	// them; the underscore files of the first split went with the tracks that used only them.
	CHECK(splitFiles() == std::vector<std::string>{"guitar-L.wav", "guitar-R.wav"});

	// The merge dialog's Create New Project: save the new project first, so that the merge can write its file, and
	// merge the two mono tracks into a new project with only the merged track.
	app.call("project.save", {{"path", (dir.path() / "Song2.dawproject").u8string()}, {"embedMedia", false}});
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#track-list listitem").size() == 2; }));
	app.appUi().trackList()->select({trackNamed(app, "Guitar-L"), trackNamed(app, "Guitar-R")});
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList()->selection().size() == 2; }));
	app.keys().run("project.convertMergeToMultiChannel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#merge-to-multichannel-dialog").size() == 1; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#source-newproject");
	click(app, std::nullopt, "#merge-ok");
	REQUIRE(app.waitUntil([&] { return trackNames(app) == std::vector<std::string>{"Guitar"}; }));
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#merge-to-multichannel-dialog").empty(); }));
	CHECK(app.call("project.location").at("file").is_null());
	const Json project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 1);
	CHECK(project.at("tracks").at(0).at("name") == "Guitar");
}

TEST_CASE("the Convert Tracks dialogs ask about unsaved changes before Create New Project opens a new project", "[ui]")
{
	test::UiApp app({1000, 500});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}});
	// A stereo track with a file on it, and an unsaved change on top of the save.
	const auto file = dir.path() / "guitar.wav";
	test::writeWav(file, {std::vector<float>(9600, 0.25f), 2, 48000});
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	const Json guitar = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}, {"format", "stereo"}});
	app.call(
		"audioEvent.add", {{"track", guitar.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"length", 4800}});
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#track-list listitem").size() == 1; }));
	app.call("channel.set", {{"channel", guitar.at("channel").at("id")}, {"volume", -3.0}}); // unsaved
	REQUIRE(app.waitUntil([&] { return app.call("project.revision").at("modified") == true; }));
	const uint64_t guitarTrack = guitar.at("track").at("id").get<uint64_t>();
	const auto selectGuitar = [&app, guitarTrack]
	{
		app.appUi().trackList()->select({guitarTrack});
		return app.waitUntil(
			[&] { return app.appUi().trackList()->selection() == std::vector<uint64_t>{guitarTrack}; });
	};

	// Create New Project asks about the unsaved changes first, as File > New Project does: Cancel keeps the project,
	// its tracks and the unsaved change, and opens no new project.
	REQUIRE(selectGuitar());
	app.keys().run("project.convertSplitToMono", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").size() == 1; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#source-newproject");
	click(app, std::nullopt, "#split-ok");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#discard-changes-dialog").size() == 1; }));
	click(app, std::nullopt, "#discard-changes-dialog button[result=\"cancel\"]");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#discard-changes-dialog").empty(); }));
	CHECK(trackNames(app) == std::vector<std::string>{"Guitar"});
	CHECK(app.call("project.location").at("file") == (dir.path() / "Song.dawproject").u8string());
	CHECK(app.call("project.revision").at("modified") == true);

	// Discard opens the new project with only the resulting tracks.
	REQUIRE(selectGuitar());
	app.keys().run("project.convertSplitToMono", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#split-to-mono-dialog").size() == 1; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#source-newproject");
	click(app, std::nullopt, "#split-ok");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#discard-changes-dialog").size() == 1; }));
	click(app, std::nullopt, "#discard-changes");
	REQUIRE(app.waitUntil([&] { return trackNames(app) == std::vector<std::string>{"Guitar-L", "Guitar-R"}; }));
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#discard-changes-dialog").empty(); }));
	CHECK(app.call("project.location").at("file").is_null());

	// The merge dialog asks too: save the new project, change something without saving, and merge the two mono tracks
	// with Create New Project.
	app.call("project.save", {{"path", (dir.path() / "Song2.dawproject").u8string()}, {"embedMedia", false}});
	const uint64_t left = trackNamed(app, "Guitar-L");
	const uint64_t right = trackNamed(app, "Guitar-R");
	uint64_t leftChannel = 0;
	const Json tracks = app.call("project.get").at("tracks");
	for (const Json& item : tracks)
		if (item.at("id") == left)
			leftChannel = item.at("channel").get<uint64_t>();
	REQUIRE(leftChannel != 0);
	app.call("channel.set", {{"channel", leftChannel}, {"volume", -6.0}});
	REQUIRE(app.waitUntil([&] { return app.call("project.revision").at("modified") == true; }));
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#track-list listitem").size() == 2; }));
	app.appUi().trackList()->select({left, right});
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList()->selection().size() == 2; }));
	app.keys().run("project.convertMergeToMultiChannel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#merge-to-multichannel-dialog").size() == 1; }));
	click(app, std::nullopt, "#source-selected");
	click(app, std::nullopt, "#source-newproject");
	click(app, std::nullopt, "#merge-ok");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#discard-changes-dialog").size() == 1; }));
	click(app, std::nullopt, "#discard-changes");
	REQUIRE(app.waitUntil([&] { return trackNames(app) == std::vector<std::string>{"Guitar"}; }));
	CHECK(app.call("project.location").at("file").is_null());
}
