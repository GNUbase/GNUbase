// SPDX-License-Identifier: GPL-3.0-or-later
// REX loops (#479, reference manual pp. 363-364): read from the sample files of the library that decodes them,
// imported as audio parts with an event for each slice, and previewed as their slices at the loop's own tempo
// (#196, pp. 783-785), with the previewer's speed, transpose and tempo options on other files.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/rexfile.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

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
using Catch::Matchers::ContainsSubstring;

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

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		REQUIRE_FALSE(result.ok());
		return result.error;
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

TEST_CASE("audition.start plays a REX loop's slices at the loop's own tempo", "[integration]")
{
	const std::string file = loopFile("120Stereo.rx2"); // a bar at 120 BPM, 44.1 kHz, stereo
	const RexLoop loop = readRexFile(file);
	REQUIRE(loop.tempo == 120.0);
	REQUIRE(loop.slices.size() == 10);
	const double secondsPerTick = 60.0 / (loop.tempo * musictime::g_ticksPerQuarter);
	const int64_t length = std::llround(static_cast<double>(loop.length) * secondsPerTick * loop.sampleRate);
	CHECK(length == 88200); // two seconds

	Engine engine;
	Client client(engine);
	run(client, "project.set", {{"sampleRate", 44100}});
	run(client, "audio.setDevice",
		{{"sampleRate", 44100}, {"blockSize", 100}, {"inputChannels", 0}, {"captureSeconds", 4}});
	CHECK(run(client, "audition.start", {{"file", file}, {"position", 0}, {"end", length * 10}}).at("file") == file);
	run(client, "audio.render", {{"frames", length + 2000}});
	CHECK(run(client, "audition.stop").at("mode") == "off");

	const auto output = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", length + 2000}})
							.at("samples")
							.get<std::vector<float>>();
	REQUIRE(output.size() == static_cast<size_t>(length + 2000));
	// Each slice plays at its place in the bar, where the import places it: the loop's decoded audio there. Where
	// slices overlap, the later one is in front and the earlier one stops, as the imported events play.
	std::vector<float> expected(static_cast<size_t>(length), 0.0F);
	for (size_t i = 0; i < loop.slices.size(); ++i)
	{
		const RexSlice& slice = loop.slices[i];
		if (slice.muted)
			continue;
		const int64_t start = std::llround(static_cast<double>(slice.position) * secondsPerTick * 44100.0);
		const int64_t span = std::llround(static_cast<double>(slice.frames) * 44100.0 / loop.sampleRate);
		int64_t next = length;
		for (size_t j = i + 1; j < loop.slices.size(); ++j)
			if (!loop.slices[j].muted)
			{
				next = std::llround(static_cast<double>(loop.slices[j].position) * secondsPerTick * 44100.0);
				break;
			}
		for (int64_t k = 0; k < span && start + k < next && start + k < length; ++k)
			expected[static_cast<size_t>(start + k)] = loop.samples[static_cast<size_t>(slice.offset + k) * 2];
	}
	size_t wrong = 0;
	for (int64_t at = 0; at < length; ++at)
		if (std::abs(output[static_cast<size_t>(at)] - expected[static_cast<size_t>(at)]) >= 1e-4F && wrong++ < 5)
			UNSCOPED_INFO("at " << at << ": " << output[static_cast<size_t>(at)] << " instead of "
								<< expected[static_cast<size_t>(at)]);
	CHECK(wrong == 0);
	// Past the loop's own length, nothing plays.
	for (int64_t at = length; at < length + 2000; ++at)
		CHECK(output[static_cast<size_t>(at)] == 0.0f);

	// The previewer's tempo options don't apply to a loop: it plays at its own tempo.
	CHECK_THAT(reject(client, "audition.start", {{"file", file}, {"position", 0}, {"speed", 2.0}}),
		ContainsSubstring("own tempo"));
	CHECK_THAT(reject(client, "audition.start", {{"file", file}, {"position", 0}, {"transpose", 3.0}}),
		ContainsSubstring("own tempo"));
	CHECK_THAT(
		reject(client, "audition.start", {{"file", file}, {"position", 0}, {"linkTempo", true}, {"fileTempo", 90}}),
		ContainsSubstring("own tempo"));
}

TEST_CASE(
	"audition.start plays a file at another speed, transposed, and stretched to the project's tempo", "[integration]")
{
	const test::TempDir dir;
	const fs::path file = dir.path() / "tone.wav";
	// A 440 Hz sine, one second, mono.
	const int64_t frames = 48000;
	std::vector<float> samples(static_cast<size_t>(frames));
	for (int64_t i = 0; i < frames; ++i)
		samples[static_cast<size_t>(i)] =
			static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * static_cast<double>(i) / 48000.0));
	test::writeWav(file, {samples, 1, 48000});

	Engine engine;
	Client client(engine);
	run(client, "project.set", {{"sampleRate", 48000}, {"tempo", 120.0}});
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 100}, {"inputChannels", 0}, {"captureSeconds", 30}});

	// The last frame that sounds: half speed makes the file twice as long, double speed half as long. Each render
	// appends to the device's capture, so each one reads from where the one before ended.
	const auto capturedAt = [&] { return run(client, "audio.get").at("capturedFrames").get<int64_t>(); };
	const auto lastSounding = [&](const Json& parameters)
	{
		const int64_t at = capturedAt();
		run(client, "audition.start", parameters);
		run(client, "audio.render", {{"frames", 100000}});
		run(client, "audition.stop");
		const auto output = run(client, "audio.capture", {{"channel", 0}, {"start", at}, {"frames", 100000}})
								.at("samples")
								.get<std::vector<float>>();
		int64_t last = -1;
		for (size_t i = 0; i < output.size(); ++i)
			if (output[i] != 0.0f)
				last = static_cast<int64_t>(i);
		return last;
	};
	const Json plain = {{"file", file.u8string()}, {"position", 0}, {"end", frames * 10}};
	CHECK(std::abs(lastSounding(plain) - frames) < 2000);

	// The frequency of what plays, with extra parameters, from a later part of the output.
	const auto frequency = [&](const Json& extra, int64_t from = 4800, int64_t span = 38400)
	{
		Json parameters = plain;
		for (const auto& [key, value] : extra.items())
			parameters[key] = value;
		const int64_t at = capturedAt();
		run(client, "audition.start", parameters);
		run(client, "audio.render", {{"frames", 48000}});
		run(client, "audition.stop");
		const auto output = run(client, "audio.capture", {{"channel", 0}, {"start", at + from}, {"frames", span}})
								.at("samples")
								.get<std::vector<float>>();
		size_t crossings = 0;
		for (size_t i = 1; i < output.size(); ++i)
			if ((output[i - 1] < 0.0f) != (output[i] < 0.0f))
				++crossings;
		return static_cast<double>(crossings) / 2.0 * 48000.0 / static_cast<double>(span);
	};

	// Half and Double Speed stretch the time and keep the pitch (p. 785); the tape-style speed keeps its pitch shift
	// for Tapemachine Style.
	const auto withPlain = [&](const Json& extra)
	{
		Json parameters = plain;
		for (const auto& [key, value] : extra.items())
			parameters[key] = value;
		return parameters;
	};
	const Json half = withPlain({{"speed", 0.5}, {"keepPitch", true}});
	const Json doubleSpeed = withPlain({{"speed", 2.0}, {"keepPitch", true}});
	CHECK(std::abs(lastSounding(half) - (frames * 2)) < 3000);
	CHECK(std::abs(lastSounding(doubleSpeed) - (frames / 2)) < 2000);
	CHECK(std::abs(frequency(half) - 440.0) < 60.0);
	CHECK(std::abs(frequency(doubleSpeed, 2400, 16000) - 440.0) < 60.0);
	CHECK(std::abs(frequency(Json{{"speed", 0.5}}) - 220.0) < 40.0);
	CHECK(std::abs(frequency(Json{{"speed", 2.0}}, 2400, 16000) - 880.0) < 80.0);

	// Transpose shifts the pitch without changing the length: 440 Hz by an octave up is about 880 Hz.
	CHECK(std::abs(frequency(Json{{"transpose", 0.0}}) - 440.0) < 30.0);
	CHECK(std::abs(frequency(Json{{"transpose", 12.0}}) - 880.0) < 60.0);
	CHECK(std::abs(frequency(Json{{"transpose", -12.0}}) - 220.0) < 30.0);

	// Link to Project Tempo stretches the file from its own tempo to the project's: a file at 60 BPM in a project
	// at 120 BPM plays twice as fast, so half as long. Without a file tempo of its own the project's tempo stretches
	// nothing.
	const Json linked = {
		{"file", file.u8string()}, {"position", 0}, {"end", frames * 10}, {"linkTempo", true}, {"fileTempo", 60.0}};
	CHECK(std::abs(lastSounding(linked) - (frames / 2)) < 2000);
	const Json linkedWithoutTempo = {
		{"file", file.u8string()}, {"position", 0}, {"end", frames * 10}, {"linkTempo", true}};
	CHECK(std::abs(lastSounding(linkedWithoutTempo) - frames) < 2000);

	// Out of range and missing values are refused.
	CHECK_THAT(reject(client, "audition.start", {{"file", file.u8string()}, {"position", 0}, {"speed", 0.1}}),
		ContainsSubstring("speed must be"));
	CHECK_THAT(reject(client, "audition.start", {{"file", file.u8string()}, {"position", 0}, {"transpose", 30.0}}),
		ContainsSubstring("transpose must be"));
	CHECK_THAT(reject(client, "audition.start", {{"media", 999}, {"position", 0}, {"speed", 2.0}}),
		ContainsSubstring("no media file 999"));
}

TEST_CASE("audition.start stretches a file to the project tempo at the cursor", "[integration]")
{
	const test::TempDir dir;
	const fs::path file = dir.path() / "tone.wav";
	const int64_t frames = 48000;
	test::writeWav(file, {std::vector<float>(static_cast<size_t>(frames), 0.25F), 1, 48000});

	Engine engine;
	Client client(engine);
	run(client, "project.set", {{"sampleRate", 48000}, {"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 60.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", musictime::g_ticksPerQuarter}, {"bpm", 120.0}, {"ramp", false}});
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 100}, {"inputChannels", 0}, {"captureSeconds", 30}});
	const auto lastSounding = [&](const Json& parameters)
	{
		const int64_t at = run(client, "audio.get").at("capturedFrames").get<int64_t>();
		run(client, "audition.start", parameters);
		run(client, "audio.render", {{"frames", 100000}});
		run(client, "audition.stop");
		const auto output = run(client, "audio.capture", {{"channel", 0}, {"start", at}, {"frames", 100000}})
								.at("samples")
								.get<std::vector<float>>();
		int64_t last = -1;
		for (size_t i = 0; i < output.size(); ++i)
			if (output[i] != 0.0f)
				last = static_cast<int64_t>(i);
		return last;
	};
	const Json linked = {
		{"file", file.u8string()}, {"position", 0}, {"end", frames * 10}, {"linkTempo", true}, {"fileTempo", 60.0}};
	// At the project start the tempo is 60 BPM, the file's own: nothing is stretched.
	CHECK(std::abs(lastSounding(linked) - frames) < 2000);
	// One quarter later, at one second, the tempo is 120 BPM: the file plays twice as fast.
	run(client, "transport.locate", {{"position", 48000}});
	CHECK(std::abs(lastSounding(linked) - (frames / 2)) < 2000);
	// A file without a tempo of its own matches the project's at the cursor.
	const Json untagged = {{"file", file.u8string()}, {"position", 0}, {"end", frames * 10}, {"linkTempo", true}};
	CHECK(std::abs(lastSounding(untagged) - frames) < 2000);
}

TEST_CASE("audition.setLevel changes the level of what plays without restarting it", "[integration]")
{
	const test::TempDir dir;
	const fs::path file = dir.path() / "take.wav";
	test::writeWav(file, {std::vector<float>(96000, 0.25F), 1, 48000});

	Engine engine;
	Client client(engine);
	run(client, "project.set", {{"sampleRate", 48000}});
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 100}, {"inputChannels", 0}, {"captureSeconds", 4}});
	run(client, "audition.start", {{"file", file.u8string()}, {"position", 0}, {"level", 1.0}});
	run(client, "audio.render", {{"frames", 48000}});
	CHECK(run(client, "audition.setLevel", {{"level", 0.5}}).at("mode") == "play");
	run(client, "audio.render", {{"frames", 100}});   // the first block ramps the level
	run(client, "audio.render", {{"frames", 47900}}); // then it plays at the new level
	run(client, "audition.stop");
	const auto output = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 96000}})
							.at("samples")
							.get<std::vector<float>>();
	REQUIRE(output.size() == 96000);
	// The first half plays at the level it started with, the second at the new one, from where it was.
	float first = 0.0F;
	float second = 0.0F;
	for (size_t i = 0; i < 48000; ++i)
	{
		first = std::max(first, std::abs(output[i]));
		if (i >= 100)
			second = std::max(second, std::abs(output[48000 + i]));
	}
	CHECK(std::abs(first - 0.25F) < 1e-4);
	CHECK(std::abs(second - 0.125F) < 1e-4);
	// The change runs from the old level to the new one over the first block instead of jumping.
	CHECK(output[48000] < 0.25F);
	CHECK(output[48000] > 0.245F);
	for (size_t i = 1; i < 100; ++i)
		CHECK(output[48000 + i] <= output[48000 + i - 1] + 1e-6F);
	CHECK(std::abs(output[48099] - 0.125F) < 1e-5F);
	// Out of range, and nothing playing, are refused or do nothing.
	CHECK_THAT(reject(client, "audition.setLevel", {{"level", 2.0}}), ContainsSubstring("level"));
	CHECK(run(client, "audition.setLevel", {{"level", 0.5}}).at("mode") == "off");
}
