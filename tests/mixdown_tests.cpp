// SPDX-License-Identifier: GPL-3.0-or-later
// Exporting audio mixdowns (#115, docs/features/mixdown.md): mixdown.export and mixdown.quickExport.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;

namespace
{
	namespace fs = std::filesystem;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		// Some commands can take longer than the client's default 10 s under sanitizers.
		const Result result = client.call(command, std::move(parameters), std::chrono::seconds(60));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		if (result.value.contains("job") &&
			(command == "track.freeze" || command == "track.renderInPlace" || command == "mixdown.export" ||
				command == "mixdown.quickExport"))
		{
			const Json job = gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		if (result.ok() && result.value.contains("job"))
		{
			const Json job = gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "failed");
			return job.at("error").get<std::string>();
		}
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	struct Read
	{
		AudioFileInfo info;
		std::vector<float> samples; // interleaved
	};

	Read readFile(const std::string& path)
	{
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
		Read result{reader->info(), {}};
		result.samples.resize(static_cast<size_t>(result.info.frames * result.info.channels));
		REQUIRE(reader->read(result.samples.data(), static_cast<size_t>(result.info.frames)) ==
			static_cast<size_t>(result.info.frames));
		return result;
	}

	// Where two sample sequences first differ, or -1 if they are the same.
	int64_t firstDifference(const std::vector<float>& actual, const std::vector<float>& expected)
	{
		const size_t common = std::min(actual.size(), expected.size());
		for (size_t i = 0; i < common; ++i)
			if (actual[i] != expected[i])
			{
				UNSCOPED_INFO("sample " << i << " is " << actual[i] << " instead of " << expected[i]);
				return static_cast<int64_t>(i);
			}
		if (actual.size() != expected.size())
		{
			UNSCOPED_INFO(actual.size() << " samples instead of " << expected.size());
			return static_cast<int64_t>(common);
		}
		return -1;
	}

	float peakOf(const std::vector<float>& samples)
	{
		float peak = 0.0f;
		for (const float sample : samples)
			peak = std::max(peak, std::abs(sample));
		return peak;
	}

	// A project with stereo audio tracks that play a stereo ramp, every sample different, through the main mix.
	class Session
	{
	public:
		Session()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			gnubase::test::Audio audio;
			audio.channels = 2;
			for (int frame = 0; frame < 6000; ++frame)
				for (int c = 0; c < 2; ++c)
					audio.samples.push_back((c == 0 ? 1.0f : -1.0f) * static_cast<float>(frame + 1) / 8192.0f);
			const fs::path file = media.path() / "ramp.wav";
			gnubase::test::writeWav(file, audio);
			const Json added = run(client, "media.add", {{"path", file.u8string()}});
			clip = run(client, "clip.add", {{"media", added.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
		}

		// A track with the ramp at position, length frames of it; returns its channel.
		ObjectId addTrack(const std::string& name, int64_t position, int64_t length = 6000)
		{
			const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
			const auto track = added.at("track").at("id").get<ObjectId>();
			run(client, "track.set", {{"track", track}, {"name", name}});
			run(client, "audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", position}, {"offset", 0}, {"length", length}});
			return added.at("channel").at("id").get<ObjectId>();
		}

		Json exportMixdown(Json parameters)
		{
			parameters["folder"] = folder.path().u8string();
			if (!parameters.contains("name"))
				parameters["name"] = "mix";
			return run(client, "mixdown.export", std::move(parameters));
		}

		std::string exportedFile(Json parameters)
		{
			const Json result = exportMixdown(std::move(parameters));
			REQUIRE(result.at("files").size() == 1);
			return result.at("files").at(0).at("path").get<std::string>();
		}

		Engine engine;
		Client client{engine};
		gnubase::test::TempDir media;
		gnubase::test::TempDir folder;
		ObjectId clip = 0;
	};

	// What an offline render of the main mix gives from start, interleaved.
	std::vector<float> rendered(Session& project, int64_t start, int64_t frames)
	{
		run(project.client, "transport.locate", {{"position", start}});
		run(project.client, "transport.play");
		run(project.client, "audio.render", {{"frames", frames}});
		run(project.client, "transport.stop");
		const Json parameters = {{"start", 0}, {"frames", frames}};
		Json left = parameters;
		left["channel"] = 0;
		Json right = parameters;
		right["channel"] = 1;
		const auto l = run(project.client, "audio.capture", left).at("samples").get<std::vector<float>>();
		const auto r = run(project.client, "audio.capture", right).at("samples").get<std::vector<float>>();
		std::vector<float> interleaved;
		for (size_t i = 0; i < l.size(); ++i)
		{
			interleaved.push_back(l[i]);
			interleaved.push_back(r[i]);
		}
		return interleaved;
	}
}

TEST_CASE("an exported mixdown is bit-identical to an offline render of the same range", "[integration]")
{
	Session exported;
	exported.addTrack("Ramp", 1000);
	run(exported.client, "transport.locate", {{"position", 777}});
	const Json result = exported.exportMixdown({{"start", 1500}, {"end", 4500}, {"sampleFormat", "float32"}});
	REQUIRE(result.at("files").size() == 1);
	const Json& file = result.at("files").at(0);
	CHECK_THAT(file.at("path").get<std::string>(), EndsWith("mix.wav"));
	CHECK(file.at("frames") == 3000);
	const Read read = readFile(file.at("path").get<std::string>());
	CHECK(read.info.format == AudioFormat::Wav);
	CHECK(read.info.sampleFormat == SampleFormat::Float32);
	CHECK(read.info.channels == 2);
	CHECK(read.info.sampleRate == 48000.0);

	Session offline;
	offline.addTrack("Ramp", 1000);
	const std::vector<float> expected = rendered(offline, 1500, 3000);
	CHECK(peakOf(expected) > 0.4f);
	CHECK(firstDifference(read.samples, expected) == -1);

	// The transport is back where it was.
	const Json transport = run(exported.client, "transport.get");
	CHECK(transport.at("position") == 777);
	CHECK(transport.at("playing") == false);
}

TEST_CASE("an inverted audio event exports its audio with the opposite sign", "[integration]")
{
	// Invert Phase (reference manual pp. 276-277, #2178).
	Session plain;
	plain.addTrack("Ramp", 1000);
	const std::vector<float> expected =
		readFile(plain.exportedFile({{"start", 1000}, {"end", 7000}, {"sampleFormat", "float32"}})).samples;
	REQUIRE(peakOf(expected) > 0.4F);

	Session inverted;
	inverted.addTrack("Ramp", 1000);
	const Json events = run(inverted.client, "project.get").at("audioEvents");
	REQUIRE(events.size() == 1);
	run(inverted.client, "event.set", {{"events", {events[0].at("id")}}, {"invertPhase", true}});
	const std::vector<float> flipped =
		readFile(inverted.exportedFile({{"start", 1000}, {"end", 7000}, {"sampleFormat", "float32"}})).samples;
	std::vector<float> negated = expected;
	for (float& sample : negated)
		sample = -sample;
	CHECK(firstDifference(flipped, negated) == -1);

	// Two events playing the same audio, one of them inverted: every sample cancels out.
	Session pairs;
	pairs.addTrack("Ramp", 1000);
	pairs.addTrack("Ramp too", 1000);
	Json both = run(pairs.client, "project.get").at("audioEvents");
	REQUIRE(both.size() == 2);
	run(pairs.client, "event.set", {{"events", {both[1].at("id")}}, {"invertPhase", true}});
	CHECK(peakOf(readFile(pairs.exportedFile({{"start", 1000}, {"end", 7000}, {"sampleFormat", "float32"}})).samples) ==
		0.0F);
	run(pairs.client, "history.undo");
	CHECK(peakOf(readFile(pairs.exportedFile({{"start", 1000}, {"end", 7000}, {"sampleFormat", "float32"}})).samples) >
		0.4F);
}

TEST_CASE("a mixdown exports the main mix without the listen dim and the listen bus", "[integration]")
{
	// Listening (docs/features/solo-mute-listen.md) changes what the device plays, not what is exported.
	Session exported;
	exported.addTrack("Ramp", 1000);
	const ObjectId listening = exported.addTrack("Other", 2000);
	run(exported.client, "channel.set", {{"channel", listening}, {"listen", true}});
	const std::string path = exported.exportedFile({{"start", 0}, {"end", 6000}, {"sampleFormat", "float32"}});

	Session offline;
	offline.addTrack("Ramp", 1000);
	offline.addTrack("Other", 2000);
	const std::vector<float> expected = rendered(offline, 0, 6000);
	CHECK(peakOf(expected) > 0.4f);
	CHECK(firstDifference(readFile(path).samples, expected) == -1);
}

TEST_CASE("a mixdown has no click, though the metronome switch is on", "[integration]")
{
	Session exported;
	exported.addTrack("Ramp", 1000);
	run(exported.client, "transport.set", {{"metronome", true}});
	const std::string path = exported.exportedFile({{"start", 0}, {"end", 6000}, {"sampleFormat", "float32"}});
	CHECK(run(exported.client, "transport.get").at("metronome") == true);

	Session offline;
	offline.addTrack("Ramp", 1000);
	CHECK(firstDifference(readFile(path).samples, rendered(offline, 0, 6000)) == -1);
}

TEST_CASE("a mixdown starts without what still rings from playback", "[integration]")
{
	// Stopped within the click that bar 1 starts with, a beep of 50 ms: the private render has processors of its own,
	// which don't ring with what the live ones played (#747).
	Session exported;
	exported.addTrack("Ramp", 1000);
	run(exported.client, "transport.set", {{"metronome", true}});
	run(exported.client, "transport.play");
	run(exported.client, "audio.render", {{"frames", 128}});
	run(exported.client, "transport.stop");
	const std::string path = exported.exportedFile({{"start", 0}, {"end", 6000}, {"sampleFormat", "float32"}});

	Session offline;
	offline.addTrack("Ramp", 1000);
	CHECK(firstDifference(readFile(path).samples, rendered(offline, 0, 6000)) == -1);
}

TEST_CASE("a mixdown exports the locator range, and a file per channel", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const ObjectId drums = project.addTrack("Drums", 2000);
	run(project.client, "transport.set",
		{{"left", 1000}, {"right", 5000}, {"cycle", true}, {"preRoll", true}, {"preRollAmount", 500}});
	const Json result =
		project.exportMixdown({{"name", "stems"}, {"channels", {bass, drums}}, {"sampleFormat", "float32"}});
	REQUIRE(result.at("files").size() == 2);
	CHECK_THAT(result.at("files").at(0).at("path").get<std::string>(), EndsWith("stems - Bass.wav"));
	CHECK(result.at("files").at(0).at("channel") == bass);
	CHECK_THAT(result.at("files").at(1).at("path").get<std::string>(), EndsWith("stems - Drums.wav"));
	const Read bassFile = readFile(result.at("files").at(0).at("path").get<std::string>());
	const Read drumsFile = readFile(result.at("files").at(1).at("path").get<std::string>());
	CHECK(bassFile.info.frames == 4000);

	// A channel's file is what the main mix plays with the other channel muted. Mute glides over 5 ms, so 512 frames
	// play first.
	run(project.client, "channel.set", {{"channel", drums}, {"mute", true}});
	run(project.client, "audio.render", {{"frames", 512}});
	CHECK(firstDifference(readFile(project.exportedFile({{"name", "bass alone"}, {"sampleFormat", "float32"}})).samples,
			  bassFile.samples) == -1);
	run(project.client, "channel.set", {{"channel", drums}, {"mute", false}});
	run(project.client, "channel.set", {{"channel", bass}, {"mute", true}});
	run(project.client, "audio.render", {{"frames", 512}});
	CHECK(
		firstDifference(readFile(project.exportedFile({{"name", "drums alone"}, {"sampleFormat", "float32"}})).samples,
			drumsFile.samples) == -1);
	CHECK(run(project.client, "transport.get").at("cycle") == true);
}

TEST_CASE("a mixdown is written as WAV, AIFF or FLAC in their sample formats", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const Json range = {{"start", 0}, {"end", 3000}};
	Json parameters = range;
	parameters["sampleFormat"] = "float32";
	const Read reference = readFile(project.exportedFile(parameters));

	struct Case
	{
		const char* format;
		const char* sampleFormat;
		AudioFormat expected;
		SampleFormat expectedSamples;
		const char* extension;
	};
	for (const Case& item : {Case{"wav", "int16", AudioFormat::Wav, SampleFormat::Int16, ".wav"},
			 Case{"wav", "float64", AudioFormat::Wav, SampleFormat::Float64, ".wav"},
			 Case{"aiff", "int24", AudioFormat::Aiff, SampleFormat::Int24, ".aif"},
			 Case{"flac", "int16", AudioFormat::Flac, SampleFormat::Int16, ".flac"},
			 Case{"flac", "int24", AudioFormat::Flac, SampleFormat::Int24, ".flac"}})
	{
		INFO(item.format << " " << item.sampleFormat);
		parameters = range;
		parameters["format"] = item.format;
		parameters["sampleFormat"] = item.sampleFormat;
		const std::string path = project.exportedFile(parameters);
		CHECK_THAT(path, EndsWith(item.extension));
		const Read read = readFile(path);
		CHECK(read.info.format == item.expected);
		CHECK(read.info.sampleFormat == item.expectedSamples);
		CHECK(read.info.frames == 3000);
		REQUIRE(read.samples.size() == reference.samples.size());
		const float step = item.expectedSamples == SampleFormat::Int16 ? 1.0f / 32768.0f : 1.0f / 8388608.0f;
		float error = 0.0f;
		for (size_t i = 0; i < read.samples.size(); ++i)
			error = std::max(error, std::abs(read.samples[i] - reference.samples[i]));
		CHECK(error <= step);
	}
	// The default is a 24-bit WAV file.
	const Read standard = readFile(project.exportedFile(range));
	CHECK(standard.info.format == AudioFormat::Wav);
	CHECK(standard.info.sampleFormat == SampleFormat::Int24);
}

TEST_CASE("a mixdown's Broadcast Wave chunk takes the preferences' strings by default (#580)", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	run(project.client, "settings.set",
		{{"values", {{"audio.broadcastDescription", "Session one"}, {"audio.broadcastReference", "REF-0042"}}}});
	run(project.client, "project.set", {{"startTime", 3600.0}});
	CHECK(!readFile(project.exportedFile({{"start", 0}, {"end", 1000}})).info.broadcast.has_value());
	// The author given, cut to its 32 bytes; at 96 kHz the time reference counts the file's samples.
	const Read read = readFile(project.exportedFile({{"start", 48000}, {"end", 49000}, {"sampleRate", 96000},
		{"broadcastWave", {{"author", std::string(40, 'a')}}}}));
	REQUIRE(read.info.broadcast.has_value());
	const BroadcastInfo info = read.info.broadcast.value_or(BroadcastInfo{});
	CHECK(info.description == "Session one");
	CHECK(info.originator == std::string(32, 'a'));
	CHECK(info.originatorReference == "REF-0042");
	CHECK(info.originationDate.size() == 10);
	CHECK(info.originationTime.size() == 8);
	CHECK(info.timeReference == 3601ULL * 96000); // the project starts at 1:00:00, the file 1 s later
}

TEST_CASE("a mixdown converts the sample rate, dithers and normalizes", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);

	const Read converted = readFile(
		project.exportedFile({{"start", 0}, {"end", 3000}, {"sampleRate", 44100}, {"sampleFormat", "float32"}}));
	CHECK(converted.info.sampleRate == 44100.0);
	CHECK(converted.info.frames == Resampler::outputLength(3000, 48000.0, 44100.0));

	const Json range = {{"start", 0}, {"end", 3000}, {"sampleFormat", "int16"}};
	const Read plain = readFile(project.exportedFile(range));
	Json dithered = range;
	dithered["dither"] = true;
	const Read first = readFile(project.exportedFile(dithered));
	const Read second = readFile(project.exportedFile(dithered));
	CHECK(firstDifference(first.samples, second.samples) == -1); // the same noise every time
	CHECK(firstDifference(first.samples, plain.samples) >= 0);
	float error = 0.0f;
	for (size_t i = 0; i < plain.samples.size(); ++i)
		error = std::max(error, std::abs(first.samples[i] - plain.samples[i]));
	CHECK(error <= 2.0f / 32768.0f);

	const Read loud = readFile(project.exportedFile({{"start", 0}, {"end", 3000}, {"sampleFormat", "float32"}}));
	const Read normalized =
		readFile(project.exportedFile({{"start", 0}, {"end", 3000}, {"sampleFormat", "float32"}, {"normalize", -1.0}}));
	const float gain = std::pow(10.0f, -1.0f / 20.0f) / peakOf(loud.samples);
	CHECK(std::abs(peakOf(normalized.samples) - std::pow(10.0f, -1.0f / 20.0f)) < 1e-6f);
	CHECK(std::abs(normalized.samples[100] - (loud.samples[100] * gain)) < 1e-6f);
}

TEST_CASE("a mixdown takes a unique file name or overwrites", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const Json range = {{"start", 0}, {"end", 1000}};
	const std::string first = project.exportedFile(range);
	const std::string second = project.exportedFile(range);
	CHECK_THAT(second, EndsWith("mix (2).wav"));
	Json overwrite = range;
	overwrite["conflicts"] = "overwrite";
	CHECK(project.exportedFile(overwrite) == first);
	CHECK(std::distance(fs::directory_iterator(project.folder.path()), fs::directory_iterator()) == 2);
}

TEST_CASE("a mixdown refuses what it can't export and leaves no files", "[integration]")
{
	Session project;
	const ObjectId channel = project.addTrack("Ramp", 0);
	CHECK_THAT(reject(project.client, "mixdown.export",
				   {{"folder", project.folder.path().u8string()}, {"name", ""}, {"start", 0}, {"end", 1000}}),
		ContainsSubstring("parameters.name must be at least 1 character"));
	const auto midi = run(project.client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	const auto refuse = [&project](Json parameters)
	{
		parameters["folder"] = (project.folder.path() / "new").u8string(); // which a refusal doesn't create (#725)
		parameters["name"] = "mix";
		return reject(project.client, "mixdown.export", std::move(parameters));
	};
	CHECK_THAT(refuse({{"start", 1000}, {"end", 1000}}), ContainsSubstring("empty"));
	CHECK_THAT(refuse({{"start", 0}, {"end", 1000}, {"channels", {9999}}}), ContainsSubstring("9999"));
	CHECK_THAT(refuse({{"start", 0}, {"end", 1000}, {"channels", {midi}}}), ContainsSubstring("no audio"));
	CHECK_THAT(refuse({{"start", 0}, {"end", 1000}, {"channels", {channel, channel}}}), ContainsSubstring("twice"));
	CHECK_THAT(refuse({{"start", 0}, {"end", 1000}, {"format", "flac"}, {"sampleFormat", "float32"}}),
		ContainsSubstring("FLAC"));
	CHECK_THAT(refuse({{"start", 0}, {"end", 1000}, {"format", "aiff"}, {"sampleFormat", "float64"}}),
		ContainsSubstring("AIFF"));
	CHECK_THAT(refuse({{"start", 0}, {"end", 1000}, {"point", "strip"}}), ContainsSubstring("only channels"));
	CHECK_THAT(refuse({{"start", 0}, {"end", 1000}, {"format", "aiff"}, {"broadcastWave", Json::object()}}),
		ContainsSubstring("WAV files only"));

	// The graph would run at the device's rate and the events at the project's.
	run(project.client, "audio.setDevice",
		{{"sampleRate", 44100}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	CHECK_THAT(refuse({{"start", 0}, {"end", 1000}}), ContainsSubstring("44100 Hz"));
	CHECK_THAT(reject(project.client, "mixdown.quickExport", {{"path", (project.folder.path() / "q.wav").u8string()}}),
		ContainsSubstring("sample rate"));
	CHECK_THAT(
		reject(project.client, "mixdown.quickExport", {{"path", (project.folder.path() / "new" / "q.wav").u8string()}}),
		ContainsSubstring("sample rate"));
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
}

TEST_CASE("a quick export writes the main mix of every event", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 2000, 4800);
	const fs::path path = project.folder.path() / "quick.wav";
	const Json result = run(project.client, "mixdown.quickExport", {{"path", path.u8string()}});
	CHECK(result.at("frames") == 4800);
	const Read quick = readFile(path.u8string());
	CHECK(quick.info.sampleFormat == SampleFormat::Int24);
	CHECK(quick.info.sampleRate == 48000.0);
	CHECK(
		firstDifference(quick.samples, readFile(project.exportedFile({{"start", 2000}, {"end", 6800}})).samples) == -1);

	Session empty;
	CHECK_THAT(reject(empty.client, "mixdown.quickExport", {{"path", path.u8string()}}), ContainsSubstring("events"));
}

TEST_CASE("a quick export keeps the tail of effects", "[integration][slow]")
{
	Session project;
	const ObjectId channel = project.addTrack("Ramp", 0, 4800);
	const Json slot =
		run(project.client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:delay"}}).at("slot").at("id");
	gnubase::test::waitForPlugin(project.client, slot);
	const fs::path path = project.folder.path() / "tail.wav";
	const auto frames = run(project.client, "mixdown.quickExport", {{"path", path.u8string()}}).at("frames");
	CHECK(frames > 4800 + 24000); // at least the first echo, 500 ms on
	CHECK(frames < 4800 + (30 * 48000));
	const Read read = readFile(path.u8string());
	CHECK(std::max(std::abs(read.samples[read.samples.size() - 2]), std::abs(read.samples.back())) > 0.0f);
}

TEST_CASE("a quick export starts with fresh effects and leaves the transport playing", "[integration][slow]")
{
	Session project;
	const ObjectId channel = project.addTrack("Ramp", 0, 4800);
	const Json slot =
		run(project.client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:delay"}}).at("slot").at("id");
	gnubase::test::waitForPlugin(project.client, slot);
	// Playback fills the live delay's lines with echoes, which an export must not start with (#718).
	run(project.client, "transport.play");
	run(project.client, "audio.render", {{"frames", 30000}});
	const fs::path path = project.folder.path() / "quick.wav";
	run(project.client, "mixdown.quickExport", {{"path", path.u8string()}});
	CHECK(run(project.client, "transport.get").at("playing") == true);
	run(project.client, "transport.stop");
	const std::string fresh = project.exportedFile({{"name", "fresh"}, {"start", 0}, {"end", 4800}, {"tail", 30}});
	CHECK(firstDifference(readFile(path.u8string()).samples, readFile(fresh).samples) == -1);
}

TEST_CASE("no external MIDI input reaches an export", "[integration]")
{
	Session project;
	const Json added = run(project.client, "track.add",
		{{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}, {"name", "Synth"}});
	const auto channel = added.at("channel").at("id").get<ObjectId>();
	run(project.client, "channel.set", {{"channel", channel}, {"monitor", true}});
	const Json part = run(
		project.client, "midiPart.add", {{"track", added.at("track").at("id")}, {"position", 0}, {"length", 48000}});
	run(project.client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", 430080}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const std::string without = project.exportedFile({{"name", "without"}, {"start", 0}, {"end", 24000}});

	// A note from the track's MIDI input that the live synth holds, and one that waits for the device's next block
	// (#718): the export hears neither, as with the reference's Deactivate External MIDI Inputs (manual p. 1486).
	const auto inject = [&project, channel](int pitch)
	{
		run(project.client, "midi.inject",
			{{"channel", channel}, {"messages", {{{"position", 0}, {"bytes", {0x90, pitch, 100}}}}}});
	};
	inject(67);
	run(project.client, "audio.render", {{"frames", 4800}});
	const auto live = run(project.client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 4800}})
						  .at("samples")
						  .get<std::vector<float>>();
	REQUIRE(peakOf(live) > 0.0f); // the live synth plays it
	inject(72);
	const std::string with = project.exportedFile({{"name", "with"}, {"start", 0}, {"end", 24000}});
	CHECK(firstDifference(readFile(with).samples, readFile(without).samples) == -1);
}

TEST_CASE("cancelling a background overwrite export keeps the existing file", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const fs::path path = project.folder.path() / "mix.wav";
	gnubase::test::writeWav(path, {{0.75f, -0.75f, 0.5f, -0.5f}, 2, 48000});
	const auto before = readFile(path.u8string()).samples;
	const Json finished = gnubase::test::whileHeld(project.engine, project.client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"conflicts", "overwrite"}, {"start", 0},
			{"end", 6000}},
		[&](uint64_t job) { run(project.client, "job.cancel", {{"job", job}}); });
	CHECK(finished.at("state") == "cancelled");
	CHECK(readFile(path.u8string()).samples == before);
	CHECK(std::distance(fs::directory_iterator(project.folder.path()), fs::directory_iterator()) == 1);
}
