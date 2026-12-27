// SPDX-License-Identifier: GPL-3.0-or-later
// REX loops (#479, reference manual pp. 363-364): read from the sample files of the library that decodes them, and
// imported as audio parts with an event for each slice.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/rexfile.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace musictime = gnubase::time;
namespace fs = std::filesystem;

namespace
{
	std::string loopFile(const char* name)
	{
		return (fs::path(GNUBASE_TEST_DATA_DIR) / "../../ext/velociloops/tests/data" / name)
			.lexically_normal()
			.u8string();
	}

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	Json importLoop(Client& client, Json parameters)
	{
		const Json started = run(client, "audioFile.import", std::move(parameters));
		const Json job = test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result");
	}

	// The events of the part with the id, in their order in time.
	std::vector<Json> eventsIn(const Json& project, const Json& part)
	{
		std::vector<Json> events;
		for (const Json& event : project.at("audioEvents"))
			if (event.value("part", Json()) == part)
				events.push_back(event);
		std::sort(events.begin(), events.end(), [](const Json& a, const Json& b)
			{ return a.at("position").get<int64_t>() < b.at("position").get<int64_t>(); });
		return events;
	}
}

TEST_CASE("readRexFile gives a loop's slices with their places in the bar", "[unit]")
{
	CHECK(isRexFile(loopFile("120Stereo.rx2")));
	CHECK(isRexFile(loopFile("120RexTest.rex")));
	CHECK(!isRexFile(loopFile("120Stereo.wav")));
	CHECK(!isRexFile(loopFile("there is no such file.rx2")));

	const RexLoop loop = readRexFile(loopFile("120Stereo.rx2")); // a bar at 120 BPM
	CHECK(loop.sampleRate == 44100.0);
	CHECK(loop.channels == 2);
	CHECK(loop.length == 4 * musictime::g_ticksPerQuarter);
	REQUIRE(loop.slices.size() == 10);
	CHECK(loop.slices[0].position == 0);
	musictime::Samples offset = 0;
	for (size_t i = 0; i < loop.slices.size(); ++i)
	{
		const RexSlice& slice = loop.slices[i];
		CHECK(slice.offset == offset);
		offset += slice.frames;
		CHECK(!slice.muted);
		CHECK(std::any_of(loop.samples.begin() + (slice.offset * 2), loop.samples.begin() + (offset * 2),
			[](float sample) { return std::abs(sample) > 0.01F; }));
		if (i > 0)
			CHECK(slice.position > loop.slices[i - 1].position);
	}
	CHECK(static_cast<musictime::Samples>(loop.samples.size()) == offset * 2);

	const RexLoop old = readRexFile(loopFile("120RexTest.rex"));
	CHECK(old.channels == 1);
	CHECK(old.slices.size() == 10);
	CHECK(isRexFile(loopFile("120RcyTest.rcy")));
	const RexLoop older = readRexFile(loopFile("120RcyTest.rcy"));
	CHECK(older.length == 4 * musictime::g_ticksPerQuarter);
	CHECK(older.slices.size() > 1);
	CHECK_THROWS_AS(readRexFile(loopFile("ErrorCorrupt.rx2")), AudioFileError);
	CHECK_THROWS_AS(readRexFile(loopFile("there is no such file.rx2")), AudioFileError);
}

TEST_CASE("audioFile.import puts a REX loop into an audio part at the project's tempo", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client{engine};
	run(client, "project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}, {"embedMedia", false}});
	run(client, "project.set", {{"tempo", 90.0}});
	const RexLoop loop = readRexFile(loopFile("120Stereo.rx2"));
	const bool musical = GENERATE(false, true);
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", musical ? "musical" : "linear"}})
						   .at("track")
						   .at("id");
	const Json before = run(client, "project.get");
	const Json result = importLoop(client,
		{{"files", {loopFile("120Stereo.rx2"), loopFile("120Mono.rx2")}}, {"track", track}, {"oneTrack", true},
			{"position", 48000}});
	REQUIRE(result.at("events").size() == 2);
	CHECK(fs::is_regular_file(dir.path() / "Audio" / "120Stereo.wav"));

	const musictime::TempoMap tempo(90.0);
	const Json project = run(client, "project.get");
	REQUIRE(project.at("audioParts").size() == 2);
	const auto partOf = [&project](const Json& id)
	{
		return *std::find_if(project.at("audioParts").begin(), project.at("audioParts").end(),
			[&id](const Json& part) { return part.at("id") == id; });
	};
	const Json first = partOf(result.at("events").at(0));
	const Json second = partOf(result.at("events").at(1));
	// Samples and ticks of a place in the project, in the track's time base, to within the rounding of one sample.
	const auto near = [&](const Json& value, musictime::Ticks ticks)
	{
		const double expected = musical ? static_cast<double>(ticks) : tempo.toSeconds(ticks) * 48000.0;
		return std::abs(value.get<double>() - expected) <= (musical ? 60.0 : 1.0);
	};
	const musictime::Ticks start = tempo.toTicks(musictime::Samples{48000}, 48000.0);
	CHECK(first.at("track") == track);
	CHECK(first.at("name") == "120Stereo");
	CHECK(near(first.at("position"), start));
	CHECK(near(first.at("length"), loop.length));
	CHECK(near(second.at("position"), start + loop.length)); // a bar later
	const std::vector<Json> events = eventsIn(project, first.at("id"));
	REQUIRE(events.size() == loop.slices.size());
	for (size_t i = 0; i < events.size(); ++i)
	{
		CHECK(near(events[i].at("position"), start + loop.slices[i].position));
		CHECK(events[i].at("offset") == loop.slices[i].offset);
		CHECK(events[i].at("length") == loop.slices[i].frames);
	}
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("audioParts") == before.at("audioParts"));
	CHECK(run(client, "project.get").at("media") == before.at("media"));
}

TEST_CASE("audioFile.import mutes the events of a REX loop's muted slices", "[integration]")
{
	struct Loop
	{
		const char* name;
		std::vector<size_t> muted; // by the audio that the loop's maker rendered from it, which is silent there
	};
	const auto fixture = GENERATE(Loop{"120GatedMuted.rx2", {0, 4, 6, 9}}, Loop{"120Gated.rx2", {}});
	const test::TempDir dir;
	Engine engine;
	Client client{engine};
	run(client, "project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const Json result = importLoop(client, {{"files", {loopFile(fixture.name)}}});
	const std::vector<Json> events = eventsIn(run(client, "project.get"), result.at("events").at(0));
	std::vector<size_t> muted;
	for (size_t i = 0; i < events.size(); ++i)
		if (events[i].value("mute", false))
			muted.push_back(i);
	CHECK(muted == fixture.muted);

	const RexLoop all = readRexFile(loopFile("120AllMuted.rx2"));
	CHECK(std::all_of(all.slices.begin(), all.slices.end(), [](const RexSlice& slice) { return slice.muted; }));
}

TEST_CASE("audioFile.import leaves a REX loop as it is with convert and splitChannels, and out of the tracks with "
		  "clipsOnly",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client{engine};
	run(client, "project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const RexLoop loop = readRexFile(loopFile("120Stereo.rx2")); // at 44.1 kHz, the project at 48
	const bool clipsOnly = GENERATE(false, true);
	const Json result = importLoop(client,
		{{"files", {loopFile("120Stereo.rx2")}}, {"convert", true}, {"splitChannels", true}, {"clipsOnly", clipsOnly}});

	const auto reader = AudioFileReader::open((dir.path() / "Audio" / "120Stereo.wav").u8string());
	CHECK(reader->info().sampleRate == 44100.0);
	CHECK(reader->info().channels == 2);
	std::vector<float> samples(loop.samples.size());
	REQUIRE(reader->info().frames == static_cast<musictime::Samples>(samples.size() / 2));
	REQUIRE(reader->read(samples.data(), samples.size() / 2) == samples.size() / 2);
	CHECK(samples == loop.samples);

	const Json project = run(client, "project.get");
	CHECK(project.at("media").size() == 1);
	CHECK(project.at("clips").size() == 1);
	CHECK(project.at("tracks").size() == (clipsOnly ? 0 : 1));
	CHECK(project.at("audioParts").size() == (clipsOnly ? 0 : 1));
	CHECK(project.at("audioEvents").size() == (clipsOnly ? 0 : loop.slices.size()));
	CHECK(result.at("events").size() == (clipsOnly ? 0 : 1));
}

TEST_CASE("audioFile.import starts the slices of a REX loop tagged as drums or effects Independent", "[integration]")
{
	const test::TempDir dir;
	const fs::path loops = dir.path() / "loops";
	fs::create_directories(loops);
	fs::copy_file(loopFile("120Stereo.rx2"), loops / "Drums.rx2");
	fs::copy_file(loopFile("120Mono.rx2"), loops / "Bass.rx2");
	Engine engine;
	Client client{engine};
	run(client, "project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const Json scan = run(client, "mediaLibrary.scan", {{"folder", loops.u8string()}});
	const Json scanned = test::waitForJob(client, scan.at("job").at("id").get<uint64_t>());
	REQUIRE(scanned.at("state") == "done");
	run(client, "mediaLibrary.setAttributes",
		{{"files", {(loops / "Drums.rx2").u8string()}}, {"attributes", {{"category", "Drum&Percussion"}}}});
	const Json result =
		importLoop(client, {{"files", {(loops / "Drums.rx2").u8string(), (loops / "Bass.rx2").u8string()}}});
	REQUIRE(result.at("events").size() == 2);
	const Json project = run(client, "project.get");
	const std::vector<Json> tagged = eventsIn(project, result.at("events").at(0));
	const std::vector<Json> untagged = eventsIn(project, result.at("events").at(1));
	REQUIRE(tagged.size() > 1);
	REQUIRE(untagged.size() > 1);
	for (const Json& event : tagged)
		CHECK(event.at("globalTranspose") == "independent");
	for (const Json& event : untagged)
		CHECK(event.at("globalTranspose") == "follow");
}

TEST_CASE("audioEvent.add puts an event into an audio part of its track only", "[integration]")
{
	Engine engine;
	Client client{engine};
	const test::TempDir dir;
	const fs::path file = dir.path() / "tone.wav";
	test::writeWav(file, {std::vector<float>(1000, 0.5F), 1, 48000});
	const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json other = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json part =
		run(client, "audioPart.add", {{"track", track}, {"position", 100}, {"length", 500}}).at("part").at("id");
	const Json event =
		run(client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 200}, {"part", part}});
	CHECK(event.at("event").at("part") == part);
	CHECK(!client.call("audioEvent.add", {{"track", other}, {"clip", clip}, {"position", 200}, {"part", part}}).ok());
	CHECK(!client.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 200}, {"part", 9999}}).ok());
}
