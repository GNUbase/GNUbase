// SPDX-License-Identifier: GPL-3.0-or-later
// Importing audio and MIDI files in the project window (#92, docs/features/file-import.md): File > Import, the Import
// Options dialog and files dropped on the event display, in the app's UI (test::UiApp). The OS's file dialog itself
// is left out, since tests can't answer it; the event display gets what it would return. tests/audioimport_tests.cpp
// and tests/midifile_tests.cpp check the engine's imports.
#include "engine/midifile/smf.h"
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	bool disabled(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].value("attributes", Json::object()).contains("disabled");
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool dialogShown(test::UiApp& app)
	{
		return elements(app, "#import-options-dialog").size() == 1;
	}

	std::string writeAudio(const std::filesystem::path& path, size_t frames, int channels = 1, int sampleRate = 48000)
	{
		test::writeWav(path, {std::vector<float>(frames * static_cast<size_t>(channels), 0.25f), channels, sampleRate});
		return path.u8string();
	}

	bool checked(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].value("attributes", Json::object()).contains("checked");
	}

	// The copy jobs (audioFile.import's) among all jobs: importing also runs its own audioFile.import job and starts
	// a clip.detectHitpoints job when editing.automaticHitpointDetection is on, which these tests don't count.
	size_t copyJobs(test::UiApp& app)
	{
		const Json list = app.call("job.list");
		size_t count = 0;
		for (const Json& job : list.at("jobs"))
			if (job.at("kind") == "audioFile.import" && job.at("result").is_object() &&
				job.at("result").contains("copied"))
				++count;
		return count;
	}

	// File > Import > Audio File: the file dialog answered with files as the user would, then OK in the Import
	// Options dialog with Import Files on One Track and Split Channels as oneTrack and split say.
	void importAudio(test::UiApp& app, const std::vector<std::string>& files, bool oneTrack = false, bool split = false)
	{
		app.keys().run("file.importAudio", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		std::vector<std::filesystem::path> paths;
		paths.reserve(files.size());
		for (const std::string& file : files)
			paths.push_back(std::filesystem::u8path(file));
		const bool answered = app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, std::move(paths));
		CHECK(answered);
		REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
		if (files.size() > 1 && checked(app, "#import-one-track") != oneTrack)
			click(app, "#import-one-track");
		if (!disabled(app, "#import-split") && checked(app, "#import-split") != split)
			click(app, "#import-split");
		click(app, "#import-options-dialog button.primary");
		REQUIRE(app.waitUntil([&app] { return !dialogShown(app); }));
	}

	// Two notes on channels 1 and 2: as a type 0 file in one track, as a type 1 file in a track each.
	std::string writeMidi(const std::filesystem::path& path, int format)
	{
		engine::midifile::File file;
		file.format = format;
		engine::midifile::Track first;
		first.events = {
			engine::midifile::channelEvent(0, 0x90, 60, 100), engine::midifile::channelEvent(480, 0x80, 60)};
		first.end = 480;
		engine::midifile::Track second;
		second.events = {
			engine::midifile::channelEvent(0, 0x91, 64, 100), engine::midifile::channelEvent(480, 0x81, 64)};
		second.end = 480;
		if (format == 0)
		{
			first.events.insert(first.events.begin() + 1, second.events[0]);
			first.events.push_back(second.events[1]);
			file.tracks = {first};
		}
		else
		{
			file.tracks = {first, second};
		}
		engine::midifile::save(file, path.u8string());
		return path.u8string();
	}

	// Drops files on the event lanes x and y dp from their top left corner, through the automation API (ui_drop).
	void drop(test::UiApp& app, const std::vector<std::string>& files, double x, double y)
	{
		const Json lanes = elements(app, "event-lanes.events");
		REQUIRE(lanes.size() == 1);
		const Json& box = lanes[0].at("box");
		const float ratio = app.main().context().GetDensityIndependentPixelRatio();
		const ui::Point at{box.at("x").get<int>() + static_cast<int>(std::lround(x * ratio)),
			box.at("y").get<int>() + static_cast<int>(std::lround(y * ratio))};
		std::vector<std::filesystem::path> paths;
		paths.reserve(files.size());
		for (const std::string& file : files)
			paths.push_back(std::filesystem::u8path(file));
		CHECK(!app.ui().drop(std::nullopt, {"", 0, at}, paths).at("element").is_null());
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Drops files on the middle of the element that selector finds, through ui_drop.
	void dropOn(test::UiApp& app, const std::vector<std::string>& files, const std::string& selector)
	{
		REQUIRE(elements(app, selector).size() == 1);
		std::vector<std::filesystem::path> paths;
		paths.reserve(files.size());
		for (const std::string& file : files)
			paths.push_back(std::filesystem::u8path(file));
		CHECK(!app.ui().drop(std::nullopt, {selector, 0, std::nullopt}, paths).at("element").is_null());
		app.shell().step(std::chrono::milliseconds(0));
	}

	std::string row(const Json& track)
	{
		return "#track-list listitem[value=\"" + std::to_string(track.get<uint64_t>()) + "\"]";
	}
}

TEST_CASE("File > Import > Audio File imports through the Import Options dialog at the project cursor", "[ui]")
{
	const test::TempDir dir;
	const std::string kick = writeAudio(dir.path() / "kick.wav", 4800);
	const std::string snare = writeAudio(dir.path() / "snare.wav", 4800);
	test::UiApp app({900, 640});
	ui::EventDisplay& display = app.appUi().showProject();

	// File > Import has the items, which run while the project window shows.
	CHECK(elements(app, "#file-menu menuitem[command=\"file.importAudio\"]").size() == 1);
	CHECK(elements(app, "#file-menu menuitem[command=\"file.importMidi\"]").size() == 1);
	CHECK(app.keys().canRun("file.importAudio", app.main(), nullptr));
	CHECK(app.keys().canRun("file.importMidi", app.main(), nullptr));

	app.call("transport.locate", {{"position", 48000}});
	REQUIRE(app.waitUntil([&display] { return display.cursor() == 1.0; }));
	display.importFiles({kick, snare}); // what the file dialog returns
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	// The project has no folder yet to copy or convert files into.
	CHECK(disabled(app, "#import-copy"));
	CHECK(disabled(app, "#import-convert"));
	CHECK(disabled(app, "#import-split"));
	CHECK(!disabled(app, "#import-one-track"));

	// Cancel imports nothing; on one track, both files go one after the other from the cursor.
	click(app, "#import-options-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !dialogShown(app); }));
	CHECK(app.call("project.get").at("audioEvents").empty());
	display.importFiles({kick, snare});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	click(app, "#import-one-track");
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 2; }));
	const Json project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 1);
	CHECK(project.at("tracks")[0].at("name") == "kick");
	const time::TempoMap tempo(120.0);
	CHECK(project.at("audioEvents")[0].at("position") == tempo.toTicks(48000, 48000.0));
	CHECK(project.at("audioEvents")[1].at("position") == tempo.toTicks(52800, 48000.0));

	// The choice is remembered.
	display.importFiles({kick, snare});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(elements(app, "#import-one-track")[0].value("attributes", Json::object()).contains("checked"));
}

TEST_CASE("an import into a new project with a folder copies the file there before any save", "[ui]")
{
	const test::TempDir dir;
	const std::string kick = writeAudio(dir.path() / "kick.wav", 4800);
	test::UiApp app({900, 640});
	ui::EventDisplay& display = app.appUi().showProject();
	app.call("project.new", {{"folder", (dir.path() / "Song").u8string()}});
	display.importFiles({kick});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(!disabled(app, "#import-convert"));
	CHECK(!disabled(app, "#import-split"));
	CHECK(elements(app, "#import-copy")[0].value("attributes", Json::object()).contains("checked")); // the default
	click(app, "#import-options-dialog button.primary");
	const std::filesystem::path copy = dir.path() / "Song" / "Audio" / "kick.wav";
	REQUIRE(app.waitUntil(
		[&app, &copy]
		{
			const Json media = app.call("project.get").at("media");
			return media.size() == 1 && media[0].at("path") == copy.u8string();
		}));
	CHECK(app.call("project.location").at("file").is_null());
}

TEST_CASE("files dropped on the event display are imported where they are dropped", "[ui]")
{
	const test::TempDir dir;
	const std::string take = writeAudio(dir.path() / "take.wav", 4800);
	test::UiApp app({900, 640});
	const ui::EventDisplay& display = app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && lanes->lanes().size() == 1;
		}));

	// An audio file on the audio track's lane, two seconds in: an event there on that track.
	const double x = (2.0 - display.view().start) / display.view().scale;
	drop(app, {take}, x, 20.0);
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(disabled(app, "#import-one-track"));
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 1; }));
	const Json event = app.call("project.get").at("audioEvents")[0];
	CHECK(event.at("track") == track.at("id"));
	const double pixel = display.view().scale * 48000.0; // samples per dp
	CHECK(std::abs(event.at("position").get<int64_t>() - 96000) <= std::llround(pixel));

	// Two of them on the lane: both on the track, one after the other.
	drop(app, {take, take}, x, 20.0);
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(disabled(app, "#import-one-track"));
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 3; }));
	Json project = app.call("project.get");
	CHECK(project.at("tracks").size() == 1);
	CHECK(project.at("audioEvents")[1].at("track") == track.at("id"));
	CHECK(project.at("audioEvents")[2].at("track") == track.at("id"));
	CHECK(project.at("audioEvents")[2].at("position").get<int64_t>() -
			project.at("audioEvents")[1].at("position").get<int64_t>() ==
		4800);

	// On the audio track's row in the track list: on the track too, at the project cursor.
	app.call("transport.locate", {{"position", 48000}});
	REQUIRE(app.waitUntil([&display] { return display.cursor() == 1.0; }));
	drop(app, {take}, -40.0, 20.0);
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(disabled(app, "#import-one-track"));
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 4; }));
	project = app.call("project.get");
	CHECK(project.at("tracks").size() == 1);
	CHECK(project.at("audioEvents")[3].at("track") == track.at("id"));
	CHECK(project.at("audioEvents")[3].at("position") == 48000);

	// MIDI files of type 0 and 1, dropped below the tracks, become MIDI tracks without a dialog: a track per channel
	// of the type 0 file, a track per track of the type 1 file.
	drop(app, {writeMidi(dir.path() / "type0.mid", 0), writeMidi(dir.path() / "type1.mid", 1)}, x, 300.0);
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 5; }));
	CHECK(!dialogShown(app));
	project = app.call("project.get");
	CHECK(project.at("midiParts").size() == 4);
	for (size_t i = 1; i < 5; ++i)
		CHECK(project.at("tracks")[i].at("type") == "midi");
}

TEST_CASE("files dropped on a lane of a track whose lanes show go on that lane", "[ui]")
{
	const test::TempDir dir;
	const std::string take = writeAudio(dir.path() / "take.wav", 4800);
	test::UiApp app({900, 640});
	ui::EventDisplay& display = app.appUi().showProject();
	const auto track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media =
		app.call("media.add", {{"path", "first.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 4800}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	app.call("audioEvent.add", {{"track", track}, {"clip", clip.at("id")}, {"position", 0}, {"lane", 1}});
	// A track 80 dp high, higher than the default: its lane from 0 to 80 dp, its lanes 0 and 1 below it, as high.
	display.setTrackHeight(track.get<uint64_t>(), 80.0);
	display.showLanes(track.get<uint64_t>(), true);
	REQUIRE(app.waitUntil([&display] { return display.laneTakes() == std::vector<int>{-1, 0, 1}; }));

	// On lane 1, from 160 to 240 dp: the lanes' own heights find it, not the default height's.
	const double x = (2.0 - display.view().start) / display.view().scale;
	drop(app, {take}, x, 200.0);
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 2; }));
	const Json dropped = app.call("project.get").at("audioEvents")[1];
	CHECK(dropped.at("track") == track);
	CHECK(dropped.at("lane") == 1);

	// On the track's row in the track list beside lane 1: on that lane too, at the project cursor.
	drop(app, {take}, -40.0, 200.0);
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 3; }));
	const Json onRow = app.call("project.get").at("audioEvents")[2];
	CHECK(onRow.at("track") == track);
	CHECK(onRow.at("lane") == 1);
	CHECK(onRow.at("position") == 0);
}

TEST_CASE("files dropped on a track list row go on its track only where they would go on its lane", "[ui]")
{
	const test::TempDir dir;
	const std::string take = writeAudio(dir.path() / "take.wav", 4800);
	const std::string song = writeMidi(dir.path() / "song.mid", 1);
	test::UiApp app({900, 640});
	ui::EventDisplay& display = app.appUi().showProject();
	app.call("settings.set", {{"values", {{"editing.onImportAudio", "useSettings"}, {"midi.importSinglePart", true}}}});
	const auto add = [&app](const char* type) { return app.call("track.add", {{"type", type}}).at("track").at("id"); };
	const Json audio = add("audio");
	const Json keys = add("midi");
	const Json synth = add("instrument");
	const Json folder = add("folder");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list listitem").size() == 4; }));
	const auto project = [&app] { return app.call("project.get"); };
	// The track the last of the project's parts or events of a kind is on.
	const auto lastOn = [&project](const char* kind) { return project().at(kind).back().at("track"); };
	const auto isNew = [&](const Json& track)
	{ return track != audio && track != keys && track != synth && track != folder; };

	// A single-part MIDI file on the instrument track's row: on that track.
	dropOn(app, {song}, row(synth));
	REQUIRE(app.waitUntil([&project] { return project().at("midiParts").size() == 1; }));
	CHECK(lastOn("midiParts") == synth);
	CHECK(project().at("tracks").size() == 4);

	// On a folder's row and on an audio track's row: on a new track.
	dropOn(app, {song}, row(folder));
	REQUIRE(app.waitUntil([&project] { return project().at("midiParts").size() == 2; }));
	CHECK(isNew(lastOn("midiParts")));
	dropOn(app, {song}, row(audio));
	REQUIRE(app.waitUntil([&project] { return project().at("midiParts").size() == 3; }));
	CHECK(isNew(lastOn("midiParts")));
	CHECK(project().at("tracks").size() == 6);

	// An audio file on the MIDI track's row: on a new audio track.
	dropOn(app, {take}, row(keys));
	REQUIRE(app.waitUntil([&project] { return project().at("audioEvents").size() == 1; }));
	CHECK(isNew(lastOn("audioEvents")));
	CHECK(project().at("tracks").size() == 7);

	// A MIDI file on the MIDI track's row without Import Dropped File as Single Part: a new track per file track.
	app.call("settings.set", {{"key", "midi.importSinglePart"}, {"value", false}});
	dropOn(app, {song}, row(keys));
	REQUIRE(app.waitUntil([&project] { return project().at("midiParts").size() == 5; }));
	const Json parts = project().at("midiParts");
	CHECK(project().at("tracks").size() == 9);
	for (const Json& part : parts)
		CHECK(part.at("track") != keys);

	// An audio file on the audio track's automation row: on a new track, not on the audio track.
	app.call("automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("automation").size() == 1; }));
	display.showAutomation(audio.get<uint64_t>(), true);
	REQUIRE(app.waitUntil([&app] { return elements(app, ".automation-row").size() == 1; }));
	dropOn(app, {take}, ".automation-row");
	REQUIRE(app.waitUntil([&project] { return project().at("audioEvents").size() == 2; }));
	CHECK(isNew(lastOn("audioEvents")));
	CHECK(project().at("tracks").size() == 10);
}

TEST_CASE("File > Import > Audio File puts the files on the selected audio track, else on new tracks", "[ui]")
{
	const test::TempDir dir;
	const std::string kick = writeAudio(dir.path() / "kick.wav", 4800);
	const std::string snare = writeAudio(dir.path() / "snare.wav", 4800);
	test::UiApp app({900, 640});
	ui::EventDisplay& display = app.appUi().showProject();
	const auto add = [&app](const Json& parameters)
	{ return app.call("track.add", parameters).at("track").at("id").get<uint64_t>(); };
	const uint64_t keys = add({{"type", "midi"}, {"name", "Keys"}});
	const uint64_t drums = add({{"type", "audio"}, {"name", "Drums"}}); // musical
	const uint64_t bass = add({{"type", "audio"}, {"timeBase", "linear"}, {"name", "Bass"}});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list listitem").size() == 3; }));
	ui::TrackList* list = app.appUi().trackList();
	REQUIRE(list != nullptr);
	app.call("transport.locate", {{"position", 48000}});
	REQUIRE(app.waitUntil([&display] { return display.cursor() == 1.0; }));
	const time::TempoMap tempo(120.0);
	const auto ticks = [&tempo](int64_t sample) { return tempo.toTicks(sample, 48000.0); };
	const auto events = [&app] { return app.call("project.get").at("audioEvents"); };
	const auto undo = [&app](size_t tracks)
	{
		app.call("history.undo");
		const Json project = app.call("project.get");
		CHECK(project.at("tracks").size() == tracks);
		CHECK(project.at("audioEvents").empty());
	};

	// The tracks an import added, those after the first three, become the selected ones (#2920) once the track list has
	// them. Waited for before the undo takes them away: the next import takes the selection as it is then.
	const auto addedSelected = [&app, list](const Json& project)
	{
		std::vector<uint64_t> added;
		for (size_t i = 3; i < project.at("tracks").size(); ++i)
			added.push_back(project.at("tracks")[i].at("id").get<uint64_t>());
		return app.waitUntil([list, &added] { return list->selection() == added; });
	};

	// An audio track selected: the first file goes on it at the project cursor, the others on new tracks there, as
	// one undo step.
	list->select({drums});
	importAudio(app, {kick, snare});
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	Json project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 4);
	CHECK(project.at("tracks")[3].at("name") == "snare");
	CHECK(project.at("audioEvents")[0].at("track") == drums);
	CHECK(project.at("audioEvents")[0].at("position") == ticks(48000));
	CHECK(project.at("audioEvents")[1].at("track") == project.at("tracks")[3].at("id"));
	CHECK(project.at("audioEvents")[1].at("position") == ticks(48000));
	REQUIRE(addedSelected(project));
	undo(3);

	// With Import Files on One Track, all of them go on it, one after the other.
	list->select({drums});
	importAudio(app, {kick, snare}, true);
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	project = app.call("project.get");
	CHECK(project.at("tracks").size() == 3);
	CHECK(project.at("audioEvents")[0].at("track") == drums);
	CHECK(project.at("audioEvents")[0].at("position") == ticks(48000));
	CHECK(project.at("audioEvents")[1].at("track") == drums);
	CHECK(project.at("audioEvents")[1].at("position") == ticks(52800));
	undo(3);

	// Several tracks selected: the first of them, top to bottom, takes the first file; the others go on new tracks,
	// not on the other selected tracks.
	list->select({bass, drums});
	importAudio(app, {kick, snare});
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 4);
	CHECK(project.at("audioEvents")[0].at("track") == drums);
	CHECK(project.at("audioEvents")[1].at("track") == project.at("tracks")[3].at("id"));
	REQUIRE(addedSelected(project));
	undo(3);

	// The first selected track isn't an audio track: a new track, as with none selected.
	list->select({keys, bass});
	importAudio(app, {kick});
	REQUIRE(app.waitUntil([&events] { return events().size() == 1; }));
	project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 4);
	CHECK(project.at("audioEvents")[0].at("track") == project.at("tracks")[3].at("id"));
	REQUIRE(addedSelected(project));
	undo(3);
	list->select({});
	importAudio(app, {kick, snare});
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 5);
	CHECK(project.at("audioEvents")[0].at("track") == project.at("tracks")[3].at("id"));
	CHECK(project.at("audioEvents")[1].at("track") == project.at("tracks")[4].at("id"));
	REQUIRE(addedSelected(project));
	undo(3);

	// Split Channels puts every channel of a file with several on a new mono track of its own; a mono file still
	// goes on the selected track.
	app.call("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const std::string stereo = writeAudio(dir.path() / "take.wav", 4800, 2);
	list->select({drums});
	importAudio(app, {stereo, kick}, false, true);
	REQUIRE(app.waitUntil([&events] { return events().size() == 3; }));
	project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 5);
	CHECK(project.at("audioEvents")[0].at("track") == project.at("tracks")[3].at("id"));
	CHECK(project.at("audioEvents")[1].at("track") == project.at("tracks")[4].at("id"));
	CHECK(project.at("audioEvents")[2].at("track") == drums);
	REQUIRE(addedSelected(project));
	undo(3);

	// An audio track inside a folded folder stays selected and takes the file.
	const uint64_t folder = add({{"type", "folder"}, {"name", "Strings"}});
	const uint64_t violin = add({{"type", "audio"}, {"name", "Violin"}, {"parent", folder}});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list listitem").size() == 5; }));
	list->select({violin});
	list->setFolded(folder, true);
	REQUIRE(app.waitUntil([&display] { return display.laneTracks().size() == 4; }));
	importAudio(app, {kick});
	REQUIRE(app.waitUntil([&events] { return events().size() == 1; }));
	CHECK(events()[0].at("track") == violin);
}

TEST_CASE("Use Settings imports audio files without the Import Options dialog, with the stored options", "[ui]")
{
	const test::TempDir dir;
	const std::string kick = writeAudio(dir.path() / "kick.wav", 4800);
	const std::string snare = writeAudio(dir.path() / "snare.wav", 4800);
	test::UiApp app({900, 640});
	ui::EventDisplay& display = app.appUi().showProject();
	const auto set = [&app](const char* key, const Json& value)
	{ app.call("settings.set", {{"key", key}, {"value", value}}); };
	set("editing.onImportAudio", "useSettings");
	set("editing.importAudioOneTrack", true);
	const auto events = [&app] { return app.call("project.get").at("audioEvents"); };

	// Both files one after another on one track, without a dialog. The project has no folder yet, so the copy and
	// convert settings (on by default) don't apply.
	display.importFiles({kick, snare});
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	CHECK(!dialogShown(app));
	Json project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 1);
	CHECK(project.at("audioEvents")[1].at("track") == project.at("tracks")[0].at("id"));
	CHECK(project.at("media")[0].at("path") == kick);

	// Saved: a stereo file split into files named as editing.importAudioNameFormat says, and copied.
	const std::filesystem::path folder = dir.path() / "project";
	std::filesystem::create_directories(folder);
	app.call("project.save", {{"path", (folder / "Song.dawproject").u8string()}, {"embedMedia", false}});
	set("editing.importAudioSplitChannels", true);
	set("editing.importAudioNameFormat", "dot");
	display.importFiles({writeAudio(dir.path() / "take.wav", 4800, 2), snare});
	REQUIRE(app.waitUntil([&events] { return events().size() == 5; }));
	CHECK(!dialogShown(app));
	project = app.call("project.get");
	REQUIRE(project.at("media").size() == 5);
	CHECK(project.at("media")[2].at("path") == (folder / "Audio" / "take.L.wav").u8string());
	CHECK(project.at("media")[3].at("path") == (folder / "Audio" / "take.R.wav").u8string());
	REQUIRE(app.waitUntil( // the mono file is copied by a job
		[&app, &folder]
		{ return app.call("project.get").at("media")[4].at("path") == (folder / "Audio" / "snare.wav").u8string(); }));

	// Copy and Convert off: a 44.1 kHz file from outside the project stays where it is, and no copy job starts.
	set("editing.importAudioSplitChannels", false);
	set("editing.importAudioCopy", false);
	set("editing.importAudioConvert", false);
	const std::string slow = writeAudio(dir.path() / "slow.wav", 4410, 1, 44100);
	const size_t jobs = copyJobs(app);
	display.importFiles({slow});
	REQUIRE(app.waitUntil([&events] { return events().size() == 6; }));
	Json media = app.call("project.get").at("media")[5];
	CHECK(media.at("path") == slow);
	CHECK(media.at("sampleRate") == 44100.0);
	CHECK(copyJobs(app) == jobs);

	// Convert on, Copy still off: converted into the project's Audio folder at its sample rate.
	set("editing.importAudioConvert", true);
	display.importFiles({slow});
	REQUIRE(app.waitUntil([&events] { return events().size() == 7; }));
	media = app.call("project.get").at("media")[6];
	CHECK(media.at("path") == (folder / "Audio" / "slow.wav").u8string());
	CHECK(media.at("sampleRate") == 48000.0);
	CHECK(copyJobs(app) == jobs);

	// The pool's Import Medium (clips only) and the selected track use the settings too. kick is 48 kHz and outside
	// the project: with Copy off (Convert on, nothing to convert) it keeps its path and no copy job starts, which the
	// defaults (Copy on) would do.
	display.importFiles({kick}, std::nullopt, std::nullopt, true);
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("clips").size() == 8; }));
	CHECK(!dialogShown(app));
	CHECK(events().size() == 7);
	const Json pool = app.call("project.get").at("media");
	REQUIRE(pool.size() == 8);
	CHECK(pool[7].at("path") == kick);
	CHECK(copyJobs(app) == jobs);
	const uint64_t selected = project.at("tracks")[0].at("id").get<uint64_t>();
	display.importToSelection({kick, snare}, {selected});
	REQUIRE(app.waitUntil([&events] { return events().size() == 9; }));
	CHECK(!dialogShown(app));
	const Json all = events();
	CHECK(all[7].at("track") == selected); // one after another on it, as editing.importAudioOneTrack says
	CHECK(all[8].at("track") == selected);

	// Back to the dialog.
	set("editing.onImportAudio", "openOptionsDialog");
	display.importFiles({kick});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
}

TEST_CASE(
	"Files dropped on the event display import without the dialog under Use Settings, with the stored options", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({900, 640});
	const ui::EventDisplay& display = app.appUi().showProject();
	const auto set = [&app](const char* key, const Json& value)
	{ app.call("settings.set", {{"key", key}, {"value", value}}); };
	set("editing.onImportAudio", "useSettings");
	// A saved project, so Copy, Convert and Split Channels apply to the dropped files as they would in the dialog.
	const std::filesystem::path folder = dir.path() / "project";
	std::filesystem::create_directories(folder);
	app.call("project.save", {{"path", (folder / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && lanes->lanes().size() == 1;
		}));
	const auto events = [&app] { return app.call("project.get").at("audioEvents"); };
	const auto media = [&app] { return app.call("project.get").at("media"); };
	const double x = (2.0 - display.view().start) / display.view().scale;

	// Copy and Convert off: a file from outside the project stays where it is and no copy job starts, with no dialog.
	set("editing.importAudioCopy", false);
	set("editing.importAudioConvert", false);
	const std::string slow = writeAudio(dir.path() / "slow.wav", 4410, 1, 44100);
	const size_t jobs = copyJobs(app);
	drop(app, {slow}, x, 20.0);
	REQUIRE(app.waitUntil([&events] { return events().size() == 1; }));
	CHECK(!dialogShown(app));
	CHECK(events()[0].at("track") == track.at("id"));
	CHECK(media()[0].at("path") == slow);
	CHECK(copyJobs(app) == jobs);

	// Split Channels on with a name format: the dropped stereo file splits into mono media named as the setting says,
	// still with no dialog.
	set("editing.importAudioCopy", true);
	set("editing.importAudioConvert", true);
	set("editing.importAudioSplitChannels", true);
	set("editing.importAudioNameFormat", "dot");
	const std::string take = writeAudio(dir.path() / "take.wav", 4800, 2);
	drop(app, {take}, x, 20.0);
	REQUIRE(app.waitUntil([&events] { return events().size() == 3; }));
	CHECK(!dialogShown(app));
	const Json pool = media();
	REQUIRE(pool.size() == 3);
	CHECK(pool[1].at("path") == (folder / "Audio" / "take.L.wav").u8string());
	CHECK(pool[2].at("path") == (folder / "Audio" / "take.R.wav").u8string());
}

TEST_CASE("Do not ask again in the Import Options dialog switches to Use Settings with its choices", "[ui]")
{
	const test::TempDir dir;
	const std::string kick = writeAudio(dir.path() / "kick.wav", 4800);
	const std::string snare = writeAudio(dir.path() / "snare.wav", 4800);
	test::UiApp app({900, 640});
	ui::EventDisplay* display = &app.appUi().showProject();
	const auto setting = [&app](const char* key) { return app.call("settings.get", {{"key", key}}).at("value"); };
	const auto events = [&app] { return app.call("project.get").at("audioEvents"); };
	CHECK(setting("editing.onImportAudio") == "openOptionsDialog");

	// The dialog starts from the settings, and OK keeps the options it could choose in them; Do not ask again
	// starts unchecked.
	app.call("settings.set", {{"key", "editing.importAudioOneTrack"}, {"value", true}});
	display->importFiles({kick, snare});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(checked(app, "#import-one-track"));
	CHECK(!checked(app, "#import-do-not-ask"));
	CHECK(disabled(app, "#import-name-format")); // no project folder to split into
	click(app, "#import-one-track");
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	CHECK(setting("editing.importAudioOneTrack") == false);
	CHECK(setting("editing.importAudioCopy") == true); // disabled: as it was
	CHECK(setting("editing.onImportAudio") == "openOptionsDialog");
	CHECK(app.call("project.get").at("tracks").size() == 2);

	// Do not ask again: Use Settings with the dialog's choices, so the next import shows no dialog, also after a
	// restart.
	display->importFiles({kick, snare});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	click(app, "#import-one-track");
	click(app, "#import-do-not-ask");
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&events] { return events().size() == 4; }));
	CHECK(setting("editing.onImportAudio") == "useSettings");
	CHECK(setting("editing.importAudioOneTrack") == true);
	app.restart();
	display = &app.appUi().showProject();
	display->importFiles({kick, snare});
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	CHECK(!dialogShown(app));
	CHECK(app.call("project.get").at("tracks").size() == 1);

	// Resetting the setting brings the dialog back.
	app.call("settings.reset", {{"key", "editing.onImportAudio"}});
	display->importFiles({kick});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
}

TEST_CASE("The Import Options dialog shows and keeps Copy, Convert and Split Channels in the settings", "[ui]")
{
	const test::TempDir dir;
	const std::string slow = writeAudio(dir.path() / "slow.wav", 4410, 2, 44100);
	test::UiApp app({900, 640});
	ui::EventDisplay& display = app.appUi().showProject();
	const std::filesystem::path folder = dir.path() / "project";
	std::filesystem::create_directories(folder);
	app.call("project.save", {{"path", (folder / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const auto set = [&app](const char* key, const Json& value)
	{ app.call("settings.set", {{"key", key}, {"value", value}}); };
	const auto setting = [&app](const char* key) { return app.call("settings.get", {{"key", key}}).at("value"); };
	const auto events = [&app] { return app.call("project.get").at("audioEvents"); };
	set("editing.importAudioCopy", false);
	set("editing.importAudioConvert", false);
	set("editing.importAudioSplitChannels", true);

	// The dialog opens with the stored options; the user turns each one around and checks Do not ask again.
	display.importFiles({slow});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(!checked(app, "#import-copy"));
	CHECK(!checked(app, "#import-convert"));
	CHECK(checked(app, "#import-split"));
	click(app, "#import-copy");
	click(app, "#import-convert");
	click(app, "#import-split");
	click(app, "#import-do-not-ask");
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&events] { return events().size() == 1; }));
	CHECK(setting("editing.importAudioCopy") == true);
	CHECK(setting("editing.importAudioConvert") == true);
	CHECK(setting("editing.importAudioSplitChannels") == false);
	CHECK(setting("editing.onImportAudio") == "useSettings");

	// The next import runs without the dialog with them: converted, not split.
	display.importFiles({slow});
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	CHECK(!dialogShown(app));
	const Json project = app.call("project.get");
	REQUIRE(project.at("media").size() == 2);
	CHECK(project.at("media")[1].at("channels") == 2);
	CHECK(project.at("media")[1].at("sampleRate") == 48000.0);
	CHECK(project.at("media")[1].at("path") == (folder / "Audio" / "slow-2.wav").u8string());
}

TEST_CASE("The Import Options dialog's Name Format names the files Split Channels writes", "[ui]")
{
	struct Format
	{
		const char* value;
		int down; // presses of Down from the first option
		const char* left;
	};
	const Format format = GENERATE(Format{"dash", 0, "take-L.wav"}, Format{"underscore", 1, "take_L.wav"},
		Format{"dot", 2, "take.L.wav"}, Format{"space", 3, "take L.wav"});
	INFO(format.value);
	const test::TempDir dir;
	const std::string take = writeAudio(dir.path() / "take.wav", 4800, 2);
	test::UiApp app({900, 640});
	ui::EventDisplay& display = app.appUi().showProject();
	const std::filesystem::path folder = dir.path() / "project";
	std::filesystem::create_directories(folder);
	app.call("project.save", {{"path", (folder / "Song.dawproject").u8string()}, {"embedMedia", false}});

	display.importFiles({take});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(!disabled(app, "#import-name-format"));
	if (!checked(app, "#import-split"))
		click(app, "#import-split");
	click(app, "#import-name-format");
	for (int i = 0; i < format.down; ++i)
		app.ui().key(std::nullopt, "Down");
	click(app, "#import-name-format");
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 2; }));
	const Json project = app.call("project.get");
	CHECK(project.at("media")[0].at("path") == (folder / "Audio" / format.left).u8string());
	CHECK(app.call("settings.get", {{"key", "editing.importAudioNameFormat"}}).at("value") == format.value);

	// The dialog shows it the next time.
	display.importFiles({take});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	const Json select = elements(app, "#import-name-format");
	REQUIRE(select.size() == 1);
	CHECK(select[0].value("attributes", Json::object()).value("value", "") == format.value);
}

TEST_CASE("File > Import > MIDI File asks whether to create a new project and imports with the settings", "[ui]")
{
	const test::TempDir dir;
	const std::string song = writeMidi(dir.path() / "song.mid", 1);
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}, {"name", "Vocals"}});
	app.call("project.set", {{"tempo", 100.0}});
	app.call("transport.set", {{"left", 115200}}); // a bar of 4/4 at 100 BPM
	app.call("settings.set", {{"values", {{"midi.importToLeftLocator", true}, {"midi.importIgnoreTempo", true}}}});
	const auto question = [&app] { return elements(app, "#import-midi-dialog").size() == 1; };
	const auto answer = [&app](const std::string& file)
	{
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {std::filesystem::u8path(file)}));
	};

	// Cancel imports nothing.
	app.keys().run("file.importMidi", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(question));
	click(app, "#import-midi-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return !question(); }));
	CHECK(app.shell().fileDialogs().empty());

	// No: into the open project, at the left locator, keeping the project's tempo.
	app.keys().run("file.importMidi", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(question));
	click(app, "#import-midi-current");
	answer(song);
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 3; }));
	Json project = app.call("project.get");
	CHECK(project.at("tracks")[0].at("name") == "Vocals");
	CHECK(project.at("midiParts")[0].at("position") == 4 * time::g_ticksPerQuarter);
	REQUIRE(project.at("tempo").size() == 1);
	CHECK(project.at("tempo")[0].at("bpm") == 100.0);

	// Yes: into a new project, after the question about the unsaved changes, with the file's tempo.
	app.keys().run("file.importMidi", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(question));
	click(app, "#import-midi-new");
	answer(song);
	REQUIRE(app.waitUntil([&app] { return elements(app, "#discard-changes").size() == 1; }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json tracks = app.call("project.get").at("tracks");
			return tracks.size() == 2 && tracks[0].at("type") == "midi";
		}));
	project = app.call("project.get");
	CHECK(project.at("tempo")[0].at("bpm") == 120.0);
	// The new project has its own left locator, at the start, not that of the project before (#2881).
	CHECK(project.at("midiParts")[0].at("position") == 0);
	CHECK(project.at("midiParts")[0].at("notes")[0].at("position") == 0);
}

TEST_CASE("MIDI files dropped on the event display follow the MIDI import settings", "[ui]")
{
	const test::TempDir dir;
	engine::midifile::File file;
	engine::midifile::Track track;
	track.events = {engine::midifile::channelEvent(0, 0xC0, 5), engine::midifile::channelEvent(0, 0x90, 60, 100),
		engine::midifile::channelEvent(480, 0x80, 60)};
	track.end = 480;
	file.tracks = {track, track};
	const std::string song = (dir.path() / "song.mid").u8string();
	engine::midifile::save(file, song);
	test::UiApp app({900, 640});
	const ui::EventDisplay& display = app.appUi().showProject();
	const auto keys = app.call("track.add", {{"type", "midi"}, {"name", "Keys"}}).at("track").at("id");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list listitem").size() == 1; }));

	// Just over two seconds in, at 120 BPM a bar: by default, a track per file track, in a part from the bar there,
	// with the first patch extracted.
	const double x = (2.1 - display.view().start) / display.view().scale;
	drop(app, {song}, x, 300.0);
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 3; }));
	Json project = app.call("project.get");
	CHECK(project.at("midiParts")[0].at("position") == 4 * time::g_ticksPerQuarter);
	CHECK(project.at("midiParts")[0].at("controllers").empty());
	for (const Json& channel : project.at("channels"))
		if (channel.at("track") == project.at("tracks")[1].at("id"))
			CHECK(channel.at("program") == 5);

	// As a single part, on the MIDI track it is dropped on, with Extract First Patch off.
	app.call("settings.set", {{"values", {{"midi.importSinglePart", true}, {"midi.importExtractPatch", false}}}});
	drop(app, {song}, x, 10.0);
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("midiParts").size() == 3; }));
	project = app.call("project.get");
	CHECK(project.at("tracks").size() == 3);
	const Json& part = project.at("midiParts")[2];
	CHECK(part.at("track") == keys);
	CHECK(part.at("notes").size() == 2);
	CHECK(part.at("controllers").size() == 2);

	// Dropped on the track list, outside the event lanes, it is still a drop: as a single part at the project cursor
	// (a bar of 4/4 at 120 BPM is two seconds), not File > Import's project start. On the MIDI track's row it goes on
	// that track, as on its lane.
	app.call("transport.locate", {{"position", 96000}});
	REQUIRE(app.waitUntil([&display] { return display.cursor() == 2.0; }));
	drop(app, {song}, -40.0, 10.0);
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("midiParts").size() == 4; }));
	project = app.call("project.get");
	CHECK(project.at("tracks").size() == 3);
	const Json& rowPart = project.at("midiParts")[3];
	CHECK(rowPart.at("track") == keys);
	CHECK(rowPart.at("position") == 4 * time::g_ticksPerQuarter);
	CHECK(rowPart.at("notes").size() == 2);

	// Below the track list's rows, on a new track.
	drop(app, {song}, -40.0, 300.0);
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("midiParts").size() == 5; }));
	project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 4);
	const Json& listPart = project.at("midiParts")[4];
	CHECK(listPart.at("track") == project.at("tracks")[3].at("id"));
	CHECK(listPart.at("position") == 4 * time::g_ticksPerQuarter);
	CHECK(listPart.at("notes").size() == 2);
}

TEST_CASE("File > Export > MIDI File exports through the save dialog and Export Options dialog", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({900, 640});
	app.appUi().showProject();
	CHECK(elements(app, "#file-menu menuitem[command=\"file.exportMidi\"]").size() == 1);
	CHECK(app.keys().canRun("file.exportMidi", app.main(), nullptr));

	const Json added = app.call("track.add", {{"type", "midi"}, {"name", "Keys"}});
	const uint64_t track = added.at("track").at("id").get<uint64_t>();
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	app.call("channel.set",
		{{"channel", channel}, {"program", 5}, {"bank", 130}, {"midiVolume", 90}, {"midiPan", 64}, {"midiChannel", 2},
			{"delay", 250.0}});
	const uint64_t part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	app.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", time::g_ticksPerQuarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", time::g_ticksPerQuarter}, {"length", time::g_ticksPerQuarter}, {"pitch", 64},
						{"velocity", 0.5}}}}});
	app.call("transport.set", {{"left", 24000}, {"right", 96000}}); // the second quarter note to the bar's end
	app.call("settings.set",
		{{"values", {{"midi.exportResolution", 96}, {"midi.exportLocatorRange", true}, {"midi.exportType0", false}}}});

	app.keys().run("file.exportMidi", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	const auto pending = app.shell().fileDialogs().begin()->first;
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Save);
	CHECK(app.shell().fileDialogs().begin()->second.filters.front().extensions.find("mid") != std::string::npos);
	const std::filesystem::path file = dir.path() / "song";
	CHECK(app.shell().answerFileDialog(pending, {file}));
	REQUIRE(app.waitUntil([&app] { return elements(app, "#midi-export-options-dialog").size() == 1; }));
	CHECK(elements(app, "#midi-export-resolution")[0].at("value") == "96");
	CHECK(checked(app, "#midi-export-locator-range"));
	CHECK(!checked(app, "#midi-export-type0"));
	CHECK(checked(app, "#midi-export-inspector-patch"));
	CHECK(checked(app, "#midi-export-delay"));
	click(app, "#midi-export-type0");
	click(app, "#midi-export-delay");
	click(app, "#midi-export-options-dialog button.primary");
	const std::filesystem::path written = dir.path() / "song.mid";
	REQUIRE(app.waitUntil([&written] { return std::filesystem::exists(written); }));
	const engine::midifile::File midi = engine::midifile::load(written.u8string());
	CHECK(midi.format == 0);
	CHECK(midi.ticksPerQuarter == 96);
	REQUIRE(midi.tracks.size() == 1);
	std::vector<int> notes;
	bool program = false;
	for (const engine::midifile::Event& event : midi.tracks[0].events)
	{
		if ((event.status & 0xF0) == 0x90)
			notes.push_back(event.data1);
		if ((event.status & 0xF0) == 0xC0 && event.data1 == 5)
			program = true;
	}
	CHECK(notes == std::vector<int>{64}); // only the note in the locator range, moved to the file's start
	CHECK(program);

	// Export includes Delay, off above and on now, writes it where the track's delay plays it: half a quarter later.
	const auto noteTicks = [&written]
	{
		std::vector<int64_t> ticks;
		const engine::midifile::File exported = engine::midifile::load(written.u8string());
		for (const engine::midifile::Event& event : exported.tracks.at(0).events)
			if ((event.status & 0xF0) == 0x90)
				ticks.push_back(event.tick);
		return ticks;
	};
	CHECK(noteTicks() == std::vector<int64_t>{0});
	std::filesystem::remove(written);
	app.keys().run("file.exportMidi", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {written}));
	REQUIRE(app.waitUntil([&app] { return elements(app, "#midi-export-options-dialog").size() == 1; }));
	CHECK(checked(app, "#midi-export-delay")); // as the setting has it
	click(app, "#midi-export-type0");
	click(app, "#midi-export-locator-range");
	click(app, "#midi-export-options-dialog button.primary");
	REQUIRE(app.waitUntil([&written] { return std::filesystem::exists(written); }));
	CHECK(noteTicks() == std::vector<int64_t>{48, 144});

	// A failed export says why in the project error dialog.
	app.keys().run("file.exportMidi", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {dir.path() / "missing" / "out.mid"}));
	REQUIRE(app.waitUntil([&app] { return elements(app, "#midi-export-options-dialog").size() == 1; }));
	click(app, "#midi-export-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#project-error-dialog").size() == 1; }));
	CHECK(elements(app, "#project-error-message")[0].value("text", std::string()).find("write") != std::string::npos);
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#project-error-dialog").empty(); }));
}

TEST_CASE("Audio file, MIDI file and tempo track imports that fail say why in a dialog", "[ui]")
{
	// #1976: a refusal reached only the log, so the import did nothing visible.
	const test::TempDir dir;
	std::filesystem::path broken = dir.path() / "broken.mid";
	REQUIRE(std::ofstream(broken) << "not a MIDI file");
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const auto error = [&app]
	{
		const Json found = elements(app, "#project-error-message");
		return found.empty() ? std::string() : found[0].value("text", std::string());
	};
	const auto close = [&app]
	{
		click(app, "#project-error-dialog button[result=ok]");
		REQUIRE(app.waitUntil([&app] { return elements(app, "#project-error-dialog").empty(); }));
	};

	SECTION("a MIDI file dropped on the event display")
	{
		drop(app, {broken.u8string()}, 100.0, 300.0);
	}
	SECTION("an audio file that can't be read, dropped on the event display")
	{
		broken = dir.path() / "broken.wav";
		REQUIRE(std::ofstream(broken) << "not an audio file");
		app.call("settings.set", {{"key", "editing.onImportAudio"}, {"value", "useSettings"}}); // no options dialog
		drop(app, {broken.u8string()}, 100.0, 300.0);
	}
	SECTION("File > Import > MIDI File")
	{
		app.keys().run("file.importMidi", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return elements(app, "#import-midi-dialog").size() == 1; }));
		click(app, "#import-midi-current");
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {broken}));
	}
	SECTION("File > Import > Tempo Track")
	{
		app.keys().run("file.importTempo", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {broken}));
	}
	REQUIRE(app.waitUntil([&error] { return !error().empty(); }));
	CHECK(error().find(broken.filename().u8string()) != std::string::npos);
	close();
	CHECK(app.call("project.get").at("tracks").empty());
}

TEST_CASE("The preferences' Editing > Audio page sets On Import Audio Files and what Use Settings imports with", "[ui]")
{
	const test::TempDir dir;
	const std::string take = writeAudio(dir.path() / "take.wav", 4800, 2);
	test::UiApp app({1000, 760});
	ui::EventDisplay& display = app.appUi().showProject();
	const std::filesystem::path folder = dir.path() / "project";
	std::filesystem::create_directories(folder);
	app.call("project.save", {{"path", (folder / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const auto setting = [&app](const char* key) { return app.call("settings.get", {{"key", key}}).at("value"); };
	const auto value = [&app](const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].at("value");
	};
	// Opens a drop-down list, moves the selection that many options down (up when negative) and closes it.
	const auto choose = [&app](const std::string& selector, int down)
	{
		click(app, selector);
		for (int i = 0; i < std::abs(down); ++i)
			app.ui().key(std::nullopt, down > 0 ? "Down" : "Up");
		click(app, selector);
	};
	const auto openPreferences = [&app]
	{
		app.keys().run("dialog.preferences", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return elements(app, "#preferences").size() == 1; }));
		app.shell().step(std::chrono::milliseconds(0));
		click(app, "#pages-editing-audio");
	};
	const auto ok = [&app]
	{
		click(app, "#preferences-ok");
		REQUIRE(app.waitUntil([&app] { return elements(app, "#preferences").empty(); }));
	};
	app.call("settings.set", {{"key", "editing.onImportAudio"}, {"value", "useSettings"}}); // as Do not ask again

	// The page shows the settings; Split Channels on, Name Format "Name L" and Copy off.
	openPreferences();
	CHECK(value("#pref-editing-onImportAudio") == "useSettings");
	CHECK(checked(app, "#pref-editing-importAudioCopy"));
	CHECK(checked(app, "#pref-editing-importAudioConvert"));
	CHECK(!checked(app, "#pref-editing-importAudioSplitChannels"));
	CHECK(value("#pref-editing-importAudioNameFormat") == "dash");
	click(app, "#pref-editing-importAudioSplitChannels");
	choose("#pref-editing-importAudioNameFormat", 3);
	click(app, "#pref-editing-importAudioCopy");
	ok();
	CHECK(setting("editing.importAudioSplitChannels") == true);
	CHECK(setting("editing.importAudioNameFormat") == "space");
	CHECK(setting("editing.importAudioCopy") == false);

	// Use Settings imports with them, without the dialog.
	display.importFiles({take});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 2; }));
	CHECK(!dialogShown(app));
	CHECK(app.call("project.get").at("media")[0].at("path") == (folder / "Audio" / "take L.wav").u8string());

	// Split Channels writes its files into Audio whatever Copy says, so Copy is checked with a mono file, which
	// isn't split: with Copy off it keeps its original path and no copy job starts (with Copy on it would be copied
	// into Audio by a job).
	const std::string mono = writeAudio(dir.path() / "mono.wav", 4800);
	const size_t jobs = copyJobs(app);
	display.importFiles({mono});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("audioEvents").size() == 3; }));
	CHECK(!dialogShown(app));
	CHECK(app.call("project.get").at("media")[2].at("path") == mono);
	CHECK(copyJobs(app) == jobs);

	// Open Options Dialog resets Do not ask again: the dialog opens, starting from the same settings.
	openPreferences();
	choose("#pref-editing-onImportAudio", -1);
	ok();
	CHECK(setting("editing.onImportAudio") == "openOptionsDialog");
	display.importFiles({take});
	REQUIRE(app.waitUntil([&app] { return dialogShown(app); }));
	CHECK(checked(app, "#import-split"));
	CHECK(!checked(app, "#import-copy"));
	CHECK(elements(app, "#import-name-format")[0].value("attributes", Json::object()).value("value", "") == "space");
}

TEST_CASE("File > Export > OMF exports the chosen tracks with the dialog's options, and File > Import > OMF imports "
		  "them",
	"[ui]")
{
	const test::TempDir dir;
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const auto answer = [&app](const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file}));
	};
	const auto open = [&app](const std::string& dialog) { return elements(app, dialog).size() == 1; };
	const auto set = [&app](const std::string& id, const std::string& value)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (auto* control = dynamic_cast<Rml::ElementFormControl*>(context.GetDocument(i)->GetElementById(id)))
				control->SetValue(value);
		app.shell().step(std::chrono::milliseconds(0));
	};

	const std::string kick = writeAudio(dir.path() / "kick.wav", 48000);
	const auto track = [&app](const char* name)
	{
		return app.call("track.add", {{"type", "audio"}, {"name", name}, {"timeBase", "linear"}})
			.at("track")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t drums = track("Drums");
	const uint64_t other = track("Other");
	app.call("track.add", {{"type", "midi"}, {"name", "Keys"}});
	const Json media = app.call("media.add", {{"path", kick}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	for (const uint64_t on : {drums, other})
		app.call(
			"audioEvent.add", {{"track", on}, {"clip", clip}, {"position", 48000}, {"offset", 0}, {"length", 48000}});
	app.call("transport.set", {{"left", 48000}, {"right", 72000}});

	// The audio tracks, all chosen. What needs another option is disabled without it.
	CHECK(elements(app, "#file-menu menuitem[command=\"file.exportOmf\"]").size() == 1);
	app.keys().run("file.exportOmf", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#omf-export-dialog .exchange-track").size() == 2; }));
	CHECK(checked(app, "#omf-export-track-" + std::to_string(drums)));
	CHECK(disabled(app, "#omf-export-handles"));
	CHECK(disabled(app, "#omf-export-copy"));
	CHECK(disabled(app, "#omf-export-folder"));
	set("omf-export-version", "1");
	CHECK(disabled(app, "#omf-export-fades"));
	set("omf-export-version", "2");
	CHECK(!disabled(app, "#omf-export-fades"));

	// Without a track it says so; Select All chooses them again.
	click(app, "#omf-export-track-" + std::to_string(drums));
	click(app, "#omf-export-track-" + std::to_string(other));
	click(app, "#omf-export-ok");
	CHECK(elements(app, "#omf-export-message")[0].value("text", std::string()) == "Choose the tracks to export.");
	click(app, "#omf-export-select-all");
	click(app, "#omf-export-track-" + std::to_string(other));

	// Drums between the locators, consolidated into a chosen folder.
	click(app, "#omf-export-locators");
	click(app, "#omf-export-consolidate");
	set("omf-export-handles", "100");
	set("omf-export-media", "references");
	set("omf-export-path", "folder");
	const std::filesystem::path folder = dir.path() / "portions";
	std::filesystem::create_directories(folder);
	click(app, "#omf-export-browse");
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Folder);
	answer(folder);
	click(app, "#omf-export-ok");
	REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Save);
	answer(dir.path() / "song"); // gets the extension
	const std::filesystem::path file = dir.path() / "song.omf";
	REQUIRE(app.waitUntil([&] { return std::filesystem::exists(file) && app.appUi().binding().waiting() == 0; }));
	CHECK(!open("#omf-export-dialog"));
	CHECK(std::filesystem::exists(folder / "kick.wav"));

	// A refused export says why.
	app.keys().run("file.exportOmf", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open("#omf-export-dialog"); }));
	click(app, "#omf-export-ok");
	answer(dir.path() / "missing" / "song.omf");
	REQUIRE(app.waitUntil([&] { return open("#project-error-dialog"); }));
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&] { return !open("#project-error-dialog"); }));

	// Into the open project, at absolute time.
	const auto choose = [&](const std::filesystem::path& chosen, const std::string& button)
	{
		app.keys().run("file.importOmf", Json::object(), app.main(), nullptr);
		answer(chosen);
		REQUIRE(app.waitUntil([&] { return open("#import-new-project-dialog"); }));
		click(app, button);
	};
	choose(file, "#import-current-project");
	REQUIRE(app.waitUntil([&] { return elements(app, "#omf-import-dialog .exchange-track").size() == 1; }));
	CHECK(checked(app, "#omf-import-track-0"));
	CHECK(checked(app, "#omf-import-timecode"));
	CHECK(disabled(app, "#omf-import-markers")); // no video events
	click(app, "#omf-import-absolute");
	click(app, "#omf-import-ok");
	REQUIRE(app.waitUntil([&] { return !open("#omf-import-dialog"); }));
	Json project = app.call("project.get");
	REQUIRE(project.at("audioEvents").size() == 3);
	CHECK(project.at("audioEvents")[2].at("position") == 48000); // the left locator's timecode
	CHECK(project.at("audioEvents")[2].at("length") == 24000);

	// Into a new one, after the question about the unsaved changes.
	choose(file, "#import-new-project");
	REQUIRE(app.waitUntil([&] { return elements(app, "#discard-changes").size() == 1; }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&] { return elements(app, "#omf-import-dialog .exchange-track").size() == 1; }));
	click(app, "#omf-import-gain");
	click(app, "#omf-import-ok");
	REQUIRE(app.waitUntil([&] { return !open("#omf-import-dialog"); }));
	project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 1);
	CHECK(project.at("tracks")[0].at("name") == "Drums");

	// A file that isn't one says so in the dialog.
	choose(kick, "#import-current-project");
	REQUIRE(app.waitUntil([&] { return open("#omf-import-dialog"); }));
	REQUIRE(app.waitUntil([&] { return disabled(app, "#omf-import-ok"); }));
	CHECK(elements(app, "#omf-import-message")[0].value("text", std::string()).find("isn't an OMF file") !=
		std::string::npos);
	click(app, "#omf-import-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return !open("#omf-import-dialog"); }));
}

TEST_CASE("File > Export > AAF and File > Import > AAF go through their options dialogs", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const auto answer = [&app](const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file}));
	};
	const auto open = [&app](const std::string& dialog) { return elements(app, dialog).size() == 1; };
	const auto text = [&app](const std::string& element)
	{ return elements(app, element).at(0).value("text", std::string()); };

	const std::string kick = writeAudio(dir.path() / "kick.wav", 48000);
	const Json track = app.call("track.add", {{"type", "audio"}, {"name", "Tour"}, {"timeBase", "linear"}});
	const Json media = app.call("media.add", {{"path", kick}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	const auto event = [&](int64_t position)
	{
		return app.call("audioEvent.add",
			{{"track", track.at("track").at("id")}, {"clip", clip}, {"position", position}, {"offset", 0},
				{"length", 24000}});
	};
	event(48000);
	app.call("audioEvent.set", {{"event", event(96000).at("event").at("id")}, {"mute", true}});

	CHECK(elements(app, "#file-menu menuitem[command=\"file.exportAaf\"]").size() == 1);
	CHECK(elements(app, "#file-menu menuitem[command=\"file.importAaf\"]").size() == 1);
	app.keys().run("file.exportAaf", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#aaf-export-dialog .exchange-track").size() == 1; }));
	CHECK(disabled(app, "#aaf-export-handles"));
	CHECK(disabled(app, "#aaf-export-copy"));
	click(app, "#aaf-export-muted");
	click(app, "#aaf-export-ok");
	answer(dir.path() / "song"); // gets the extension
	const std::filesystem::path file = dir.path() / "song.aaf";
	REQUIRE(app.waitUntil([&] { return std::filesystem::exists(file) && app.appUi().binding().waiting() == 0; }));
	CHECK(!open("#aaf-export-dialog"));

	// Into the open project at the cursor, with the muted event, which was exported without volume.
	const auto choose = [&](const std::filesystem::path& chosen, const std::string& button)
	{
		app.keys().run("file.importAaf", Json::object(), app.main(), nullptr);
		answer(chosen);
		REQUIRE(app.waitUntil([&] { return open("#import-new-project-dialog"); }));
		click(app, button);
	};
	app.call("transport.locate", {{"position", 12000}});
	choose(file, "#import-current-project");
	REQUIRE(app.waitUntil([&] { return elements(app, "#aaf-import-dialog .exchange-track").size() == 1; }));
	CHECK(checked(app, "#aaf-import-track-0"));
	CHECK(checked(app, "#aaf-import-timecode"));
	CHECK(disabled(app, "#aaf-import-markers")); // no video events
	CHECK(text("#aaf-import-info") == "Starts at 00:00:00:00, 25 fps. Media files: 1, 1 of them in the AAF file.");
	click(app, "#aaf-import-cursor");
	click(app, "#aaf-import-ok");
	REQUIRE(app.waitUntil([&] { return !open("#aaf-import-dialog"); }));
	Json project = app.call("project.get");
	REQUIRE(project.at("audioEvents").size() == 4);
	CHECK(project.at("audioEvents")[2].at("position") == 60000);
	CHECK(project.at("audioEvents")[3].at("position") == 108000);
	CHECK(project.at("audioEvents")[3].at("volume") == -144.0);

	// A file that starts at 01:00:00:00 into a project that starts an hour later: at Relative Position the events are
	// as far from the project's start as from the file's; at Absolute Position the project's start moves back to
	// the earliest imported timecode and the timeline shifts later.
	const std::filesystem::path hour = dir.path() / "hour.aaf";
	app.call("project.set", {{"startTime", 3600.0}});
	app.call("aafFile.export", {{"file", hour.u8string()}, {"tracks", Json::array({track.at("track").at("id")})}});
	app.call("project.set", {{"startTime", 7200.0}});
	choose(hour, "#import-current-project");
	REQUIRE(app.waitUntil([&] { return elements(app, "#aaf-import-dialog .exchange-track").size() == 1; }));
	CHECK(text("#aaf-import-info").find("Starts at 01:00:00:00") == 0);
	click(app, "#aaf-import-relative");
	click(app, "#aaf-import-ok");
	REQUIRE(app.waitUntil([&] { return !open("#aaf-import-dialog"); }));
	project = app.call("project.get");
	REQUIRE(project.at("audioEvents").size() == 5);
	CHECK(project.at("audioEvents")[4].at("position") == 48000);
	choose(hour, "#import-current-project");
	REQUIRE(app.waitUntil([&] { return elements(app, "#aaf-import-dialog .exchange-track").size() == 1; }));
	click(app, "#aaf-import-ok");
	REQUIRE(app.waitUntil([&] { return !open("#aaf-import-dialog"); }));
	project = app.call("project.get");
	REQUIRE(project.at("audioEvents").size() == 6);
	CHECK(std::abs(project.at("startTime").get<double>() - 3601.0) < 1e-6);
	CHECK(project.at("audioEvents")[5].at("position") == 0);

	// Into a new project, after the question about the unsaved changes, there is no position to choose.
	choose(file, "#import-new-project");
	REQUIRE(app.waitUntil([&] { return elements(app, "#discard-changes").size() == 1; }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&] { return elements(app, "#aaf-import-dialog .exchange-track").size() == 1; }));
	CHECK(disabled(app, "#aaf-import-cursor"));
	click(app, "#aaf-import-ok");
	REQUIRE(app.waitUntil([&] { return !open("#aaf-import-dialog"); }));
	project = app.call("project.get");
	REQUIRE(project.at("audioEvents").size() == 2);
	CHECK(project.at("audioEvents")[0].at("position") == 48000);

	// A file that isn't one says so in the dialog.
	choose(kick, "#import-current-project");
	REQUIRE(app.waitUntil([&] { return open("#aaf-import-dialog"); }));
	REQUIRE(app.waitUntil([&] { return disabled(app, "#aaf-import-ok"); }));
	CHECK(text("#aaf-import-message").find("is not an AAF file") != std::string::npos);
	click(app, "#aaf-import-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return !open("#aaf-import-dialog"); }));
}
