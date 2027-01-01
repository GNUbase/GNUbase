// SPDX-License-Identifier: GPL-3.0-or-later
// Exporting audio mixdowns (#115, docs/features/mixdown.md): mixdown.export and mixdown.quickExport.
#include "engine/audio/meters.h"
#include "engine/audio/mixdown.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/processors/generators.h"
#include "engine/processors/sampler.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/stopandjoin.h"
#include "testutils/testutils.h"

#include <pugixml.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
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

		// Distinct, non-cancelling audio per speaker, routed without format conversion.
		std::pair<ObjectId, ObjectId> addFormatTrack(const std::string& format, float step = 1.0F / 1024.0F)
		{
			const ChannelFormat arrangement = formatFromName(format).value_or(ChannelFormat::None);
			REQUIRE(arrangement != ChannelFormat::None);
			const int channels = channelCount(arrangement);
			gnubase::test::Audio audio;
			audio.channels = channels;
			for (int frame = 0; frame < 6000; ++frame)
				for (int c = 0; c < channels; ++c)
					audio.samples.push_back(
						(static_cast<float>(frame % 127) / 1024.0F) + (static_cast<float>(c + 1) * step));
			const fs::path file = media.path() / "speakers.wav";
			gnubase::test::writeWav(file, audio);
			const Json mediaId = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
			const Json clipId = run(client, "clip.add", {{"media", mediaId}}).at("clip").at("id");
			const auto bus = run(client, "bus.add", {{"direction", "output"}, {"format", format}, {"name", "Speakers"}})
								 .at("bus")
								 .at("id")
								 .get<ObjectId>();
			const Json added = run(client, "track.add",
				{{"type", "audio"}, {"timeBase", "linear"}, {"format", format}, {"name", "Source"}});
			const auto channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"output", bus}});
			run(client, "audioEvent.add",
				{{"track", added.at("track").at("id")}, {"clip", clipId}, {"position", 0}, {"offset", 0},
					{"length", 6000}});
			return {channel, bus};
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

	// What an offline render of the main mix gives from start, interleaved. before: frames rendered before this one,
	// which the capture starts with.
	std::vector<float> rendered(Session& project, int64_t start, int64_t frames, int64_t before = 0)
	{
		run(project.client, "transport.locate", {{"position", start}});
		run(project.client, "transport.play");
		run(project.client, "audio.render", {{"frames", frames}});
		run(project.client, "transport.stop");
		const Json parameters = {{"start", before}, {"frames", frames}};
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

TEST_CASE("an export keeps the head-locked signal's channel when it leaves one out", "[integration]")
{
	// The decoder's side-chain source is a channel of the render's snapshot (pp. 861, 865), by its index: an export
	// that leaves a channel out remaps the others, and the source's index has to follow -- or it names another
	// channel, the decoding one itself or none at all.
	Engine engine;
	Client client{engine};
	const gnubase::test::TempDir media;
	const gnubase::test::TempDir folder;
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 0}, {"outputChannels", 8}, {"captureSeconds", 1}});
	gnubase::test::Audio audio;
	audio.channels = 1;
	for (int frame = 0; frame < 6000; ++frame)
		audio.samples.push_back(
			static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979323846 * 441.0 * frame / 48000.0)));
	const fs::path file = media.path() / "music.wav";
	gnubase::test::writeWav(file, audio);
	const ObjectId clip =
		run(client, "clip.add", {{"media", run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id")}})
			.at("clip")
			.at("id")
			.get<ObjectId>();
	const auto addTrack = [&client, clip](const std::string& name, const std::string& format, bool withClip)
	{
		const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"format", format}});
		run(client, "track.set", {{"track", added.at("track").at("id")}, {"name", name}});
		if (withClip)
			run(client, "audioEvent.add",
				{{"track", added.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"offset", 0},
					{"length", 6000}});
		return std::pair{added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
	};
	// A track the mix doesn't need, before the head-locked signal's: disabled, it plays nowhere into the exported
	// bus, so the export leaves its channel out.
	const auto [guitar, guitarChannel] = addTrack("Guitar", "mono", true);
	run(client, "track.set", {{"track", guitar}, {"enabled", false}});
	const auto [music, musicChannel] = addTrack("Music", "mono", true);
	run(client, "channel.set", {{"channel", musicChannel}, {"output", 0}});
	const ObjectId room = run(client, "bus.add", {{"direction", "output"}, {"format", "5.1"}, {"name", "Room"}})
							  .at("bus")
							  .at("id")
							  .get<ObjectId>();
	const auto [ambi, group] = addTrack("Ambi", "1OA", false);
	run(client, "channel.set", {{"channel", group}, {"output", room}});
	run(client, "channel.set", {{"channel", musicChannel}, {"mute", false}});
	run(client, "channel.set",
		{{"channel", group}, {"decoderSideChain", musicChannel}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	CHECK(guitarChannel != 0);

	// The exported bus carries the head-locked signal on C, a mono source in the middle, and nothing else: the group
	// plays nothing of its own.
	const Json result = run(client, "mixdown.export",
		{{"folder", folder.path().u8string()}, {"name", "room"}, {"channels", {room}}, {"channelMode", "interleaved"},
			{"start", 0}, {"end", 4096}, {"sampleFormat", "float32"}});
	REQUIRE(result.at("files").size() == 1);
	const Read read = readFile(result.at("files").at(0).at("path").get<std::string>());
	REQUIRE(read.info.channels == 6);
	const auto peakOfChannel = [&read](size_t channel)
	{
		float peak = 0.0f;
		for (size_t i = channel; i < read.samples.size(); i += 6)
			peak = std::max(peak, std::abs(read.samples[i]));
		return peak;
	};
	CHECK(peakOfChannel(2) > 0.2f);
	for (const size_t c : {0, 1, 3, 4, 5})
	{
		INFO("channel " << c);
		CHECK(peakOfChannel(c) < 0.01f);
	}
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

TEST_CASE("an export has the bus fader's gain from its first frame (#2950)", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const Json range = {{"start", 3000}, {"end", 5000}, {"sampleFormat", "float32"}};
	const std::vector<float> unity = readFile(project.exportedFile(range)).samples;
	REQUIRE(peakOf(unity) > 0.5f);
	const Json busses = run(project.client, "project.get").at("busses");
	const auto main =
		std::find_if(busses.begin(), busses.end(), [](const Json& bus) { return bus.at("mainMix") == true; });
	REQUIRE(main != busses.end());
	const double volume = GENERATE(-12.0, 6.0);
	INFO("the main mix's fader at " << volume << " dB");
	run(project.client, "bus.set", {{"bus", main->at("id")}, {"volume", volume}});
	std::vector<float> expected = unity;
	for (float& sample : expected)
		sample *= static_cast<float>(std::pow(10.0, volume / 20.0));
	CHECK(firstDifference(readFile(project.exportedFile(range)).samples, expected) == -1);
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

TEST_CASE("mixdown channel mode splits every speaker without changing its samples", "[integration]")
{
	Session project;
	const std::string format = GENERATE("mono", "stereo", "LRS+LFE", "5.1", "7.1");
	const auto [channel, bus] = project.addFormatTrack(format);
	const ChannelFormat arrangement = formatFromName(format).value_or(ChannelFormat::None);
	REQUIRE(arrangement != ChannelFormat::None);
	const auto& layout = speakers(arrangement);
	const Read interleaved = readFile(
		project.exportedFile({{"channels", {bus}}, {"start", 113}, {"end", 4116}, {"sampleFormat", "float32"}}));
	REQUIRE(peakOf(interleaved.samples) > 0.0F);
	const Json files = project
						   .exportMixdown({{"name", "split"}, {"channels", {channel, bus}}, {"start", 113},
							   {"end", 4116}, {"sampleFormat", "float32"}, {"channelMode", "split"}})
						   .at("files");
	REQUIRE(files.size() == layout.size() * 2);
	for (size_t i = 0; i < files.size(); ++i)
	{
		const size_t speaker = i % layout.size();
		const Json& file = files.at(i);
		CHECK(file.at("channel") == (i < layout.size() ? channel : bus));
		CHECK(file.at("speaker") == speakerName(layout[speaker]));
		CHECK_THAT(
			file.at("path").get<std::string>(), EndsWith(std::string("-") + speakerName(layout[speaker]) + ".wav"));
		const Read mono = readFile(file.at("path").get<std::string>());
		CHECK(mono.info.channels == 1);
		CHECK(mono.info.frames == 4003);
		std::vector<float> expected;
		expected.reserve(mono.samples.size());
		for (size_t frame = 0; frame < mono.samples.size(); ++frame)
			expected.push_back(interleaved.samples[(frame * layout.size()) + speaker]);
		CHECK(firstDifference(mono.samples, expected) == -1);
	}
}

TEST_CASE("mixdown channel mode interleaved keeps the default export samples", "[integration]")
{
	Session project;
	project.addFormatTrack("stereo");
	project.addTrack("Ramp", 0);
	const Read original = readFile(project.exportedFile({{"start", 113}, {"end", 4116}, {"sampleFormat", "float32"}}));
	const Read explicitMode = readFile(project.exportedFile(
		{{"start", 113}, {"end", 4116}, {"sampleFormat", "float32"}, {"channelMode", "interleaved"}}));
	CHECK(explicitMode.info.channels == 2);
	CHECK(firstDifference(explicitMode.samples, original.samples) == -1);
}

TEST_CASE("mixdown channel mode mono applies the stereo pan law", "[integration]")
{
	Session project;
	const std::string law = GENERATE("0dB", "-3dB", "-4.5dB", "-6dB", "equalPower");
	run(project.client, "project.set", {{"panLaw", law}});
	const auto [channel, bus] = project.addFormatTrack("stereo");
	const Read stereo =
		readFile(project.exportedFile({{"channels", {bus}}, {"start", 0}, {"end", 1001}, {"sampleFormat", "float32"}}));
	const Read mono = readFile(project.exportedFile(
		{{"channels", {bus}}, {"start", 0}, {"end", 1001}, {"sampleFormat", "float32"}, {"channelMode", "mono"}}));
	CHECK(mono.info.channels == 1);
	const float gain = law == "equalPower" ? static_cast<float>(std::sqrt(0.5))
										   : static_cast<float>(std::pow(10.0, std::stod(law) / 20.0));
	std::vector<float> expected;
	expected.reserve(mono.samples.size());
	for (size_t frame = 0; frame < mono.samples.size(); ++frame)
		expected.push_back((stereo.samples[frame * 2] + stereo.samples[(frame * 2) + 1]) * gain);
	CHECK(firstDifference(mono.samples, expected) == -1);
}

TEST_CASE("mixdown channel mode mono averages surround and preserves mono", "[integration]")
{
	Session project;
	const std::string format = GENERATE("mono", "LRS+LFE", "5.1", "7.1");
	const auto [channel, bus] = project.addFormatTrack(format);
	const Read source = readFile(
		project.exportedFile({{"channels", {channel}}, {"start", 0}, {"end", 1001}, {"sampleFormat", "float32"}}));
	const Read mono = readFile(project.exportedFile(
		{{"channels", {channel}}, {"start", 0}, {"end", 1001}, {"sampleFormat", "float32"}, {"channelMode", "mono"}}));
	CHECK(mono.info.channels == 1);
	std::vector<float> expected;
	for (size_t frame = 0; frame < mono.samples.size(); ++frame)
	{
		float sum = 0.0F;
		for (int c = 0; c < source.info.channels; ++c)
			sum += source.samples[(frame * static_cast<size_t>(source.info.channels)) + static_cast<size_t>(c)];
		expected.push_back(sum * (1.0F / static_cast<float>(source.info.channels)));
	}
	CHECK(firstDifference(mono.samples, expected) == -1);
}

TEST_CASE("mixdown channel mode mono takes the first component of Ambisonics alone", "[integration]")
{
	Session project;
	const std::string format = GENERATE("1OA", "3OA");
	const auto [channel, bus] = project.addFormatTrack(format);
	const Json parameters = {{"channels", {bus}}, {"start", 0}, {"end", 1001}, {"sampleFormat", "float32"}};
	const Read source = readFile(project.exportedFile(parameters));
	Json downmix = parameters;
	downmix["channelMode"] = "mono";
	const Read mono = readFile(project.exportedFile(downmix));
	CHECK(mono.info.channels == 1);
	std::vector<float> expected;
	expected.reserve(mono.samples.size());
	for (size_t frame = 0; frame < mono.samples.size(); ++frame)
		expected.push_back(source.samples[frame * static_cast<size_t>(source.info.channels)]);
	CHECK(peakOf(mono.samples) > 0.0F);
	CHECK(firstDifference(mono.samples, expected) == -1);
}

TEST_CASE("mixdown refuses more channels than a FLAC or an Ogg Vorbis file has before the job starts", "[integration]")
{
	Session project;
	const auto bus = project.addFormatTrack("7.1.4").second;
	const std::string format = GENERATE("flac", "ogg");
	const fs::path folder = project.folder.path() / "new";
	Json parameters = {{"format", format}, {"channels", {bus}}, {"start", 0}, {"end", 1001}, {"name", "mix"},
		{"folder", folder.u8string()}};
	CHECK_THAT(reject(project.client, "mixdown.export", parameters), ContainsSubstring("more than 8 channels"));
	CHECK_THAT(reject(project.client, "mixdown.queueAdd", {{"settings", parameters}}),
		ContainsSubstring("more than 8 channels"));
	CHECK(!fs::exists(folder));
	parameters["channelMode"] = "split";
	CHECK(run(project.client, "mixdown.export", parameters).at("files").size() == 12);
}

TEST_CASE("mixdown channel mode extracts only L and R from surround", "[integration]")
{
	Session project;
	const std::string format = GENERATE("stereo", "LRS+LFE", "5.1", "7.1");
	const auto [channel, bus] = project.addFormatTrack(format);
	const Read source = readFile(
		project.exportedFile({{"channels", {bus}}, {"start", 37}, {"end", 1038}, {"sampleFormat", "float32"}}));
	const Read stereo = readFile(project.exportedFile({{"channels", {bus}}, {"start", 37}, {"end", 1038},
		{"sampleFormat", "float32"}, {"channelMode", "leftRight"}}));
	CHECK(stereo.info.channels == 2);
	CHECK(stereo.info.frames == 1001);
	std::vector<float> expected;
	for (size_t frame = 0; frame < stereo.samples.size() / 2; ++frame)
		for (size_t c = 0; c < 2; ++c)
			expected.push_back(source.samples[(frame * static_cast<size_t>(source.info.channels)) + c]);
	CHECK(firstDifference(stereo.samples, expected) == -1);
}

TEST_CASE("mixdown channel mode validates L and R before creating a folder", "[integration]")
{
	Session project;
	const auto [channel, bus] = project.addFormatTrack("mono");
	const fs::path folder = project.folder.path() / "absent";
	const Result result = project.client.call("mixdown.export",
		{{"folder", folder.u8string()}, {"name", "mix"}, {"channels", {bus}}, {"start", 0}, {"end", 1001},
			{"channelMode", "leftRight"}});
	REQUIRE(!result.ok());
	CHECK_THAT(result.error, ContainsSubstring("left and right"));
	CHECK(!fs::exists(folder));
}

TEST_CASE("mixdown channel mode split converts and normalizes each file", "[integration]")
{
	Session project;
	const auto [channel, bus] = project.addFormatTrack("stereo");
	const std::string format = GENERATE("wav", "aiff", "flac");
	const Json files =
		project
			.exportMixdown({{"channels", {bus}}, {"start", 0}, {"end", 6000}, {"format", format},
				{"sampleFormat", "int24"}, {"sampleRate", 44100}, {"normalize", -6.0}, {"channelMode", "split"}})
			.at("files");
	REQUIRE(files.size() == 2);
	for (const Json& file : files)
	{
		const Read mono = readFile(file.at("path").get<std::string>());
		CHECK(mono.info.channels == 1);
		CHECK(mono.info.sampleRate == 44100);
		CHECK(mono.info.frames == Resampler::outputLength(6000, 48000, 44100));
		CHECK(std::abs(peakOf(mono.samples) - std::pow(10.0F, -6.0F / 20.0F)) < 0.000001F);
	}
}

TEST_CASE("mixdown channel mode split cancellation removes every reserved file", "[integration]")
{
	Session project;
	const auto [channel, bus] = project.addFormatTrack("5.1");
	const Json finished = gnubase::test::whileHeld(project.engine, project.client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"channels", {bus}}, {"start", 0},
			{"end", 6000}, {"channelMode", "split"}},
		[&](uint64_t job) { run(project.client, "job.cancel", {{"job", job}}); });
	CHECK(finished.at("state") == "cancelled");
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
}

TEST_CASE("mixdown channel mode split follows the panner or the requested render point", "[integration]")
{
	Session project;
	const auto [channel, bus] = project.addFormatTrack("mono");
	ObjectId mainMix = 0;
	const Json document = run(project.client, "project.get");
	for (const Json& output : document.at("busses"))
		if (output.at("mainMix") == true)
			mainMix = output.at("id").get<ObjectId>();
	run(project.client, "channel.set", {{"channel", channel}, {"output", mainMix}, {"pan", 0.6}});
	const std::string point = GENERATE("output", "panner", "source", "inserts", "strip", "fader");
	const Json parameters = {
		{"channels", {channel}}, {"start", 0}, {"end", 1001}, {"point", point}, {"sampleFormat", "float32"}};
	const Read source = readFile(project.exportedFile(parameters));
	CHECK(source.info.channels == ((point == "output" || point == "panner") ? 2 : 1));
	Json split = parameters;
	split["channelMode"] = "split";
	const Json files = project.exportMixdown(split).at("files");
	REQUIRE(files.size() == static_cast<size_t>(source.info.channels));
	for (size_t c = 0; c < files.size(); ++c)
	{
		const Read mono = readFile(files.at(c).at("path").get<std::string>());
		CHECK(mono.info.channels == 1);
		std::vector<float> expected;
		expected.reserve(mono.samples.size());
		for (size_t frame = 0; frame < mono.samples.size(); ++frame)
			expected.push_back(source.samples[(frame * files.size()) + c]);
		CHECK(firstDifference(mono.samples, expected) == -1);
	}
}

TEST_CASE("mixdown channel mode split preserves conflicts and deterministic dither", "[integration]")
{
	Session project;
	const auto [channel, bus] = project.addFormatTrack("stereo");
	const Json parameters = {{"channels", {bus}}, {"start", 0}, {"end", 1001}, {"channelMode", "split"},
		{"sampleFormat", "int16"}, {"dither", true}};
	const Json first = project.exportMixdown(parameters).at("files");
	const Json second = project.exportMixdown(parameters).at("files");
	REQUIRE(first.size() == 2);
	REQUIRE(second.size() == 2);
	for (size_t i = 0; i < first.size(); ++i)
	{
		const std::string original = first.at(i).at("path").get<std::string>();
		const std::string unique = second.at(i).at("path").get<std::string>();
		CHECK_THAT(unique, EndsWith(" (2).wav"));
		CHECK(readFile(original).samples == readFile(unique).samples);
	}
	const Json finished = gnubase::test::whileHeld(project.engine, project.client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"channels", {bus}}, {"start", 0},
			{"end", 6000}, {"channelMode", "split"}, {"conflicts", "overwrite"}},
		[&](uint64_t job) { run(project.client, "job.cancel", {{"job", job}}); });
	CHECK(finished.at("state") == "cancelled");
	CHECK(std::distance(fs::directory_iterator(project.folder.path()), fs::directory_iterator()) == 4);
	for (size_t i = 0; i < first.size(); ++i)
		CHECK(readFile(first.at(i).at("path").get<std::string>()).samples ==
			readFile(second.at(i).at("path").get<std::string>()).samples);
}

TEST_CASE("mixdowns keep group child destinations when their downstream parent is omitted", "[integration]")
{
	const bool send = GENERATE(false, true);
	Session project;
	const ObjectId source = project.addTrack("Source", 0);
	const Json group = run(project.client, "track.add", {{"type", "group"}, {"format", "5.1"}, {"output", 0}});
	const Json parent = group.at("channel").at("id");
	const Json child =
		run(project.client, "bus.add", {{"parent", parent}, {"parentChannels", {4, 5}}}).at("bus").at("id");
	if (send)
		run(project.client, "channel.set",
			{{"channel", source}, {"output", 0}, {"sends", {{{"send", 1}, {"destination", child}, {"on", true}}}}});
	else
		run(project.client, "channel.set", {{"channel", source}, {"output", child}});
	const auto exported = [&](const Json& channel)
	{
		return readFile(
			project.exportedFile({{"channels", {channel}}, {"start", 0}, {"end", 1001}, {"sampleFormat", "float32"}}));
	};
	const Read pair = exported(child);
	const Read surround = exported(parent);
	REQUIRE(pair.info.channels == 2);
	REQUIRE(surround.info.channels == 6);
	REQUIRE(pair.samples.size() == 2002);
	REQUIRE(surround.samples.size() == 6006);
	CHECK(peakOf(pair.samples) > 0.1f);
	for (size_t frame = 0; frame < 1001; ++frame)
		for (size_t channel = 0; channel < 6; ++channel)
			CHECK(surround.samples[(frame * 6) + channel] ==
				(channel < 4 ? 0.0f : pair.samples[(frame * 2) + channel - 4]));
}

TEST_CASE("mixdowns apply output bus sections with the same latency as channel sections", "[integration]")
{
	Session busProject;
	Session reference;
	const ObjectId output = busProject.addFormatTrack("stereo").second;
	const auto [referenceSource, referenceOutput] = reference.addFormatTrack("stereo");
	Json settings = {{"pre", {{"gain", 6.0}, {"phase", true}}},
		{"eq", {{"bands", {{{"band", 2}, {"on", true}, {"gain", 6.0}}}}}},
		{"strip",
			{{"compressor", {{"on", true}, {"threshold", -12.0}}}, {"limiter", {{"on", true}, {"threshold", -15.0}}}}}};
	settings["bus"] = output;
	run(busProject.client, "bus.set", settings);
	settings.erase("bus");
	settings["channel"] = referenceSource;
	run(reference.client, "channel.set", settings);
	const auto exported = [](Session& project, ObjectId bus)
	{
		return readFile(
			project.exportedFile({{"channels", {bus}}, {"start", 0}, {"end", 1001}, {"sampleFormat", "float32"}}))
			.samples;
	};
	const std::vector<float> actual = exported(busProject, output);
	CHECK(peakOf(actual) > 0.01F);
	CHECK(firstDifference(actual, exported(reference, referenceOutput)) == -1);
}

TEST_CASE("mixdown format presets validate settings without changing the project", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json before = run(client, "project.get");
	const Json history = run(client, "history.get");
	const Json settings = {{"format", "wav"}, {"sampleRate", 64000}, {"sampleFormat", "float32"},
		{"channelMode", "split"}, {"broadcastWave", {{"author", "A <writer>"}}},
		{"ixml", {{"tempo", true}, {"dualMono", true}}}};
	CHECK(run(client, "mixdown.formatPresets").at("presets").empty());
	CHECK(run(client, "mixdown.saveFormatPreset", {{"name", "Master"}, {"settings", settings}})
			  .at("preset")
			  .at("settings") == settings);
	run(client, "mixdown.renameFormatPreset", {{"name", "Master"}, {"newName", "Renamed"}});
	CHECK(run(client, "mixdown.formatPresets").at("presets")[0].at("name") == "Renamed");
	run(client, "mixdown.renameFormatPreset", {{"name", "Renamed"}, {"newName", "Master"}});
	CHECK(!reject(client, "mixdown.renameFormatPreset", {{"name", "Master"}, {"newName", ""}}).empty());
	for (const Json& bad : {Json{{"format", "mp3"}}, Json{{"format", "flac"}}, Json{{"sampleRate", 1}},
			 Json{{"sampleFormat", "int8"}}, Json{{"channelMode", "unknown"}}, Json{{"folder", "outside"}}})
	{
		Json changed = settings;
		changed.update(bad);
		CHECK(!reject(client, "mixdown.saveFormatPreset", {{"name", "Master"}, {"settings", changed}}).empty());
		CHECK(run(client, "mixdown.formatPresets").at("presets")[0].at("settings") == settings);
	}
	CHECK(!reject(client, "mixdown.saveFormatPreset", {{"name", ""}, {"settings", settings}}).empty());
	CHECK(!reject(client, "mixdown.saveFormatPreset", {{"name", "Incomplete"}, {"settings", Json::object()}}).empty());
	const Json replacement = {
		{"format", "flac"}, {"sampleRate", 44100}, {"sampleFormat", "int16"}, {"channelMode", "mono"}};
	run(client, "mixdown.saveFormatPreset", {{"name", "Master"}, {"settings", replacement}});
	const Json listed = run(client, "mixdown.formatPresets").at("presets");
	REQUIRE(listed.size() == 1);
	CHECK(listed[0].at("settings") == replacement);
	CHECK(run(client, "project.get") == before);
	CHECK(run(client, "history.get") == history);
	CHECK(run(client, "job.list").at("jobs").empty());
	run(client, "mixdown.removeFormatPreset", {{"name", "Master"}});
	CHECK(run(client, "mixdown.formatPresets").at("presets").empty());
	CHECK(!reject(client, "mixdown.removeFormatPreset", {{"name", "Missing"}}).empty());
}

TEST_CASE("mixdown format presets persist across projects restarts and profiles", "[integration]")
{
	const gnubase::test::TempDir dir;
	const Json settings = {
		{"format", "flac"}, {"sampleRate", 44100}, {"sampleFormat", "int16"}, {"channelMode", "mono"}};
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		run(client, "mixdown.saveFormatPreset", {{"name", "Delivery"}, {"settings", settings}});
		run(client, "project.new");
		CHECK(run(client, "mixdown.formatPresets").at("presets")[0].at("settings") == settings);
		run(client, "profile.duplicate", {{"name", "Default"}, {"newName", "Delivery"}});
		run(client, "mixdown.removeFormatPreset", {{"name", "Delivery"}});
		run(client, "profile.activate", {{"name", "Delivery"}});
	}
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Json presets = run(client, "mixdown.formatPresets");
		REQUIRE(presets.at("presets").size() == 1);
		CHECK(presets.at("presets")[0].at("settings") == settings);
		CHECK(presets.at("file").is_string());
		CHECK(presets.at("problems").empty());
		CHECK(!presets.at("readOnly").get<bool>());
	}
}

TEST_CASE("mixdown format presets preserve unreadable entries and respect factory settings", "[integration]")
{
	const gnubase::test::TempDir dir;
	const auto file = dir.path() / "mixdown-format-presets.json";
	const Json settings = {
		{"format", "wav"}, {"sampleRate", 48000}, {"sampleFormat", "int24"}, {"channelMode", "interleaved"}};
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		run(client, "mixdown.saveFormatPreset", {{"name", "Valid"}, {"settings", settings}});
	}
	Json document = Json::parse(std::ifstream(file));
	const Json future = {{"name", "Future"}, {"settings", {{"format", "future"}}}};
	document["values"]["mixdown.formatPresets"].push_back(future);
	std::ofstream(file) << document.dump();
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Json listed = run(client, "mixdown.formatPresets");
		CHECK(listed.at("presets").size() == 1);
		CHECK(listed.at("problems").size() == 1);
		run(client, "mixdown.saveFormatPreset", {{"name", "Other"}, {"settings", settings}});
		const Json saved = Json::parse(std::ifstream(file)).at("values").at("mixdown.formatPresets");
		CHECK(std::find(saved.begin(), saved.end(), future) != saved.end());
	}
	const auto before = gnubase::test::readText(file);
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path(), gnubase::midi::makeBackends(), true);
		Client client(engine);
		CHECK(run(client, "mixdown.formatPresets").at("presets").empty());
		run(client, "mixdown.saveFormatPreset", {{"name", "Temporary"}, {"settings", settings}});
		CHECK(run(client, "mixdown.formatPresets").at("file").is_null());
	}
	CHECK(gnubase::test::readText(file) == before);
}

TEST_CASE("mixdown WAV compatibility can omit the extensible header without changing samples", "[integration]")
{
	const std::string sampleFormat = GENERATE("int24", "float32");
	Session project;
	const auto bus = project.addFormatTrack("5.1").second;
	const auto exportWith = [&](bool extensible)
	{
		return project.exportedFile({{"channels", {bus}}, {"start", 0}, {"end", 1001}, {"sampleFormat", sampleFormat},
			{"waveExtensible", extensible}});
	};
	const std::string normal = exportWith(true);
	const std::string compatible = exportWith(false);
	const auto formatTag = [](const std::string& path)
	{
		std::ifstream input(fs::u8path(path), std::ios::binary);
		const std::string bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
		const auto at = bytes.find("fmt ");
		REQUIRE(at != std::string::npos);
		REQUIRE(bytes.size() > at + 9);
		return static_cast<unsigned char>(bytes[at + 8]) + (static_cast<unsigned char>(bytes[at + 9]) << 8);
	};
	CHECK(formatTag(normal) == 0xfffe);
	CHECK(formatTag(compatible) == (sampleFormat == "float32" ? 3 : 1));
	CHECK(readFile(compatible).info.channels == 6);
	CHECK(firstDifference(readFile(normal).samples, readFile(compatible).samples) == -1);
}

TEST_CASE("mixdown WAV compatibility refuses oversized files and preserves overwrite destinations", "[integration]")
{
	Session project;
	project.addTrack("Source", 0);
	const std::string original = project.exportedFile({{"start", 0}, {"end", 6000}});
	const auto before = readFile(original).samples;
	struct Limit
	{
		Limit() { detail::setFileSizeLimit(2000); }
		~Limit() { detail::setFileSizeLimit(0); }
		Limit(const Limit&) = delete;
		Limit& operator=(const Limit&) = delete;
		Limit(Limit&&) = delete;
		Limit& operator=(Limit&&) = delete;
	} const limit;
	Json settings = {{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 6000},
		{"rf64", false}, {"conflicts", "overwrite"}};
	CHECK_THAT(reject(project.client, "mixdown.export", settings), ContainsSubstring("4 GB"));
	CHECK(readFile(original).samples == before);
	settings["conflicts"] = "unique";
	settings["name"] = "Limited";
	CHECK_THAT(reject(project.client, "mixdown.export", settings), ContainsSubstring("4 GB"));
	CHECK(std::distance(fs::directory_iterator(project.folder.path()), fs::directory_iterator()) == 1);
	// The temporary float render exceeds the limit, but the converted 24-bit output still fits.
	settings["end"] = 300;
	settings["name"] = "Short";
	const Json shortFile = run(project.client, "mixdown.export", settings).at("files")[0];
	CHECK(readFile(shortFile.at("path").get<std::string>()).info.frames == 300);
	settings["end"] = 6000;
	settings["rf64"] = true;
	CHECK(run(project.client, "mixdown.export", settings).at("files").size() == 1);
}

TEST_CASE("mixdown FLAC compression changes encoded size without changing audio", "[integration]")
{
	Session project;
	project.addTrack("Source", 0);
	const auto exportLevel = [&](int level)
	{
		return project.exportedFile(
			{{"start", 0}, {"end", 6000}, {"format", "flac"}, {"sampleFormat", "int24"}, {"flacCompression", level}});
	};
	const std::string fast = exportLevel(0);
	const std::string small = exportLevel(8);
	const auto encodedSize = [](const std::string& path)
	{
		std::ifstream input(fs::u8path(path), std::ios::binary);
		input.seekg(0, std::ios::end);
		REQUIRE(input.good());
		return input.tellg();
	};
	CHECK(encodedSize(small) < encodedSize(fast));
	CHECK(firstDifference(readFile(fast).samples, readFile(small).samples) == -1);
}

TEST_CASE("a mixdown is written as MP3 or Ogg Vorbis with the sound of the WAV file (#2412)", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const Json range = {{"start", 0}, {"end", 6000}};
	Json parameters = range;
	parameters["sampleFormat"] = "float32";
	const Read reference = readFile(project.exportedFile(parameters));
	for (const auto& [format, expected, extension] :
		{std::tuple{"mp3", AudioFormat::Mp3, ".mp3"}, {"ogg", AudioFormat::OggVorbis, ".ogg"}})
	{
		INFO(format);
		parameters = range;
		parameters["format"] = format;
		parameters["dither"] = true; // ignored, as sampleFormat is
		parameters["tags"] = {{"title", "Ramp up"}};
		const std::string path = project.exportedFile(parameters);
		CHECK_THAT(path, EndsWith(extension));
		const Read read = readFile(path);
		CHECK(read.info.format == expected);
		CHECK(read.info.sampleRate == 48000.0);
		CHECK(read.info.frames == 6000);
		REQUIRE(read.samples.size() == reference.samples.size());
		double error = 0.0;
		double level = 0.0;
		for (size_t i = 0; i < read.samples.size(); ++i)
		{
			error += std::pow(static_cast<double>(read.samples[i]) - reference.samples[i], 2.0);
			level += std::pow(static_cast<double>(reference.samples[i]), 2.0);
		}
		CHECK(std::sqrt(error / level) < 0.05);
		std::ifstream file(fs::u8path(path), std::ios::binary);
		const std::string bytes{std::istreambuf_iterator<char>(file), {}};
		CHECK_THAT(bytes, ContainsSubstring("Ramp up"));
	}
}

TEST_CASE("mixdown MP3 rates, bit rates and channels are checked before anything is written (#2412)", "[integration]")
{
	Session project;
	const auto bus = project.addFormatTrack("5.1").second;
	const auto parameters = [&](const Json& more)
	{
		Json result = {{"format", "mp3"}, {"channels", {bus}}, {"start", 0}, {"end", 6000}, {"name", "mix"},
			{"channelMode", "leftRight"}, {"folder", (project.folder.path() / "new").u8string()}};
		result.update(more);
		return result;
	};
	const auto rejected = [&](const Json& more) { return reject(project.client, "mixdown.export", parameters(more)); };
	CHECK_THAT(rejected({{"channelMode", "interleaved"}}), ContainsSubstring("more than two channels"));
	CHECK_THAT(rejected({{"sampleRate", 96000}}), ContainsSubstring("sample rate"));
	CHECK_THAT(rejected({{"mp3BitRate", 144}}), ContainsSubstring("144 kbit/s"));
	CHECK_THAT(rejected({{"sampleRate", 22050}, {"mp3BitRate", 320}}), ContainsSubstring("320 kbit/s"));
	CHECK(!fs::exists(project.folder.path() / "new"));
	Json queued = parameters({{"channelMode", "interleaved"}});
	CHECK_THAT(
		reject(project.client, "mixdown.queueAdd", {{"settings", queued}}), ContainsSubstring("at most two channels"));

	// The high-quality mode takes a rate that MP3 has and not the one asked for (reference manual p. 1499).
	const Json files =
		run(project.client, "mixdown.export", parameters({{"sampleRate", 96000}, {"mp3HighQuality", true}}))
			.at("files");
	CHECK(readFile(files.at(0).at("path").get<std::string>()).info.sampleRate == 48000.0);
	CHECK(run(project.client, "mixdown.export", parameters({{"channelMode", "split"}})).at("files").size() == 6);
}

TEST_CASE("the MP3 high-quality mode chooses a rate when MP3 lacks the project's (#2412)", "[integration]")
{
	for (const auto& [projectRate, fileRate] : {std::pair{88200.0, 44100.0}, {96000.0, 48000.0}})
	{
		INFO(projectRate);
		Session project;
		run(project.client, "project.set", {{"sampleRate", projectRate}});
		run(project.client, "audio.setDevice",
			{{"sampleRate", projectRate}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
		const Read read =
			readFile(project.exportedFile({{"format", "mp3"}, {"mp3HighQuality", true}, {"start", 0}, {"end", 6000}}));
		CHECK(read.info.sampleRate == fileRate);
		CHECK(read.info.frames == 3000);
	}
}

TEST_CASE("mixdown Ogg Vorbis files have the surround channels in Vorbis's order (#2412)", "[integration]")
{
	Session project;
	constexpr float step = 0.1F; // each speaker's level is this much above the one before
	const auto bus = project.addFormatTrack("5.1", step).second;
	const std::string path =
		project.exportedFile({{"format", "ogg"}, {"oggQuality", 8}, {"channels", {bus}}, {"start", 0}, {"end", 6000}});
	// The file has no order of its own, so AudioFileReader takes it for Vorbis's, L C R Ls Rs LFE, and gives
	// L R C LFE Ls Rs (#3117).
	std::ifstream stream(fs::u8path(path), std::ios::binary);
	const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
	CHECK(bytes.find("GNUBASE_CHANNEL_ORDER") == std::string::npos);
	const Read read = readFile(path);
	REQUIRE(read.info.channels == 6);
	for (size_t channel = 0; channel < 6; ++channel)
	{
		INFO(channel);
		double mean = 0.0;
		for (size_t frame = 1000; frame < 5000; ++frame)
			mean += read.samples[(frame * 6) + channel] / 4000.0;
		CHECK(std::abs(mean - (63.0 / 1024.0) - (static_cast<double>(channel + 1) * step)) < step / 4.0);
	}
}

TEST_CASE("mixdown format options validate and survive presets saved queues and serial rendering", "[integration]")
{
	Session project;
	project.addTrack("Source", 0);
	const Json wave = {{"format", "wav"}, {"sampleRate", 48000}, {"sampleFormat", "int24"},
		{"channelMode", "interleaved"}, {"waveExtensible", false}, {"rf64", false}};
	const Json flac = {{"format", "flac"}, {"sampleRate", 48000}, {"sampleFormat", "int24"},
		{"channelMode", "interleaved"}, {"flacCompression", 8}};
	const Json mp3 = {{"format", "mp3"}, {"sampleRate", 44100}, {"sampleFormat", "int24"}, {"channelMode", "mono"},
		{"mp3BitRate", 96}, {"mp3HighQuality", false}, {"tags", {{"title", "Song"}, {"track", "3"}}}};
	const Json ogg = {{"format", "ogg"}, {"sampleRate", 48000}, {"sampleFormat", "int24"},
		{"channelMode", "interleaved"}, {"oggQuality", -1}};
	int index = 0;
	for (const Json& format : {wave, flac, mp3, ogg})
	{
		const auto name = "Format " + std::to_string(++index);
		CHECK(run(project.client, "mixdown.saveFormatPreset", {{"name", name}, {"settings", format}})
				  .at("preset")
				  .at("settings") == format);
		Json settings = format;
		settings.update({{"folder", project.folder.path().u8string()}, {"name", name},
			{"channels", {project.addTrack("Queued", 0)}}, {"start", 0}, {"end", 1001}});
		run(project.client, "mixdown.queueAdd", {{"settings", settings}});
	}
	const Json entries = run(project.client, "mixdown.queueGet").at("entries");
	const auto file = project.media.path() / "queue.dawproject";
	run(project.client, "project.save", {{"path", file.u8string()}});
	run(project.client, "project.load", {{"path", file.u8string()}});
	CHECK(run(project.client, "mixdown.queueGet").at("entries") == entries);
	const Json started = run(project.client, "mixdown.queueExport");
	const Json job = gnubase::test::waitForJob(project.client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	CHECK(job.at("result").at("entries").size() == 4);
	for (const Json& bad : {Json{{"format", "aiff"}, {"rf64", false}},
			 Json{{"format", "flac"}, {"waveExtensible", false}}, Json{{"format", "wav"}, {"flacCompression", 5}},
			 Json{{"format", "flac"}, {"flacCompression", -1}}, Json{{"format", "flac"}, {"flacCompression", 9}},
			 Json{{"format", "ogg"}, {"mp3BitRate", 128}}, Json{{"format", "wav"}, {"mp3HighQuality", true}},
			 Json{{"format", "mp3"}, {"mp3BitRate", 100}}, Json{{"format", "mp3"}, {"oggQuality", 3}},
			 Json{{"format", "ogg"}, {"oggQuality", 11}}, Json{{"format", "flac"}, {"tags", {{"title", "Song"}}}},
			 Json{{"format", "mp3"}, {"tags", {{"composer", "Me"}}}}})
	{
		Json settings = wave;
		settings.erase("waveExtensible");
		settings.erase("rf64");
		settings.update(bad);
		CHECK(
			!reject(project.client, "mixdown.saveFormatPreset", {{"name", "Invalid"}, {"settings", settings}}).empty());
		Json exportSettings = settings;
		exportSettings.update({{"folder", (project.folder.path() / "Invalid").u8string()}, {"name", "Invalid"},
			{"start", 0}, {"end", 1001}});
		CHECK(!reject(project.client, "mixdown.export", exportSettings).empty());
		CHECK(!fs::exists(project.folder.path() / "Invalid"));
	}
}

TEST_CASE("a mixdown names its files by a naming scheme", "[integration]")
{
	Session project;
	run(project.client, "project.set", {{"name", "Song"}});
	const ObjectId bass = project.addTrack("Bass", 0);
	const ObjectId drums = project.addTrack("Dr/ums", 0);
	const Json scheme = {
		{"attributes",
			{{{"type", "projectName"}}, {{"type", "freeText"}, {"text", "stem"}}, {{"type", "freeText"}, {"text", ""}},
				{{"type", "channelNumber"}}, {{"type", "channelType"}}, {{"type", "channelName"}},
				{{"type", "counter"}}, {{"type", "name"}}}},
		{"separator", "_"}, {"counterStart", 7}, {"digits", 3}};

	const Json preview = run(project.client, "mixdown.namingPreview",
		{{"name", "mix"}, {"channels", {bass, drums}}, {"namingScheme", scheme}});
	REQUIRE(preview.at("names").size() == 2);
	CHECK(preview.at("names").at(0).at("name") == "Song_stem_1_audio_Bass_007_mix");
	CHECK(preview.at("names").at(1).at("name") == "Song_stem_2_audio_Dr_ums_008_mix");

	// The export names its files as the preview does, in the order of the channels, and the main mix is a bus.
	const Json exported =
		project.exportMixdown({{"channels", {bass, drums}}, {"namingScheme", scheme}, {"start", 0}, {"end", 1000}});
	REQUIRE(exported.at("files").size() == 2);
	CHECK_THAT(
		exported.at("files").at(0).at("path").get<std::string>(), EndsWith("Song_stem_1_audio_Bass_007_mix.wav"));
	CHECK_THAT(
		exported.at("files").at(1).at("path").get<std::string>(), EndsWith("Song_stem_2_audio_Dr_ums_008_mix.wav"));
	const Json main = run(project.client, "mixdown.namingPreview",
		{{"name", "mix"}, {"channels", Json::array()}, {"namingScheme", {{"attributes", {{{"type", "name"}}}}}}});
	CHECK(main.at("names").empty());
	const std::string again = project.exportedFile({{"channels", {bass}},
		{"namingScheme", {{"attributes", {{{"type", "channelName"}}}}}}, {"start", 0}, {"end", 1000}});
	CHECK_THAT(again, EndsWith("Bass.wav"));
	// A name that is taken still gets a number.
	CHECK_THAT(project.exportedFile({{"channels", {bass}},
				   {"namingScheme", {{"attributes", {{{"type", "channelName"}}}}}}, {"start", 0}, {"end", 1000}}),
		EndsWith("Bass (2).wav"));
}

TEST_CASE("a split mixdown's files share their channel's counter, as the preview names it", "[integration]")
{
	Session project;
	const auto first = project.addFormatTrack("stereo");
	const auto second = project.addFormatTrack("stereo");
	const Json scheme = {{"attributes", {{{"type", "channelName"}}, {{"type", "counter"}}}}, {"separator", "_"},
		{"counterStart", 3}, {"digits", 2}};
	const Json preview = run(project.client, "mixdown.namingPreview",
		{{"name", "x"}, {"channels", {first.first, second.first}}, {"namingScheme", scheme}});
	REQUIRE(preview.at("names").size() == 2);
	const Json files = project
						   .exportMixdown({{"channels", {first.first, second.first}}, {"namingScheme", scheme},
							   {"start", 0}, {"end", 1000}, {"channelMode", "split"}})
						   .at("files");
	REQUIRE(files.size() == 4);
	for (size_t i = 0; i < files.size(); ++i)
	{
		const std::string expected =
			preview.at("names").at(i / 2).at("name").get<std::string>() + (i % 2 == 0 ? "-L.wav" : "-R.wav");
		CHECK_THAT(files.at(i).at("path").get<std::string>(), EndsWith(expected));
	}
	CHECK(preview.at("names").at(0).at("name") != preview.at("names").at(1).at("name"));
}

TEST_CASE("a mixdown's naming scheme counts busses and refuses what gives no name", "[integration]")
{
	Session project;
	project.addTrack("Bass", 0);
	const Json busses = run(project.client, "project.get").at("busses");
	ObjectId main = 0;
	size_t position = 0; // of the bus among the busses, from 1
	for (const Json& bus : busses)
	{
		if (main == 0)
			++position;
		if (bus.value("mainMix", false))
			main = bus.at("id").get<ObjectId>();
	}
	REQUIRE(main != 0);
	const Json preview = run(project.client, "mixdown.namingPreview",
		{{"name", "mix"}, {"channels", {main}},
			{"namingScheme", {{"attributes", {{{"type", "channelType"}}, {{"type", "channelNumber"}}}}}}});
	CHECK(preview.at("names").at(0).at("name") == "bus - " + std::to_string(position));

	const Json empty = {{"attributes", {{{"type", "freeText"}, {"text", ""}}}}};
	CHECK_THAT(reject(project.client, "mixdown.namingPreview",
				   {{"name", "mix"}, {"channels", {main}}, {"namingScheme", empty}}),
		ContainsSubstring("empty file name"));
	CHECK_THAT(reject(project.client, "mixdown.namingPreview",
				   {{"name", "mix"}, {"channels", {main}},
					   {"namingScheme", {{"attributes", {{{"type", "name"}, {"text", "x"}}}}}}}),
		ContainsSubstring("only they have it"));
	CHECK_THAT(
		reject(project.client, "mixdown.namingPreview",
			{{"name", "mix"}, {"channels", {main}}, {"namingScheme", {{"attributes", {{{"type", "freeText"}}}}}}}),
		ContainsSubstring("freeText naming attributes need text"));
	CHECK(!reject(project.client, "mixdown.namingPreview",
		{{"name", "mix"}, {"channels", {main}}, {"namingScheme", {{"attributes", Json::array()}}}})
			.empty());
	CHECK_THAT(reject(project.client, "mixdown.namingPreview",
				   {{"name", "mix"}, {"channels", {9999}}, {"namingScheme", {{"attributes", {{{"type", "name"}}}}}}}),
		ContainsSubstring("9999"));
	CHECK_THAT(reject(project.client, "mixdown.export",
				   {{"folder", (project.folder.path() / "new").u8string()}, {"name", "mix"}, {"start", 0},
					   {"end", 1000}, {"namingScheme", empty}}),
		ContainsSubstring("empty file name"));
	CHECK(!fs::exists(project.folder.path() / "new"));
}

TEST_CASE("mixdown naming schemes are saved, replaced and removed without touching the project", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json before = run(client, "project.get");
	const Json scheme = {{"attributes", {{{"type", "freeText"}, {"text", "take <1>"}}, {{"type", "channelName"}}}},
		{"separator", "_"}, {"counterStart", 3}, {"digits", 2}};
	CHECK(run(client, "mixdown.namingSchemes").at("presets").empty());
	CHECK(run(client, "mixdown.saveNamingScheme", {{"name", "Stems"}, {"scheme", scheme}}).at("preset").at("scheme") ==
		scheme);
	const Json other = {{"attributes", {{{"type", "counter"}}}}};
	run(client, "mixdown.saveNamingScheme", {{"name", "Stems"}, {"scheme", other}}); // the name is unique
	run(client, "mixdown.saveNamingScheme", {{"name", "Plain"}, {"scheme", scheme}});
	const Json listed = run(client, "mixdown.namingSchemes").at("presets");
	REQUIRE(listed.size() == 2);
	CHECK(listed[0].at("name") == "Stems");
	CHECK(listed[0].at("scheme") == other);
	CHECK(listed[0].at("factory") == false);
	CHECK(listed[1].at("scheme") == scheme);
	for (const Json& bad : {Json{{"attributes", Json::array()}}, Json{{"attributes", {{{"type", "unknown"}}}}},
			 Json{{"attributes", {{{"type", "freeText"}}}}}, Json{{"attributes", {{{"type", "name"}, {"text", "x"}}}}},
			 Json{{"attributes", {{{"type", "name"}}}}, {"digits", 0}}})
		CHECK(!reject(client, "mixdown.saveNamingScheme", {{"name", "Bad"}, {"scheme", bad}}).empty());
	CHECK(!reject(client, "mixdown.saveNamingScheme", {{"name", ""}, {"scheme", scheme}}).empty());
	CHECK(run(client, "mixdown.namingSchemes").at("presets").size() == 2);
	run(client, "mixdown.removeNamingScheme", {{"name", "Stems"}});
	CHECK(run(client, "mixdown.namingSchemes").at("presets").size() == 1);
	CHECK(!reject(client, "mixdown.removeNamingScheme", {{"name", "Stems"}}).empty());
	CHECK(run(client, "project.get") == before);
	CHECK(run(client, "job.list").at("jobs").empty());
}

TEST_CASE("a saved mixdown naming scheme names the files as it did when it was saved", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const Json scheme = {
		{"attributes", {{{"type", "freeText"}, {"text", "stem"}}, {{"type", "channelName"}}}}, {"separator", "-"}};
	run(project.client, "mixdown.saveNamingScheme", {{"name", "Stems"}, {"scheme", scheme}});
	const Json saved = run(project.client, "mixdown.namingSchemes").at("presets")[0].at("scheme");
	CHECK_THAT(project.exportedFile({{"channels", {bass}}, {"namingScheme", saved}, {"start", 0}, {"end", 1000}}),
		EndsWith("stem-Bass.wav"));
}

TEST_CASE("mixdown naming schemes persist across restarts and belong to the profile", "[integration]")
{
	const gnubase::test::TempDir dir;
	const Json scheme = {{"attributes", {{{"type", "channelName"}}, {{"type", "counter"}}}}};
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		run(client, "mixdown.saveNamingScheme", {{"name", "Delivery"}, {"scheme", scheme}});
		run(client, "profile.duplicate", {{"name", "Default"}, {"newName", "Other"}});
		run(client, "mixdown.removeNamingScheme", {{"name", "Delivery"}});
		run(client, "profile.activate", {{"name", "Other"}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json listed = run(client, "mixdown.namingSchemes");
	REQUIRE(listed.at("presets").size() == 1);
	CHECK(listed.at("presets")[0].at("scheme") == scheme);
	CHECK(listed.at("problems").empty());
	CHECK(listed.at("file").is_string());
}

TEST_CASE("a real-time mixdown takes as long as playback and writes the same audio", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const double rate = run(project.client, "project.get").at("sampleRate").get<double>();
	const auto frames = static_cast<int64_t>(rate / 5.0); // 0.2 s
	const std::string offline = project.exportedFile({{"name", "offline"}, {"start", 0}, {"end", frames}});
	const auto begin = std::chrono::steady_clock::now();
	const std::string realTime =
		project.exportedFile({{"name", "realtime"}, {"start", 0}, {"end", frames}, {"realTime", true}});
	// Waiting for the conditions of playback: an export can't be faster than that, whatever the load.
	CHECK(std::chrono::steady_clock::now() - begin >= std::chrono::milliseconds(190));
	CHECK(firstDifference(readFile(realTime).samples, readFile(offline).samples) == -1);
}

TEST_CASE("cancelling a real-time mixdown stops it at once and removes its files", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const double rate = run(project.client, "project.get").at("sampleRate").get<double>();
	// An hour of playback: the job ends only by its cancellation, however far it has come.
	const Result started = project.client.call("mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "long"}, {"start", 0},
			{"end", static_cast<int64_t>(rate * 3600.0)}, {"realTime", true}});
	REQUIRE(started.ok());
	const auto id = started.value.at("job").at("id").get<uint64_t>();
	run(project.client, "job.cancel", {{"job", id}});
	const Json job = gnubase::test::waitForJob(project.client, id);
	CHECK(job.at("state") == "cancelled");
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
}

namespace
{
	// Tails into a range (reference manual p. 1490, #2860): the track plays frames 1000 to 5800, and the default delay
	// repeats that 24000 frames later, so the range hears nothing but the first echo, from its middle on.
	constexpr int64_t g_tailStart = 26001;
	constexpr int64_t g_tailEnd = 28500;

	void insertDelay(Session& project, ObjectId channel)
	{
		const Json slot = run(project.client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:delay"}})
							  .at("slot")
							  .at("id");
		gnubase::test::waitForPlugin(project.client, slot);
	}

	std::vector<float> stereoSlice(const std::vector<float>& samples, int64_t start, int64_t end)
	{
		REQUIRE(static_cast<int64_t>(samples.size()) >= end * 2);
		return {samples.begin() + (start * 2), samples.begin() + (end * 2)};
	}

	// The range of an export of the whole project from its start, which skips the path's latency as well.
	std::vector<float> rangeOfWhole(Session& project, int64_t start, int64_t end)
	{
		const std::string whole =
			project.exportedFile({{"name", "whole"}, {"start", 0}, {"end", end}, {"sampleFormat", "float32"}});
		return stereoSlice(readFile(whole).samples, start, end);
	}
}

TEST_CASE("a mixdown has the tail of an event before its range, as playback does (#2860)", "[integration]")
{
	Session project;
	const ObjectId channel = project.addTrack("Ramp", 1000, 4800);
	const std::string through = GENERATE("insert", "send");
	CAPTURE(through);
	if (through == "insert")
	{
		insertDelay(project, channel);
	}
	else
	{
		const ObjectId effect =
			run(project.client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>();
		run(project.client, "channel.set",
			{{"channel", channel},
				{"sends", Json::array({{{"send", 1}, {"destination", effect}, {"on", true}, {"level", 0.0}}})}});
		insertDelay(project, effect);
	}
	// The channel strip and the master hold sound of their own: filters ring and compressors release.
	const Json strip = {{"eq", {{"bands", {{{"band", 2}, {"on", true}, {"gain", 6.0}}}}}},
		{"strip", {{"compressor", {{"on", true}, {"threshold", -24.0}}}}}};
	Json settings = strip;
	settings["channel"] = channel;
	run(project.client, "channel.set", settings);
	settings = strip;
	const Json state = run(project.client, "project.get");
	for (const Json& bus : state.at("busses"))
		if (bus.at("mainMix") == true)
			settings["bus"] = bus.at("id");
	run(project.client, "bus.set", settings);
	const std::vector<float> playback = stereoSlice(rendered(project, 0, g_tailEnd), g_tailStart, g_tailEnd);
	REQUIRE(peakOf(playback) > 0.01F);

	Json range = {{"sampleFormat", "float32"}};
	if (GENERATE(true, false))
		range.update({{"start", g_tailStart}, {"end", g_tailEnd}});
	else
		run(project.client, "transport.set", {{"left", g_tailStart}, {"right", g_tailEnd}});
	const Json file = project.exportMixdown(range).at("files").at(0);
	// Nothing of what is rendered before the range gets into the file.
	CHECK(file.at("frames") == g_tailEnd - g_tailStart);
	CHECK(firstDifference(readFile(file.at("path").get<std::string>()).samples, playback) == -1);
}

TEST_CASE("a mixdown has the release and the held notes from before its range (#2860)", "[integration]")
{
	Session project;
	const Json added = run(project.client, "track.add",
		{{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}, {"name", "Synth"}});
	const Json part = run(
		project.client, "midiPart.add", {{"track", added.at("track").at("id")}, {"position", 0}, {"length", 96000}});
	// In samples at 120 bpm: a note from 0 to 12000, and one from 24000 to 48000.
	run(project.client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes",
				{{{"position", 0}, {"length", 860160}, {"pitch", 60}, {"velocity", 0.8}},
					{{"position", 1720320}, {"length", 1720320}, {"pitch", 64}, {"velocity", 0.8}}}}});
	const auto [start, end] = GENERATE(std::pair<int64_t, int64_t>{12100, 14000}, // in the first one's release
		std::pair<int64_t, int64_t>{30000, 33000});                               // while the second one sounds
	CAPTURE(start);
	const std::vector<float> expected = rangeOfWhole(project, start, end);
	REQUIRE(peakOf(expected) > 0.01F);
	const std::string range = project.exportedFile({{"start", start}, {"end", end}, {"sampleFormat", "float32"}});
	CHECK(firstDifference(readFile(range).samples, expected) == -1);
}

TEST_CASE("a mixdown's tails from before its range line up behind a path's latency (#2860)", "[integration]")
{
	Session project;
	const ObjectId delayed = project.addTrack("Delayed", 1000, 4800);
	const ObjectId other = project.addTrack("Other", 27000, 4800);
	insertDelay(project, delayed);
	const Json limiter = run(project.client, "plugin.insert", {{"channel", delayed}, {"plugin", "builtin:limiter"}});
	gnubase::test::waitForPlugin(project.client, limiter.at("slot").at("id"));
	const std::vector<float> expected = rangeOfWhole(project, g_tailStart, g_tailEnd);
	REQUIRE(peakOf(expected) > 0.01F);
	const Json range = {{"start", g_tailStart}, {"end", g_tailEnd}, {"sampleFormat", "float32"}};
	CHECK(firstDifference(readFile(project.exportedFile(range)).samples, expected) == -1);

	// Several channels, a file per speaker: each has its own tail and latency.
	Json split = range;
	split.update({{"channels", {delayed, other}}, {"channelMode", "split"}, {"tail", 0.5}});
	Json whole = split;
	whole.update({{"start", 0}, {"name", "whole"}});
	const Json files = project.exportMixdown(split).at("files");
	const Json wholes = project.exportMixdown(whole).at("files");
	REQUIRE(files.size() == 4);
	REQUIRE(wholes.size() == 4);
	for (size_t i = 0; i < files.size(); ++i)
	{
		CAPTURE(i);
		const std::vector<float> all = readFile(wholes[i].at("path").get<std::string>()).samples;
		REQUIRE(static_cast<int64_t>(all.size()) > g_tailStart);
		const std::vector<float> samples = readFile(files[i].at("path").get<std::string>()).samples;
		CHECK(peakOf(samples) > 0.01F);
		CHECK(firstDifference(samples, {all.begin() + g_tailStart, all.end()}) == -1);
	}
}

TEST_CASE("a muted event before a mixdown's range leaves no tail in it (#2860)", "[integration]")
{
	Session project;
	insertDelay(project, project.addTrack("Ramp", 1000, 4800));
	const Json event = run(project.client, "project.get").at("audioEvents").at(0).at("id");
	run(project.client, "event.set", {{"events", {event}}, {"mute", true}});
	const Json range = {{"start", g_tailStart}, {"end", g_tailEnd}, {"sampleFormat", "float32"}};
	CHECK(peakOf(readFile(project.exportedFile(range)).samples) == 0.0F);
	run(project.client, "event.set", {{"events", {event}}, {"mute", false}});
	CHECK(peakOf(readFile(project.exportedFile(range)).samples) > 0.01F);
}

TEST_CASE("a mixdown has the tail of a sound that no event makes (#2860)", "[integration]")
{
	Session project;
	const Json added = run(
		project.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}, {"name", "Noise"}});
	const auto channel = added.at("channel").at("id").get<ObjectId>();
	const Json noise =
		run(project.client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:noise"}}).at("slot").at("id");
	gnubase::test::waitForPlugin(project.client, noise);
	insertDelay(project, channel);
	// The noise ends at frame 24500, before the range, so that only its echo, 24000 frames later, is in the range.
	const Json target = {
		{"type", "plugin"}, {"slot", noise}, {"parameter", static_cast<uint32_t>(processors::Noise::Level)}};
	const Json lane =
		run(project.client, "automationLane.add", {{"track", added.at("track").at("id")}, {"target", target}})
			.at("lane")
			.at("id");
	const Json points = {{{"position", 0}, {"value", 0.5}, {"shape", "step"}},
		{{"position", 1756160}, {"value", 0.0}, {"shape", "step"}}};
	run(project.client, "automationPoint.add", {{"lane", lane}, {"points", points}});
	const std::vector<float> expected = rangeOfWhole(project, g_tailStart, g_tailEnd);
	REQUIRE(peakOf(expected) > 0.01F);
	const Json range = {{"start", g_tailStart}, {"end", g_tailEnd}, {"sampleFormat", "float32"}};
	CHECK(firstDifference(readFile(project.exportedFile(range)).samples, expected) == -1);
}

TEST_CASE("a mixdown has a sampler's free-running LFO where playback from 0 has it (#2860)", "[integration]")
{
	Session project;
	const Json created = run(project.client, "sampler.create");
	const Json track = created.at("track").at("id");
	run(project.client, "sampler.load", {{"track", track}, {"clip", project.clip}});
	// LFO 1 moves the volume at 1 Hz and no note retriggers it: its phase tells when the render began.
	const auto set = [&](uint32_t parameter, double value)
	{
		run(project.client, "parameter.set",
			{{"channel", created.at("channel").at("id")},
				{"target", {{"type", "instrument"}, {"parameter", parameter}}}, {"value", value}});
	};
	set(processors::Sampler::VolumeLfo, 1.0);
	set(processors::Sampler::VolumeLfoDepth, -12.0);
	// The first and only note is at frame 12000, a quarter of the LFO's period after the project's start.
	const Json part =
		run(project.client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 1720320}}).at("part");
	const Json note = {{"position", 860160}, {"length", 860160}, {"pitch", 60}, {"velocity", 0.8}};
	run(project.client, "note.add", {{"part", part.at("id")}, {"notes", {note}}});
	const std::vector<float> expected = rangeOfWhole(project, 12500, 15000);
	REQUIRE(peakOf(expected) > 0.01F);
	const std::string range = project.exportedFile({{"start", 12500}, {"end", 15000}, {"sampleFormat", "float32"}});
	CHECK(firstDifference(readFile(range).samples, expected) == -1);
}

TEST_CASE("a real-time mixdown plays what is before its range in real time too (#2860)", "[integration]")
{
	Session project;
	insertDelay(project, project.addTrack("Ramp", 1000, 4800));
	Json range = {{"name", "offline"}, {"start", g_tailStart}, {"end", g_tailEnd}, {"sampleFormat", "float32"}};
	const std::vector<float> offline = readFile(project.exportedFile(range)).samples;
	REQUIRE(peakOf(offline) > 0.01F);
	range.update({{"name", "realtime"}, {"realTime", true}});
	const auto begin = std::chrono::steady_clock::now();
	const std::string realTime = project.exportedFile(range);
	// From the project's start to the range's end: 0.594 s, of which the range is 0.05 s.
	CHECK(std::chrono::steady_clock::now() - begin >= std::chrono::milliseconds(585));
	CHECK(firstDifference(readFile(realTime).samples, offline) == -1);
}

TEST_CASE("a real-time mixdown paces the last 30 s before its range and what follows (#2860)", "[unit]")
{
	const double rate = GENERATE(44100.0, 48000.0);
	constexpr uint64_t block = 64;
	const auto frames = [rate](double seconds) { return static_cast<uint64_t>(seconds * rate); };
	const double blockSeconds = static_cast<double>(block) / rate;

	// A range 70 s into the project: the first 40 s render as fast as they can.
	const uint64_t lead = frames(70.0);
	const uint64_t paced = frames(40.0);
	CHECK(realTimeDue(block, lead, rate) == 0.0);
	CHECK(realTimeDue(paced - block, lead, rate) == 0.0);
	CHECK(realTimeDue(paced, lead, rate) == 0.0);
	CHECK(realTimeDue(paced + block, lead, rate) == blockSeconds);
	// The range starts 30 s after the switch-over, and goes on in real time.
	CHECK(realTimeDue(lead, lead, rate) == 30.0);
	CHECK(realTimeDue(lead + frames(2.0), lead, rate) == 32.0);

	// With 30 s before the range or less, everything is paced from the first block on.
	for (const uint64_t all : {frames(30.0), frames(10.0), uint64_t{0}})
	{
		CAPTURE(all);
		CHECK(realTimeDue(0, all, rate) == 0.0);
		CHECK(realTimeDue(block, all, rate) == blockSeconds);
		CHECK(realTimeDue(all + frames(1.0), all, rate) == static_cast<double>(all + frames(1.0)) / rate);
	}
}

TEST_CASE("cancelling a real-time mixdown before it reaches its range leaves no files (#2860)", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const double rate = run(project.client, "project.get").at("sampleRate").get<double>();
	// 31 s before the range, of which the first renders as fast as it can. A job.progress comes about every 0.39 s of
	// audio, the first one after the first block: the second is in the fast part, the fourth in the paced one.
	const auto start = static_cast<int64_t>(rate * 31.0);
	const bool paced = GENERATE(false, true);
	CAPTURE(paced);
	const int stopAt = paced ? 4 : 2;

	struct Hold
	{
		std::promise<void> there;
		std::promise<void> release;
		std::atomic<int> events{0};
	};
	const auto hold = std::make_shared<Hold>();
	const std::future<void> there = hold->there.get_future();
	project.engine.setJobProgressHook(
		[hold, stopAt](uint64_t, const std::string& kind)
		{
			if (kind != "mixdown.export" || ++hold->events != stopAt)
				return;
			hold->there.set_value();
			hold->release.get_future().wait_for(std::chrono::minutes(1));
		});
	const Result started = project.client.call("mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "late"}, {"start", start}, {"end", start + 1000},
			{"realTime", true}});
	REQUIRE(started.ok());
	const Json id = started.value.at("job").at("id");
	REQUIRE(there.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
	const double progress = run(project.client, "job.get", {{"job", id}}).at("job").at("progress").get<double>();
	run(project.client, "job.cancel", {{"job", id}});
	hold->release.set_value();
	const Json finished = gnubase::test::waitForJob(project.client, id.get<uint64_t>());
	project.engine.setJobProgressHook({});

	// Rendering is the first 80 % of the job.
	const double seconds = progress / 0.8 * static_cast<double>(start + 1000) / rate;
	CHECK(seconds > (paced ? 1.0 : 0.0));
	CHECK(seconds < (paced ? 31.0 : 1.0));
	CHECK(finished.at("state") == "cancelled");
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
}

TEST_CASE(
	"a mixdown has what sounds into a range in arranger mode too, but not into an arranger chain", "[integration]")
{
	// What comes before a chain's first step isn't what is before it on the timeline.
	Session project;
	insertDelay(project, project.addTrack("Ramp", 1000, 4800));
	run(project.client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json event =
		run(project.client, "arranger.add", {{"position", g_tailStart}, {"end", g_tailEnd}}).at("event").at("id");
	run(project.client, "arranger.setChain", {{"addEvents", {event}}});
	const Json range = {{"start", g_tailStart}, {"end", g_tailEnd}, {"sampleFormat", "float32"}};
	const std::vector<float> timeline = readFile(project.exportedFile(range)).samples;
	CHECK(peakOf(timeline) > 0.01F);
	run(project.client, "arranger.setMode", {{"mode", true}});
	CHECK(firstDifference(readFile(project.exportedFile(range)).samples, timeline) == -1);
	const Json chain = run(project.client, "arranger.get").at("chain");
	const std::vector<float> played =
		readFile(project.exportedFile({{"arrangerChains", {chain}}, {"sampleFormat", "float32"}})).samples;
	CHECK(played.size() == timeline.size());
	CHECK(peakOf(played) == 0.0F);
}

TEST_CASE("a mixdown plays direct routing switch lanes with channels and busses left out",
	"[integration][direct-route-automation]")
{
	Session project;
	const ObjectId source = project.addTrack("Source", 0);
	run(project.client, "track.add", {{"type", "effect"}, {"name", "Unused"}});
	const ObjectId echo =
		run(project.client, "track.add", {{"type", "effect"}, {"name", "Echo"}}).at("channel").at("id").get<ObjectId>();
	run(project.client, "channel.set",
		{{"channel", source},
			{"directRouting", {{"summing", true}, {"routes", {{{"slot", 2}, {"destination", echo}}}}}}});
	ObjectId track = 0;
	const Json all = run(project.client, "project.get");
	for (const Json& each : all.at("channels"))
		if (each.at("id") == source)
			track = each.at("track").get<ObjectId>();
	const Json lane = run(
		project.client, "automationLane.add", {{"track", track}, {"target", {{"type", "directRoute"}, {"number", 2}}}})
						  .at("lane")
						  .at("id");
	run(project.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}, {{"position", 3000}, {"value", 1.0}}}}});
	// Exporting the effect channel alone leaves the unused channel and the output bus out.
	const std::vector<float> samples = readFile(
		project.exportedFile({{"channels", {echo}}, {"start", 1000}, {"end", 5000}, {"sampleFormat", "float32"}}))
										   .samples;
	REQUIRE(samples.size() == 8000);
	for (size_t frame = 0; frame < 4000; ++frame)
	{
		if (frame < 2000)
			REQUIRE(samples[frame * 2] == 0.0f);
		else if (frame >= 2240)
			REQUIRE(samples[frame * 2] == Catch::Approx(static_cast<double>(1000 + frame + 1) / 8192.0));
	}
}

TEST_CASE("a mixdown exports cycle markers, a file per marker and channel", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const ObjectId lead = project.addTrack("Lead", 500);
	const Json track =
		run(project.client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto marker = [&](int64_t position, int64_t end, const char* name)
	{
		return run(project.client, "marker.add",
			{{"track", track}, {"type", "cycle"}, {"position", position}, {"end", end}, {"name", name}})
			.at("marker");
	};
	const Json verse = marker(1000, 2001, "Verse");
	const Json refrain = marker(1500, 3000, "Ref/rain");
	const Json settings = {
		{"channels", {bass, lead}}, {"cycleMarkers", {refrain.at("id"), verse.at("id")}}, {"sampleFormat", "float32"}};
	const Json files = project.exportMixdown(settings).at("files");
	REQUIRE(files.size() == 4);
	const std::vector<std::string> names = {
		"mix - Bass - Ref_rain.wav", "mix - Lead - Ref_rain.wav", "mix - Bass - Verse.wav", "mix - Lead - Verse.wav"};
	for (size_t i = 0; i < files.size(); ++i)
	{
		const Json& file = files.at(i);
		const Json& range = i < 2 ? refrain : verse;
		INFO(file.dump());
		CHECK(fs::u8path(file.at("path").get<std::string>()).filename().u8string() == names[i]);
		CHECK(file.at("cycleMarker") == range.at("id"));
		CHECK(file.at("channel") == (i % 2 == 0 ? bass : lead));
		const std::string alone = project.exportedFile({{"channels", Json::array({file.at("channel")})},
			{"start", range.at("position")}, {"end", range.at("end")}, {"sampleFormat", "float32"}});
		CHECK(firstDifference(readFile(file.at("path").get<std::string>()).samples, readFile(alone).samples) == -1);
	}

	// The marker's name and number are naming attributes, and the counter counts every file.
	const Json scheme = {
		{"attributes", {{{"type", "cycleMarkerId"}}, {{"type", "cycleMarkerName"}}, {{"type", "counter"}}}},
		{"separator", "_"}};
	const Json preview = run(project.client, "mixdown.namingPreview",
		{{"name", "mix"}, {"channels", {bass, lead}}, {"cycleMarkers", {verse.at("id"), refrain.at("id")}},
			{"namingScheme",
				scheme}}).at("names");
	REQUIRE(preview.size() == 4);
	CHECK(preview.at(1) == Json({{"channel", lead}, {"name", verse.at("number").dump() + "_Verse_2"}}));
	CHECK(preview.at(2) == Json({{"channel", bass}, {"name", refrain.at("number").dump() + "_Ref_rain_3"}}));
	const std::string named = project.exportedFile(
		{{"channels", {bass}}, {"cycleMarkers", Json::array({refrain.at("id")})}, {"namingScheme", scheme}});
	CHECK_THAT(named, EndsWith("_Ref_rain_1.wav"));

	// A saved queue entry needs no start and end with them, and exports them where they are then.
	Json entry = settings;
	entry.update({{"folder", (project.folder.path() / "queue").u8string()}, {"name", "queued"}});
	run(project.client, "mixdown.queueAdd", {{"settings", entry}});
	entry.erase("cycleMarkers");
	CHECK_THAT(
		reject(project.client, "mixdown.queueAdd", {{"settings", entry}}), ContainsSubstring("needs start and end"));
	const Json started = run(project.client, "mixdown.queueExport");
	const Json job = gnubase::test::waitForJob(project.client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json queued = job.at("result").at("entries").at(0).at("files");
	REQUIRE(queued.size() == 4);
	CHECK(queued.at(3).at("cycleMarker") == verse.at("id"));
	CHECK_THAT(queued.at(3).at("path").get<std::string>(), EndsWith("queued - Lead - Verse.wav"));

	// Ranges that share a name don't overwrite each other's files, only those there were.
	Json same = settings;
	same.update({{"channels", {bass}}, {"conflicts", "overwrite"},
		{"namingScheme", {{"attributes", {{{"type", "channelName"}}}}}}});
	for (int i = 0; i < 2; ++i)
	{
		const Json shared = project.exportMixdown(same).at("files");
		CHECK_THAT(shared.at(0).at("path").get<std::string>(), EndsWith("Bass.wav"));
		CHECK_THAT(shared.at(1).at("path").get<std::string>(), EndsWith("Bass (2).wav"));
	}

	const Json position =
		run(project.client, "marker.add", {{"track", track}, {"position", 100}}).at("marker").at("id");
	Json refused = {{"folder", (project.folder.path() / "new").u8string()}, {"name", "mix"}};
	refused["cycleMarkers"] = Json::array({position});
	CHECK_THAT(reject(project.client, "mixdown.export", refused), ContainsSubstring("there is no cycle marker"));
	refused["cycleMarkers"] = {verse.at("id"), verse.at("id")};
	CHECK_THAT(reject(project.client, "mixdown.export", refused), ContainsSubstring("twice"));
	refused["arrangerChains"] = Json::array({1});
	CHECK_THAT(reject(project.client, "mixdown.export", refused), ContainsSubstring("not both"));
	CHECK(!fs::exists(project.folder.path() / "new"));
}

TEST_CASE("a mixdown exports an arranger chain in the order of its steps", "[integration]")
{
	Session project;
	const ObjectId ramp = project.addTrack("Ramp", 0);
	run(project.client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const auto event = [&](int64_t position, int64_t end)
	{ return run(project.client, "arranger.add", {{"position", position}, {"end", end}}).at("event").at("id"); };
	const Json a = event(0, 1000);
	const Json b = event(3000, 4500);
	const Json chain = run(project.client, "arranger.addChain", {{"name", "Radio"}}).at("chain").at("id");
	// The repeat modes don't count: a step that repeats forever plays its repeats, and none pauses.
	run(project.client, "arranger.setChain",
		{{"chain", chain},
			{"steps",
				{{{"event", b}, {"repeats", 2}, {"mode", "repeatForever"}},
					{{"event", a}, {"mode", "pauseAfterRepeats"}}, {{"event", b}}}}});
	const Json second = run(project.client, "arranger.addChain", {{"name", "Second"}}).at("chain").at("id");
	run(project.client, "arranger.setChain", {{"chain", second}, {"steps", {{{"event", a}}}}});
	const Json empty = run(project.client, "arranger.addChain", {{"name", "Empty"}}).at("chain").at("id");
	const Json before = run(project.client, "arranger.get");

	const Json file = project
						  .exportMixdown({{"channels", {ramp}}, {"arrangerChains", Json::array({chain})},
							  {"sampleFormat", "float32"}})
						  .at("files")
						  .at(0);
	CHECK(file.at("arrangerChain") == chain);
	const std::vector<float> samples = readFile(file.at("path").get<std::string>()).samples;
	REQUIRE(samples.size() == static_cast<size_t>(2 * ((1500 * 3) + 1000)));
	// The middle of each step, past the short fades where playback jumps.
	const auto check = [&](size_t frame, int64_t timeline)
	{
		INFO("frame " << frame);
		CHECK(samples[frame * 2] == Catch::Approx(static_cast<double>(timeline + 1) / 8192.0));
	};
	check(800, 3800);
	check(1500 + 800, 3800);
	check(3000 + 700, 700);
	check(4000 + 800, 3800);
	CHECK(run(project.client, "arranger.get") == before);

	// The counter runs on through several chains, in the preview as in the export, dry or not.
	const Json scheme = {{"attributes", {{{"type", "channelName"}}, {{"type", "counter"}}}}, {"separator", "_"}};
	Json several = {{"channels", {ramp}}, {"arrangerChains", {chain, second}}, {"namingScheme", scheme}};
	const Json files = project.exportMixdown(several).at("files");
	REQUIRE(files.size() == 2);
	CHECK(files.at(0).at("frames") == samples.size() / 2);
	CHECK(files.at(1).at("frames") == 1000);
	CHECK_THAT(files.at(1).at("path").get<std::string>(), EndsWith("Ramp_2.wav"));
	several["name"] = "mix";
	CHECK(run(project.client, "mixdown.namingPreview", several).at("names") ==
		Json({{{"channel", ramp}, {"name", "Ramp_1"}}, {{"channel", ramp}, {"name", "Ramp_2"}}}));
	several.update({{"name", "path"}, {"processing", "completeSignalPath"}, {"sampleFormat", "float32"}});
	const Json complete = project.exportMixdown(several).at("files");
	REQUIRE(complete.size() == 2);
	CHECK(firstDifference(readFile(complete.at(0).at("path").get<std::string>()).samples, samples) == -1);
	CHECK(complete.at(1).at("frames") == 1000);
	CHECK_THAT(
		reject(project.client, "mixdown.export",
			{{"folder", project.folder.path().u8string()}, {"name", "none"}, {"arrangerChains", Json::array({empty})}}),
		ContainsSubstring("has no steps"));
}

TEST_CASE("a mixdown exports a rack instrument and a folder's group channel with what feeds them", "[integration]")
{
	Session project;
	const Json rack = run(project.client, "track.add",
		{{"type", "rackInstrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}, {"name", "Rack"}});
	const auto synth = rack.at("channel").at("id").get<ObjectId>();
	const Json midi = run(project.client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}, {"output", synth}});
	const Json part =
		run(project.client, "midiPart.add", {{"track", midi.at("track").at("id")}, {"position", 0}, {"length", 48000}})
			.at("part")
			.at("id");
	run(project.client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", gnubase::time::g_ticksPerQuarter / 8}, {"pitch", 60},
					{"velocity", 0.8}}}}});
	const Json folder = run(project.client, "track.add",
		{{"type", "folder"}, {"groupChannel", true}, {"format", "stereo"}, {"name", "Drums"}});
	const auto drums = folder.at("channel").at("id").get<ObjectId>();
	run(project.client, "channel.set", {{"channel", drums}, {"volume", -4.0}});
	run(project.client, "channel.set", {{"channel", project.addTrack("Kick", 200)}, {"output", drums}});

	// What the main mix renders with only the channel in it.
	int64_t captured = 0;
	const auto alone = [&](ObjectId other)
	{
		run(project.client, "channel.set", {{"channel", other}, {"mute", true}});
		run(project.client, "audio.render", {{"frames", 4096}}); // the mutes glide there
		captured += 4096;
		std::vector<float> samples = rendered(project, 0, 5000, captured);
		captured += 5000;
		run(project.client, "channel.set", {{"channel", other}, {"mute", false}});
		REQUIRE(peakOf(samples) > 0.01F);
		return samples;
	};
	const Json files =
		project.exportMixdown({{"channels", {synth, drums}}, {"start", 0}, {"end", 5000}, {"sampleFormat", "float32"}})
			.at("files");
	REQUIRE(files.size() == 2);
	CHECK(files.at(0).at("name") == "Rack");
	CHECK(files.at(1).at("name") == "Drums");
	CHECK(firstDifference(readFile(files.at(0).at("path").get<std::string>()).samples, alone(drums)) == -1);
	CHECK(firstDifference(readFile(files.at(1).at("path").get<std::string>()).samples, alone(synth)) == -1);
}

TEST_CASE("a mixdown exports channels dry or with their complete signal path", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const ObjectId lead = project.addTrack("Lead", 500);
	const ObjectId group = run(project.client, "track.add", {{"type", "group"}, {"name", "Band"}, {"channels", 2}})
							   .at("channel")
							   .at("id")
							   .get<ObjectId>();
	Json main;
	const Json document = run(project.client, "project.get");
	for (const Json& bus : document.at("busses"))
		if (bus.at("mainMix") == true)
			main = bus.at("id");
	const Json eq = {{"bands", {{{"band", 2}, {"on", true}, {"gain", 6.0}}}}};
	run(project.client, "channel.set", {{"channel", bass}, {"output", group}, {"volume", -3.0}, {"eq", eq}});
	run(project.client, "channel.set", {{"channel", group}, {"volume", -5.0}, {"eq", eq}});
	const auto exported = [&](Json parameters)
	{
		parameters.update({{"start", 100}, {"end", 4000}, {"sampleFormat", "float32"}});
		return project.exportMixdown(std::move(parameters)).at("files");
	};
	const auto audio = [&](const Json& file) { return readFile(file.at("path").get<std::string>()).samples; };
	const auto mainAlone = [&](ObjectId other)
	{
		run(project.client, "channel.set", {{"channel", other}, {"mute", true}});
		std::vector<float> samples = audio(exported({{"channels", Json::array({main})}}).at(0));
		run(project.client, "channel.set", {{"channel", other}, {"mute", false}});
		return samples;
	};
	const std::vector<std::vector<float>> plain = {mainAlone(lead), mainAlone(bass)};
	run(project.client, "bus.set",
		{{"bus", main}, {"volume", -7.0}, {"eq", eq}, {"strip", {{"limiter", {{"on", true}, {"threshold", -15.0}}}}}});
	const Json lane =
		run(project.client, "automationLane.add", {{"bus", main}, {"target", {{"type", "strip"}, {"parameter", 0}}}})
			.at("lane")
			.at("id"); // the pre gain
	run(project.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 4.0}}}}});
	const std::vector<std::vector<float>> master = {mainAlone(lead), mainAlone(bass)};
	REQUIRE(firstDifference(plain[0], master[0]) >= 0);

	for (const auto& [processing, expected] :
		{std::pair{"completeSignalPath", &plain}, std::pair{"completeSignalPathMasterFx", &master}})
	{
		INFO(processing);
		const Json files = exported({{"channels", {bass, lead}}, {"processing", processing}});
		REQUIRE(files.size() == 2);
		CHECK(files.at(0).at("channel") == bass);
		CHECK(files.at(0).at("name") == "Bass");
		CHECK_THAT(files.at(1).at("path").get<std::string>(), ContainsSubstring("mix - Lead"));
		CHECK(firstDifference(audio(files.at(0)), expected->at(0)) == -1);
		CHECK(firstDifference(audio(files.at(1)), expected->at(1)) == -1);
	}
	// A group's path has what plays into it, and an output bus is its own.
	const Json groups = exported({{"channels", {group, main}}, {"processing", "completeSignalPath"}});
	CHECK(firstDifference(audio(groups.at(0)), plain[0]) == -1);
	CHECK(groups.at(1).at("channel") == main);

	// An effect channel's path has the return of what is sent to it, not the senders' own outputs: here Bass's group,
	// which the effect channel plays into too, and a direct route into the main mix.
	const Json effect =
		run(project.client, "track.add", {{"type", "effect"}, {"name", "Echo"}, {"channels", 2}, {"output", group}})
			.at("channel")
			.at("id");
	run(project.client, "channel.set",
		{{"channel", bass}, {"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -2.0}}}},
			{"directRouting",
				{{"summing", true}, {"routes", {{{"slot", 2}, {"destination", main}, {"active", true}}}}}}});
	const std::vector<float> returned =
		audio(exported({{"channels", Json::array({effect})}, {"processing", "completeSignalPathMasterFx"}}).at(0));
	run(project.client, "channel.set",
		{{"channel", bass}, {"output", 0}, {"directRouting", {{"routes", {{{"slot", 2}, {"destination", 0}}}}}}});
	const std::vector<float> wet = mainAlone(lead);
	CHECK(peakOf(wet) > 0.0F);
	CHECK(firstDifference(returned, wet) == -1);
	run(project.client, "channel.set",
		{{"channel", bass}, {"output", group}, {"sends", {{{"send", 1}, {"destination", 0}, {"on", false}}}}});

	// A side-chain source isn't in the path of the channel that it keys, nor that one in the source's.
	const Json slot =
		run(project.client, "plugin.insert", {{"channel", bass}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	gnubase::test::waitForPlugin(project.client, slot);
	run(project.client, "plugin.set",
		{{"slot", slot}, {"sideChain", Json::array({{{"input", 0}, {"channel", lead}, {"level", 0.0}}})}});
	const Json keyed = exported({{"channels", {bass, lead}}, {"processing", "completeSignalPathMasterFx"}});
	CHECK(firstDifference(audio(keyed.at(0)), master[0]) == -1);
	CHECK(firstDifference(audio(keyed.at(1)), master[1]) == -1);

	// A track that records from the path adds no clips of its own, whatever its buttons. Monitoring it passes the
	// path's signal on, which stays.
	const Json print = run(project.client, "track.add", {{"type", "audio"}, {"name", "Print"}, {"channels", 2}});
	const Json printer = print.at("channel").at("id");
	run(project.client, "channel.set", {{"channel", printer}, {"input", group}, {"monitor", true}});
	const std::vector<float> monitored = mainAlone(lead);
	REQUIRE(firstDifference(monitored, master[0]) >= 0);
	run(project.client, "audioEvent.add",
		{{"track", print.at("track").at("id")}, {"clip", project.clip}, {"position", 1000}, {"offset", 0},
			{"length", 2000}});
	for (const auto& [monitor, recordEnable, expected] : {std::tuple{false, false, master.data()},
			 std::tuple{false, true, master.data()}, std::tuple{true, false, &monitored}})
	{
		INFO("monitor " << monitor << ", record enable " << recordEnable);
		run(project.client, "channel.set",
			{{"channel", printer}, {"monitor", monitor}, {"recordEnable", recordEnable}});
		const Json file =
			exported({{"channels", Json::array({bass})}, {"processing", "completeSignalPathMasterFx"}}).at(0);
		CHECK(firstDifference(audio(file), *expected) == -1);
	}

	// Dry is before the EQ and the fader.
	const std::vector<float> dry = audio(exported({{"channels", {bass}}, {"processing", "dry"}}).at(0));
	CHECK(dry[0] == Catch::Approx(101.0 / 8192.0));
	CHECK_THAT(reject(project.client, "mixdown.export",
				   {{"folder", project.folder.path().u8string()}, {"name", "x"}, {"channels", Json::array({main})},
					   {"start", 0}, {"end", 1000}, {"processing", "dry"}}),
		ContainsSubstring("only channels render from a point"));
	CHECK_THAT(reject(project.client, "mixdown.export",
				   {{"folder", project.folder.path().u8string()}, {"name", "x"}, {"start", 0}, {"end", 1000},
					   {"processing", "dry"}, {"point", "strip"}}),
		ContainsSubstring("not both"));
	const Json midi = run(project.client, "track.add", {{"type", "midi"}}).at("channel").at("id");
	Json refused = {{"folder", project.folder.path().u8string()}, {"name", "x"}, {"start", 0}, {"end", 1000},
		{"processing", "completeSignalPath"}, {"channels", {bass, bass}}};
	CHECK_THAT(reject(project.client, "mixdown.export", refused), ContainsSubstring("twice"));
	refused["channels"] = Json::array({midi});
	CHECK_THAT(reject(project.client, "mixdown.export", refused), ContainsSubstring("no audio"));
}

TEST_CASE("an export prepares its later renders from the project that it started with", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const ObjectId lead = project.addTrack("Lead", 500);
	run(project.client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json section = run(project.client, "arranger.add", {{"position", 1000}, {"end", 3000}}).at("event").at("id");
	const Json chain = run(project.client, "arranger.addChain", {{"name", "Twice"}}).at("chain").at("id");
	run(project.client, "arranger.setChain", {{"chain", chain}, {"steps", {{{"event", section}, {"repeats", 2}}}}});
	const Json markers = run(project.client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}});
	const auto cycle = [&](int64_t position, int64_t end)
	{
		return run(project.client, "marker.add",
			{{"track", markers.at("track").at("id")}, {"type", "cycle"}, {"position", position}, {"end", end}})
			.at("marker")
			.at("id");
	};
	const Json ranges = {cycle(0, 2000), cycle(3000, 5000)};
	Json settings = {{"name", "x"}, {"channels", {bass, lead}}, {"sampleFormat", "float32"}};
	const bool chained = GENERATE(false, true);
	const char* processing = GENERATE("insertsAndStrip", "completeSignalPath");
	const bool queued = GENERATE(false, true);
	INFO((chained ? "arranger chain, " : "cycle markers, ") << processing << (queued ? ", queued" : ""));
	settings["processing"] = processing;
	settings[chained ? "arrangerChains" : "cycleMarkers"] = chained ? Json::array({chain}) : ranges;
	const auto audio = [](const Json& files)
	{
		std::vector<std::vector<float>> samples;
		for (const Json& file : files)
			samples.push_back(readFile(file.at("path").get<std::string>()).samples);
		return samples;
	};
	const std::vector<std::vector<float>> expected = audio(project.exportMixdown(settings).at("files"));
	REQUIRE(expected.size() == (chained ? 2 : 4));
	settings["folder"] = (project.folder.path() / "edited").u8string();
	if (queued)
		run(project.client, "mixdown.queueAdd", {{"settings", settings}});
	// Its first render runs while another client edits, so all others are made after that.
	Client remote(project.engine, "remote");
	const Json job = gnubase::test::whileHeld(project.engine, project.client,
		queued ? "mixdown.queueExport" : "mixdown.export", queued ? Json::object() : settings,
		[&](uint64_t)
		{
			run(remote, "channel.set", {{"channel", bass}, {"volume", -20.0}});
			run(remote, "arranger.set", {{"event", section}, {"end", 1500}});
			run(remote, "track.remove", {{"track", markers.at("track").at("id")}});
			const Json tracks = run(remote, "project.get").at("tracks");
			for (const Json& track : tracks)
				if (track.at("channel") == lead)
					run(remote, "track.remove", {{"track", track.at("id")}});
		});
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json& result = job.at("result");
	const std::vector<std::vector<float>> actual =
		audio(queued ? result.at("entries").at(0).at("files") : result.at("files"));
	REQUIRE(actual.size() == expected.size());
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("file " << i);
		CHECK(peakOf(expected[i]) > 0.0F);
		CHECK(firstDifference(actual[i], expected[i]) == -1);
	}
}

TEST_CASE("an editor's solo is in every export, whatever its range and effects (#3073)", "[integration]")
{
	// Two parts (Solo Editor) or two drum sounds (Solo Instrument) on one track, another track beside it. With the
	// solo, each export has what it has without it once all else is muted.
	const bool instrument = GENERATE(false, true);
	const bool queued = GENERATE(false, true);
	CAPTURE(instrument, queued);
	Session project;
	Client& client = project.client;
	Json solo = {{"editor", "window"}, {instrument ? "soloInstrument" : "soloEditor", true}};
	Json unsoloed; // the parts and events, or the notes, that the solo silences
	Json part;
	ObjectId channel = 0;
	if (instrument)
	{
		const Json added = run(client, "track.add",
			{{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}, {"name", "Drums"}});
		channel = added.at("channel").at("id").get<ObjectId>();
		const Json track = added.at("track").at("id");
		run(client, "track.set",
			{{"track", track}, {"drumMap", run(client, "project.get").at("drumMaps").at(0).at("id")}});
		part = run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 6000}}).at("part").at("id");
		const auto ticks = [](int64_t samples)
		{ return samples * 2 * gnubase::time::g_ticksPerQuarter / 48000; }; // 120 bpm
		const Json notes = run(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", ticks(2000)}, {"pitch", 36}, {"velocity", 0.9}},
						{{"position", ticks(2500)}, {"length", ticks(2000)}, {"pitch", 48}, {"velocity", 0.9}}}}})
							   .at("notes");
		solo["selection"] = Json::array({{{"part", part}, {"note", notes.at(0).at("id")}}});
		unsoloed = notes.at(1).at("id");
	}
	else
	{
		channel = project.addTrack("Two parts", 0, 2000);
		const Json first = run(client, "project.get").at("audioEvents").at(0);
		part = run(client, "event.toPart", {{"events", {first.at("id")}}}).at("events").at(0);
		const Json second = run(client, "audioEvent.add",
			{{"track", first.at("track")}, {"clip", project.clip}, {"position", 2500}, {"offset", 0}, {"length", 2000}})
								.at("event")
								.at("id");
		unsoloed = Json::array({second});
		project.addTrack("Other", 1000, 3000);
		const Json events = run(client, "project.get").at("audioEvents");
		for (const Json& event : events)
			if (event.at("track") != first.at("track"))
				unsoloed.push_back(event.at("id"));
	}
	const auto mute = [&](bool on)
	{
		if (instrument)
			run(client, "note.set", {{"part", part}, {"notes", {{{"id", unsoloed}, {"mute", on}}}}});
		else
			run(client, "event.set", {{"events", unsoloed}, {"mute", on}});
	};

	// The same 5000 samples as the locators' range, a cycle marker and an arranger chain, with each processing.
	const Json markers = run(client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json marker =
		run(client, "marker.add", {{"track", markers}, {"type", "cycle"}, {"position", 0}, {"end", 5000}})
			.at("marker")
			.at("id");
	run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json section = run(client, "arranger.add", {{"position", 0}, {"end", 5000}}).at("event").at("id");
	const Json chain = run(client, "arranger.addChain", {{"name", "Once"}}).at("chain").at("id");
	run(client, "arranger.setChain", {{"chain", chain}, {"steps", {{{"event", section}}}}});
	std::vector<Json> exports;
	for (const Json& range : {Json{{"start", 0}, {"end", 5000}}, Json{{"cycleMarkers", Json::array({marker})}},
			 Json{{"arrangerChains", Json::array({chain})}}})
		for (const char* processing : {"insertsAndStrip", "dry", "completeSignalPath", "completeSignalPathMasterFx"})
		{
			Json settings = {{"folder", project.folder.path().u8string()}, {"name", "x"}, {"channels", {channel}},
				{"sampleFormat", "float32"}, {"processing", processing}};
			settings.update(range);
			exports.push_back(std::move(settings));
			if (queued)
				run(client, "mixdown.queueAdd", {{"settings", exports.back()}});
		}
	const auto audio = [](const Json& result)
	{ return readFile(result.at("files").at(0).at("path").get<std::string>()).samples; };
	// During the queue's job, once its first render runs: what the entries play is from when the command started.
	const auto exported = [&](const std::function<void()>& during = [] {})
	{
		std::vector<std::vector<float>> files;
		if (queued)
		{
			const Json job = gnubase::test::whileHeld(project.engine, client, "mixdown.queueExport", Json::object(),
				[&during](uint64_t /*job*/) { during(); });
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			for (const Json& entry : job.at("result").at("entries"))
				files.push_back(audio(entry));
		}
		else
		{
			for (const Json& settings : exports)
				files.push_back(audio(run(client, "mixdown.export", settings)));
		}
		REQUIRE(files.size() == exports.size());
		return files;
	};

	const std::vector<std::vector<float>> everything = exported();
	mute(true);
	const std::vector<std::vector<float>> expected = exported();
	mute(false);
	run(client, "editor.open",
		{{"editor", "window"}, {"parts", Json::array({part})}, {"content", instrument ? "drum" : "audioPart"}});
	run(client, "editor.set", solo);
	const std::vector<std::vector<float>> soloed =
		exported([&] { run(client, "editor.close", {{"editor", "window"}}); });
	for (size_t i = 0; i < exports.size(); ++i)
	{
		INFO(exports[i].dump());
		CHECK(peakOf(expected[i]) > 0.01F);
		CHECK(firstDifference(everything[i], expected[i]) != -1);
		CHECK(firstDifference(soloed[i], expected[i]) == -1);
	}
}

TEST_CASE("a MIDI editor's solo silences the other tracks' MIDI in every export (#3073)", "[integration]")
{
	// Two instrument tracks, a key editor's Solo Editor on the second one's part: the first one's files are silent,
	// also those with its complete signal path, which the second one's part doesn't play into, and also of its freeze
	// file.
	const bool frozen = GENERATE(false, true);
	CAPTURE(frozen);
	Session project;
	Client& client = project.client;
	std::vector<ObjectId> channels;
	Json tracks = Json::array();
	Json part; // the second track's
	for (const char* name : {"First", "Second"})
	{
		const Json added = run(client, "track.add",
			{{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}, {"name", name}});
		channels.push_back(added.at("channel").at("id").get<ObjectId>());
		tracks.push_back(added.at("track").at("id"));
		part = run(client, "midiPart.add", {{"track", tracks.back()}, {"position", 0}, {"length", 4000}})
				   .at("part")
				   .at("id");
		const int64_t length = gnubase::time::g_ticksPerQuarter / 12; // 2000 samples at 120 bpm
		run(client, "note.add",
			{{"part", part}, {"notes", {{{"position", 0}, {"length", length}, {"pitch", 60}, {"velocity", 0.9}}}}});
	}
	if (frozen)
		run(client, "track.freeze", {{"tracks", {tracks.at(0)}}, {"tail", 0}});

	const Json markers = run(client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json marker =
		run(client, "marker.add", {{"track", markers}, {"type", "cycle"}, {"position", 0}, {"end", 4000}})
			.at("marker")
			.at("id");
	run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json section = run(client, "arranger.add", {{"position", 0}, {"end", 4000}}).at("event").at("id");
	const Json chain = run(client, "arranger.addChain", {{"name", "Once"}}).at("chain").at("id");
	run(client, "arranger.setChain", {{"chain", chain}, {"steps", {{{"event", section}}}}});
	const auto peaks = [&](Json settings)
	{
		settings.update({{"channels", channels}, {"sampleFormat", "float32"}});
		std::map<ObjectId, float> result;
		const Json exported = project.exportMixdown(std::move(settings));
		for (const Json& file : exported.at("files"))
			result[file.at("channel").get<ObjectId>()] = peakOf(readFile(file.at("path").get<std::string>()).samples);
		REQUIRE(result.size() == 2);
		return result;
	};

	run(client, "editor.open", {{"editor", "window"}, {"parts", Json::array({part})}, {"content", "key"}});
	for (const Json& range : {Json{{"start", 0}, {"end", 4000}}, Json{{"cycleMarkers", Json::array({marker})}},
			 Json{{"arrangerChains", Json::array({chain})}}})
		for (const char* processing : {"insertsAndStrip", "dry", "completeSignalPath", "completeSignalPathMasterFx"})
		{
			Json settings = range;
			settings["processing"] = processing;
			INFO(settings.dump());
			run(client, "editor.set", {{"editor", "window"}, {"soloEditor", false}});
			std::map<ObjectId, float> all = peaks(settings);
			CHECK(all[channels[0]] > 0.01F);
			CHECK(all[channels[1]] > 0.01F);
			run(client, "editor.set", {{"editor", "window"}, {"soloEditor", true}});
			std::map<ObjectId, float> soloed = peaks(settings);
			CHECK(soloed[channels[0]] == 0.0F);
			CHECK(soloed[channels[1]] == all[channels[1]]);
		}
}

TEST_CASE("a quick export with an editor's solo goes over what the solo plays (#3073)", "[integration]")
{
	Session project;
	Client& client = project.client;
	project.addTrack("Soloed", 2500, 1500);
	const Json event = run(client, "project.get").at("audioEvents").at(0).at("id");
	const Json part = run(client, "event.toPart", {{"events", {event}}}).at("events").at(0);
	const std::vector<float> expected = readFile(project.exportedFile({{"start", 2500}, {"end", 4000}})).samples;
	REQUIRE(peakOf(expected) > 0.01F);
	project.addTrack("Other", 1000, 5000);
	run(client, "editor.open", {{"editor", "window"}, {"parts", Json::array({part})}, {"content", "audioPart"}});
	run(client, "editor.set", {{"editor", "window"}, {"soloEditor", true}});
	const fs::path path = project.folder.path() / "quick.wav";
	run(client, "mixdown.quickExport", {{"path", path.u8string()}});
	CHECK(firstDifference(readFile(path.u8string()).samples, expected) == -1);
}

TEST_CASE("a mixdown keeps the split outputs of a slot when it leaves out a track above", "[integration]")
{
	Session project;
	const ObjectId above = project.addTrack("Above", 0, 3000);
	const ObjectId source = project.addTrack("Source", 500);
	const Json slot =
		run(project.client, "plugin.insert", {{"channel", source}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	gnubase::test::waitForPlugin(project.client, slot);
	const auto addSide = [&](const char* name, double pan)
	{
		const Json side = run(project.client, "track.add", {{"type", "group"}, {"format", "mono"}, {"name", name}});
		const auto channel = side.at("channel").at("id").get<ObjectId>();
		run(project.client, "channel.set", {{"channel", channel}, {"pan", pan}});
		return channel;
	};
	const ObjectId left = addSide("Left", -1.0);
	const ObjectId right = addSide("Right", 0.5);
	run(project.client, "plugin.set", {{"slot", slot}, {"split", {{"left", left}, {"right", right}}}});
	const Json range = {{"start", 100}, {"end", 4000}, {"sampleFormat", "float32"}};
	const auto exported = [&] { return readFile(project.exportedFile(range)).samples; };
	const auto path = [&]
	{
		Json parameters = range;
		parameters.update({{"channels", Json::array({source})}, {"processing", "completeSignalPath"}});
		return readFile(project.exportedFile(std::move(parameters))).samples;
	};
	Json aboveTrack;
	const Json tracks = run(project.client, "project.get").at("tracks");
	for (const Json& track : tracks)
		if (track.value("channel", ObjectId{0}) == above)
			aboveTrack = track.at("id");

	const std::vector<float> pathBelow = path();
	run(project.client, "track.set", {{"track", aboveTrack}, {"enabled", false}});
	const std::vector<float> mixBelow = exported();
	// A destination that isn't heard stays the slot's: its side is silent, and none of it plays into the source.
	run(project.client, "channel.set", {{"channel", right}, {"solo", true}});
	const std::vector<float> oneSide = exported();
	run(project.client, "channel.set", {{"channel", right}, {"solo", false}});

	run(project.client, "track.remove", {{"track", aboveTrack}});
	const std::vector<float> alone = exported();
	run(project.client, "channel.set", {{"channel", left}, {"mute", true}});
	const std::vector<float> leftMuted = exported();
	REQUIRE(peakOf(alone) > 0.1F);
	REQUIRE(peakOf(leftMuted) > 0.1F);
	REQUIRE(firstDifference(alone, leftMuted) >= 0);
	CHECK(firstDifference(mixBelow, alone) == -1);
	CHECK(firstDifference(pathBelow, alone) == -1);
	CHECK(firstDifference(oneSide, leftMuted) == -1);
}

TEST_CASE("a mixdown that asks about conflicts is refused while its files exist", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	Json settings = {{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"channels", {bass}}, {"start", 0},
		{"end", 1000}, {"channelMode", "split"}, {"conflicts", "ask"}};
	const auto conflicts = [&]
	{ return run(project.client, "mixdown.conflicts", {{"settings", settings}}).at("files"); };
	CHECK(conflicts().empty());
	const Json files = run(project.client, "mixdown.export", settings).at("files");
	REQUIRE(files.size() == 2);
	CHECK(conflicts() == Json({files.at(0).at("path"), files.at(1).at("path")}));
	CHECK_THAT(reject(project.client, "mixdown.export", settings), ContainsSubstring("exists already"));

	// The queue asks for its entries that do, and takes the answer.
	run(project.client, "mixdown.queueAdd", {{"settings", settings}});
	Json unique = settings;
	unique["conflicts"] = "unique";
	run(project.client, "mixdown.queueAdd", {{"settings", unique}});
	CHECK(run(project.client, "mixdown.conflicts").at("files") == conflicts());
	CHECK_THAT(reject(project.client, "mixdown.queueExport", Json::object()), ContainsSubstring("exists already"));
	const Json started = run(project.client, "mixdown.queueExport", {{"conflicts", "overwrite"}});
	const Json job = gnubase::test::waitForJob(project.client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json entries = job.at("result").at("entries");
	CHECK(entries.at(0).at("files").at(0).at("path") == files.at(0).at("path"));
	CHECK_THAT(entries.at(1).at("files").at(0).at("path").get<std::string>(), EndsWith("mix-L (2).wav"));
}

TEST_CASE("the question about conflicts names every file that overwriting replaces", "[integration]")
{
	Session project;
	const ObjectId first = project.addTrack("Vox", 0);
	const ObjectId second = project.addTrack("Vox", 500);
	Json settings = {{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"channels", {first, second}},
		{"start", 0}, {"end", 1000}, {"conflicts", "ask"}};
	const auto paths = [](const Json& files)
	{
		Json result = Json::array();
		for (const Json& file : files)
			result.push_back(file.at("path"));
		return result;
	};
	const Json written = paths(run(project.client, "mixdown.export", settings).at("files"));
	REQUIRE(written.size() == 2);
	CHECK_THAT(written.at(0).get<std::string>(), EndsWith("mix - Vox.wav"));
	CHECK_THAT(written.at(1).get<std::string>(), EndsWith("mix - Vox (2).wav"));
	for (const char* conflicts : {"ask", "unique", "overwrite"})
	{
		settings["conflicts"] = conflicts;
		CHECK(run(project.client, "mixdown.conflicts", {{"settings", settings}}).at("files") == written);
	}
	CHECK(paths(run(project.client, "mixdown.export", settings).at("files")) == written);

	// Two jobs of the queue that write the same files: each is named once.
	settings["conflicts"] = "ask";
	run(project.client, "mixdown.queueAdd", {{"settings", settings}});
	run(project.client, "mixdown.queueAdd", {{"settings", settings}});
	CHECK(run(project.client, "mixdown.conflicts").at("files") == written);
}

TEST_CASE("cancelling an export of several ranges removes every file", "[integration]")
{
	Session project;
	project.addTrack("Ramp", 0);
	const Json track =
		run(project.client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id");
	const double rate = run(project.client, "project.get").at("sampleRate").get<double>();
	Json markers = Json::array();
	for (const int64_t end : {int64_t{100}, static_cast<int64_t>(rate * 3600.0)})
		markers.push_back(
			run(project.client, "marker.add", {{"track", track}, {"type", "cycle"}, {"position", 0}, {"end", end}})
				.at("marker")
				.at("id"));
	// The second render takes an hour, in real time: the job ends only by its cancellation.
	const Result started = project.client.call("mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "long"}, {"cycleMarkers", markers},
			{"realTime", true}});
	REQUIRE(started.ok());
	const auto id = started.value.at("job").at("id").get<uint64_t>();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(1);
	while (run(project.client, "job.get", {{"job", id}}).at("job").at("progress").get<double>() < 0.5)
	{
		REQUIRE(std::chrono::steady_clock::now() < deadline);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	run(project.client, "job.cancel", {{"job", id}});
	CHECK(gnubase::test::waitForJob(project.client, id).at("state") == "cancelled");
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
}

namespace
{
	// The content of a WAV or AIFF file's chunk, empty without it.
	std::string chunkOf(const std::string& path, const std::string& id)
	{
		std::ifstream file(fs::u8path(path), std::ios::binary);
		const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
		const bool bigEndian = bytes.compare(0, 4, "FORM") == 0;
		const auto size = [&](size_t at)
		{
			size_t value = 0;
			for (size_t i = 0; i < 4; ++i)
				value |= static_cast<size_t>(static_cast<uint8_t>(bytes.at(at + i))) << (8 * (bigEndian ? 3 - i : i));
			return value;
		};
		for (size_t at = 12; at + 8 <= bytes.size(); at += 8 + size(at + 4) + (size(at + 4) % 2))
			if (bytes.compare(at, 4, id) == 0)
				return bytes.substr(at + 8, size(at + 4));
		return {};
	}

	// Where an event on a musical track starts at a fixed tempo, in samples at 48 kHz.
	int64_t startOf(const Json& event, double tempo = 120.0)
	{
		return gnubase::time::TempoMap{tempo}.toSamples(event.at("position").get<gnubase::time::Ticks>(), 48000.0);
	}

	uint32_t word(const std::string& bytes, size_t at)
	{
		uint32_t value = 0;
		for (size_t i = 0; i < 4; ++i)
			value |= static_cast<uint32_t>(static_cast<uint8_t>(bytes.at(at + i))) << (8 * i);
		return value;
	}

	// The markers of a WAV file's cue and associated data list chunks: name, position, length.
	std::vector<std::tuple<std::string, uint32_t, uint32_t>> fileMarkers(const std::string& path)
	{
		const std::string cue = chunkOf(path, "cue ");
		std::map<uint32_t, std::tuple<std::string, uint32_t, uint32_t>> byId;
		for (size_t i = 0; !cue.empty() && i < word(cue, 0); ++i)
			byId[word(cue, 4 + (i * 24))] = {"", word(cue, 4 + (i * 24) + 20), 0};
		const std::string list = chunkOf(path, "LIST");
		for (size_t at = 4; at + 8 <= list.size(); at += 8 + word(list, at + 4) + (word(list, at + 4) % 2))
		{
			auto& marker = byId.at(word(list, at + 8));
			if (list.compare(at, 4, "labl") == 0)
				std::get<0>(marker) = std::string(list.c_str() + at + 12);
			else if (list.compare(at, 4, "ltxt") == 0)
				std::get<2>(marker) = word(list, at + 12);
		}
		std::vector<std::tuple<std::string, uint32_t, uint32_t>> markers;
		markers.reserve(byId.size());
		for (const auto& [id, marker] : byId)
			markers.push_back(marker);
		return markers;
	}
}

TEST_CASE("a mixdown's marker chunk has the markers of the chosen tracks where the file plays them", "[integration]")
{
	Session project;
	project.addTrack("Bass", 0);
	const auto markerTrack = [&]
	{ return run(project.client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id"); };
	const Json cues = markerTrack();
	const Json other = markerTrack();
	const auto mark = [&](const Json& track, Json marker)
	{
		marker["track"] = track;
		return run(project.client, "marker.add", marker).at("marker").at("id");
	};
	mark(cues, {{"type", "position"}, {"position", 500}, {"name", "Before"}});
	mark(cues, {{"type", "position"}, {"position", 1000}, {"name", "Hit"}});
	mark(cues, {{"type", "position"}, {"position", 4000}, {"name", "At the end"}});
	const Json verse = mark(cues, {{"type", "cycle"}, {"position", 2000}, {"end", 5000}, {"name", "Vers\xc3\xb3"}});
	mark(other, {{"type", "position"}, {"position", 3000}, {"name", "Other"}});

	using Markers = std::vector<std::tuple<std::string, uint32_t, uint32_t>>;
	const Json range = {{"start", 1000}, {"end", 4000}};
	const auto exported = [&](Json settings, const Json& tracks)
	{
		settings["markerChunk"] = tracks;
		return project.exportedFile(settings);
	};
	// At the file's sample rate, a cycle marker cut to the file.
	CHECK(fileMarkers(exported(range, Json::array({cues}))) == Markers{{"Hit", 0, 0}, {"Vers\xc3\xb3", 1000, 2000}});
	Json half = range;
	half["sampleRate"] = 24000;
	const std::string both = exported(half, {cues, other});
	CHECK(fileMarkers(both) == Markers{{"Hit", 0, 0}, {"Vers\xc3\xb3", 500, 1000}, {"Other", 1000, 0}});
	CHECK(readFile(both).info.frames == 1500);
	CHECK(fileMarkers(project.exportedFile(range)).empty());
	CHECK(fileMarkers(exported({{"cycleMarkers", Json::array({verse})}}, Json::array({cues}))) ==
		Markers{{"At the end", 2000, 0}, {"Vers\xc3\xb3", 0, 3000}});

	// An arranger chain plays its steps' markers again with each repeat.
	const Json arranger = run(project.client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json section = run(project.client, "arranger.add", {{"position", 900}, {"end", 1200}}).at("event").at("id");
	const Json chain = run(project.client, "arranger.get").at("chains").at(0).at("id");
	run(project.client, "arranger.setChain",
		{{"chain", chain}, {"steps", Json::array({{{"event", section}, {"repeats", 2}}})}});
	CHECK(fileMarkers(exported({{"arrangerChains", Json::array({chain})}}, Json::array({cues}))) ==
		Markers{{"Hit", 100, 0}, {"Hit", 400, 0}});

	Json refused = range;
	refused.update(
		{{"folder", project.folder.path().u8string()}, {"name", "no"}, {"markerChunk", Json::array({cues})}});
	Json flac = refused;
	flac["format"] = "flac";
	CHECK_THAT(reject(project.client, "mixdown.export", flac), ContainsSubstring("WAV files only"));
	refused["markerChunk"] = Json::array({verse});
	CHECK_THAT(reject(project.client, "mixdown.export", refused), ContainsSubstring("no marker track"));
}

TEST_CASE("a mixdown's iXML chunk has the project, its frame rate and tempo, and the channels", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass & <Lead>", 0);
	run(project.client, "project.set", {{"name", "Song"}, {"frameRate", "29.97dfps"}, {"startTime", 10.0}});
	run(project.client, "settings.set", {{"values", {{"audio.broadcastAuthor", "Me"}}}});
	run(project.client, "project.set", {{"tempo", 97.5}});
	const std::string format = GENERATE("wav", "aiff");
	INFO(format);
	const auto document = [&](Json settings)
	{
		settings.update({{"channels", {bass}}, {"format", format}, {"start", 480}, {"end", 960}});
		const std::string text = chunkOf(project.exportedFile(settings), "iXML");
		INFO(text);
		auto parsed = std::make_unique<pugi::xml_document>();
		REQUIRE(parsed->load_string(text.c_str()));
		return parsed;
	};
	const auto full = document({{"ixml", {{"tempo", true}, {"dualMono", true}}}, {"sampleRate", 96000}});
	const auto value = [](const pugi::xml_document& from, const char* path)
	{ return std::string(from.select_node(path).node().text().get()); };
	CHECK(value(*full, "/BWFXML/PROJECT") == "Song");
	CHECK(value(*full, "/BWFXML/BEXT/BWF_ORIGINATOR") == "Me");
	CHECK(value(*full, "/BWFXML/SPEED/TIMECODE_RATE") == "30000/1001");
	CHECK(value(*full, "/BWFXML/SPEED/TIMECODE_FLAG") == "DF");
	CHECK(value(*full, "/BWFXML/SPEED/FILE_SAMPLE_RATE") == "96000");
	CHECK(value(*full, "/BWFXML/SPEED/AUDIO_BIT_DEPTH") == "24");
	CHECK(value(*full, "/BWFXML/SPEED/TIMESTAMP_SAMPLES_SINCE_MIDNIGHT_LO") == "960960");
	CHECK(value(*full, "/BWFXML/TRACK_LIST/TRACK_COUNT") == "2");
	CHECK(value(*full, "/BWFXML/TRACK_LIST/TRACK[1]/NAME") == "Bass & <Lead>");
	CHECK(value(*full, "/BWFXML/TRACK_LIST/TRACK[1]/FUNCTION") == "L-MIX");
	CHECK(value(*full, "/BWFXML/TRACK_LIST/TRACK[2]/FUNCTION") == "R-MIX");
	CHECK(value(*full, "/BWFXML/ASWG/tempo") == "97.5");
	CHECK(value(*full, "/BWFXML/ASWG/timeSig") == "4/4");

	const auto plain = document({{"ixml", Json::object()}});
	CHECK(value(*plain, "/BWFXML/TRACK_LIST/TRACK[1]/FUNCTION") == "LEFT");
	CHECK(value(*plain, "/BWFXML/TRACK_LIST/TRACK[2]/FUNCTION") == "RIGHT");
	CHECK(plain->select_node("/BWFXML/ASWG/tempo").node().empty());
	// The mono files of a split export say which speaker they are.
	const Json split = project.exportMixdown({{"channels", {bass}}, {"format", format}, {"channelMode", "split"},
		{"ixml", Json::object()}, {"start", 0}, {"end", 480}});
	CHECK_THAT(chunkOf(split.at("files").at(1).at("path").get<std::string>(), "iXML"),
		ContainsSubstring("<TRACK_COUNT>1</TRACK_COUNT>") && ContainsSubstring("<FUNCTION>R</FUNCTION>"));

	CHECK_THAT(reject(project.client, "mixdown.export",
				   {{"folder", project.folder.path().u8string()}, {"name", "no"}, {"format", "flac"},
					   {"ixml", Json::object()}, {"start", 0}, {"end", 480}}),
		ContainsSubstring("WAV and AIFF"));
}

TEST_CASE("After Export takes a mixdown's files into the pool or onto new tracks as one undo step", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const ObjectId lead = project.addTrack("Lead", 500);
	const Json folder = run(project.client, "poolFolder.add", {{"name", "Mixdowns"}}).at("folder").at("id");
	const auto state = [&] { return run(project.client, "project.get"); };
	const auto byId = [](const Json& objects, const Json& id)
	{
		const auto found =
			std::find_if(objects.begin(), objects.end(), [&id](const Json& object) { return object.at("id") == id; });
		REQUIRE(found != objects.end());
		return *found;
	};
	const Json before = state();

	const Json pooled = project.exportMixdown({{"channels", {bass, lead}}, {"start", 1000}, {"end", 4000},
		{"afterExport", "insertToPool"}, {"poolFolder", folder}});
	REQUIRE(pooled.at("clips").size() == 2);
	CHECK(!pooled.contains("tracks"));
	Json after = state();
	CHECK(after.at("tracks").size() == before.at("tracks").size());
	for (size_t i = 0; i < 2; ++i)
	{
		const Json clip = byId(after.at("clips"), pooled.at("clips").at(i));
		CHECK(clip.at("folder") == folder);
		CHECK(byId(after.at("media"), clip.at("media")).at("path") == pooled.at("files").at(i).at("path"));
	}
	run(project.client, "history.undo");
	CHECK(state().at("clips") == before.at("clips"));
	CHECK(fs::exists(fs::u8path(pooled.at("files").at(0).at("path").get<std::string>()))); // undo keeps the files

	// A track per channel, with an event per range where it starts.
	const Json markers =
		run(project.client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id");
	Json ranges = Json::array();
	for (const int start : {1000, 3000})
		ranges.push_back(run(project.client, "marker.add",
			{{"track", markers}, {"type", "cycle"}, {"position", start}, {"end", start + 1000}})
				.at("marker")
				.at("id"));
	const Json placed = project.exportMixdown({{"channels", {bass, lead}}, {"cycleMarkers", ranges},
		{"sampleRate", 24000}, {"afterExport", "createAudioTrack"}});
	REQUIRE(placed.at("tracks").size() == 2);
	REQUIRE(placed.at("events").size() == 4);
	after = state();
	CHECK(byId(after.at("tracks"), placed.at("tracks").at(0)).at("name") == "Bass");
	CHECK(byId(after.at("tracks"), placed.at("tracks").at(1)).at("name") == "Lead");
	for (size_t i = 0; i < 4; ++i)
	{
		INFO(i);
		const Json event = byId(after.at("audioEvents"), placed.at("events").at(i));
		CHECK(event.at("track") == placed.at("tracks").at(i % 2));
		CHECK(startOf(event) == (i < 2 ? 1000 : 3000));
	}
	run(project.client, "history.undo");
	CHECK(state().at("tracks").size() == before.at("tracks").size() + 1);

	// Split files each get a track.
	const Json split = project.exportMixdown({{"channels", {bass}}, {"start", 0}, {"end", 1000},
		{"channelMode", "split"}, {"afterExport", "createAudioTrack"}});
	REQUIRE(split.at("tracks").size() == 2);
	CHECK(byId(state().at("tracks"), split.at("tracks").at(1)).at("name") == "Bass-R");

	// The export queue inserts each entry's files once all are written.
	run(project.client, "mixdown.queueAdd",
		{{"settings",
			{{"folder", project.folder.path().u8string()}, {"name", "queued"}, {"channels", {bass}}, {"start", 200},
				{"end", 900}, {"afterExport", "createAudioTrack"}}}});
	const Json started = run(project.client, "mixdown.queueExport");
	const Json job = gnubase::test::waitForJob(project.client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json event = job.at("result").at("entries").at(0).at("events").at(0);
	CHECK(startOf(byId(state().at("audioEvents"), event)) == 200);

	Json refused = {{"folder", project.folder.path().u8string()}, {"name", "no"}, {"start", 0}, {"end", 100},
		{"poolFolder", folder}};
	CHECK_THAT(reject(project.client, "mixdown.export", refused), ContainsSubstring("poolFolder"));
	refused["afterExport"] = "insertToPool";
	refused["poolFolder"] = 99999;
	CHECK_THAT(reject(project.client, "mixdown.export", refused), ContainsSubstring("no pool folder"));
}

TEST_CASE("After Export makes audio tracks in the 3D or Ambisonics format of the files (#188, #190)", "[integration]")
{
	Session project;
	const std::string format = GENERATE("7.1.4", "5.1.2", "1OA");
	CAPTURE(format);
	const auto [channel, bus] = project.addFormatTrack(format);
	const Json range = {{"channels", {bus}}, {"start", 0}, {"end", 4000}, {"sampleFormat", "float32"}};
	const auto formatOf = [&project](const Json& track)
	{
		const Json state = run(project.client, "project.get");
		for (const Json& each : state.at("channels"))
			if (each.at("track") == track)
				return each.at("format").get<std::string>();
		return std::string();
	};

	SECTION("on a new track, whose channels play on their own speakers")
	{
		Json parameters = range;
		parameters["afterExport"] = "createAudioTrack";
		const Json placed = project.exportMixdown(parameters);
		CHECK(placed.at("files").at(0).at("format") == format);
		REQUIRE(placed.at("tracks").size() == 1);
		const Json track = placed.at("tracks").at(0);
		CHECK(formatOf(track) == format);
		const std::vector<float> exported = readFile(placed.at("files").at(0).at("path").get<std::string>()).samples;
		REQUIRE(peakOf(exported) > 0.0F);
		const Json state = run(project.client, "project.get");
		for (const Json& each : state.at("channels"))
			if (each.at("track") == track)
				run(project.client, "channel.set", {{"channel", each.at("id")}, {"output", bus}});
		run(project.client, "channel.set", {{"channel", channel}, {"mute", true}});
		CHECK(firstDifference(readFile(project.exportedFile(range)).samples, exported) == -1);
	}

	SECTION("on mono tracks for split files")
	{
		Json parameters = range;
		parameters["afterExport"] = "createAudioTrack";
		parameters["channelMode"] = "split";
		const Json placed = project.exportMixdown(parameters);
		CHECK(placed.at("tracks").size() == speakers(formatFromName(format).value_or(ChannelFormat::None)).size());
		for (const Json& track : placed.at("tracks"))
			CHECK(formatOf(track) == "mono");
	}

	SECTION("in a new project")
	{
		Json parameters = range;
		parameters["afterExport"] = "createNewProject";
		const Json made = project.exportMixdown(parameters);
		run(project.client, "project.load", {{"path", made.at("project")}});
		const Json created = run(project.client, "project.get");
		REQUIRE(created.at("tracks").size() == 1);
		CHECK(formatOf(created.at("tracks").at(0).at("id")) == format);
	}
}

TEST_CASE("After Export plays a surround Ogg Vorbis file on the speakers it was exported from (#3117)", "[integration]")
{
	Session project;
	// Vorbis has 5.1 and 7.1. The others it takes for another layout with as many channels.
	const std::string format =
		GENERATE("LRC", "LRS", "LRC+LFE", "quadro", "5.0", "5.1", "7.0", "7.1", "5.0.2", "5.1.2", "6.0 cine", "1OA");
	CAPTURE(format);
	constexpr float step = 0.08F; // each speaker's level is this much above the one before
	const auto [channel, bus] = project.addFormatTrack(format, step);
	const Json range = {{"channels", {bus}}, {"start", 0}, {"end", 6000}};
	Json parameters = range;
	parameters.update({{"format", "ogg"}, {"oggQuality", 8}, {"afterExport", "createAudioTrack"}});
	const Json placed = project.exportMixdown(parameters);
	REQUIRE(placed.at("tracks").size() == 1);
	const Json state = run(project.client, "project.get");
	for (const Json& each : state.at("channels"))
		if (each.at("track") == placed.at("tracks").at(0))
		{
			CHECK(each.at("format") == format);
			run(project.client, "channel.set", {{"channel", each.at("id")}, {"output", bus}});
		}
	run(project.client, "channel.set", {{"channel", channel}, {"mute", true}});

	Json played = range;
	played["sampleFormat"] = "float32";
	const Read read = readFile(project.exportedFile(played));
	const auto channels = static_cast<size_t>(read.info.channels);
	REQUIRE(channels == speakers(formatFromName(format).value_or(ChannelFormat::None)).size());
	for (size_t c = 0; c < channels; ++c)
	{
		INFO(c);
		double mean = 0.0;
		for (size_t frame = 1000; frame < 5000; ++frame)
			mean += read.samples[(frame * channels) + c] / 4000.0;
		CHECK(std::abs(mean - (63.0 / 1024.0) - (static_cast<double>(c + 1) * step)) < step / 4.0);
	}
}

TEST_CASE("After Export inserts nothing into a project opened while the mixdown renders", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const Json job = gnubase::test::whileHeld(project.engine, project.client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"channels", {bass}}, {"start", 0},
			{"end", 1000}, {"afterExport", "createAudioTrack"}},
		[&](uint64_t) { run(project.client, "project.new"); });
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("another project was opened"));
	CHECK(fs::exists(project.folder.path() / "mix.wav")); // written all the same
	CHECK(run(project.client, "project.get").at("tracks").empty());
}

TEST_CASE("After Export makes a new project of a mixdown's files with the project's tempo", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const ObjectId lead = project.addTrack("Lead", 500);
	run(project.client, "project.set", {{"tempo", 97.5}});
	run(project.client, "project.save", {{"path", (project.folder.path() / "Open.dawproject").u8string()}});
	const Json before = run(project.client, "project.get");
	const Json history = run(project.client, "history.get");
	const Json revision = run(project.client, "project.revision");
	REQUIRE(revision.at("modified") == false);
	const Json result = project.exportMixdown({{"channels", {bass, lead}}, {"start", 1000}, {"end", 4000},
		{"sampleFormat", "float32"}, {"afterExport", "createNewProject"}});
	const std::string file = result.at("project").get<std::string>();
	CHECK_THAT(file, EndsWith("mix.dawproject"));
	// The open project stays as it is, and saved.
	CHECK(run(project.client, "project.get") == before);
	CHECK(run(project.client, "history.get") == history);
	CHECK(run(project.client, "project.revision") == revision);
	// It isn't made of files in the open project's audio folder.
	CHECK_THAT(reject(project.client, "mixdown.export",
				   {{"folder", run(project.client, "project.location").at("mediaFolder")}, {"name", "no"}, {"start", 0},
					   {"end", 1000}, {"afterExport", "createNewProject"}}),
		ContainsSubstring("audio folder"));
	// A second one doesn't replace it.
	CHECK(
		project.exportMixdown({{"channels", {bass}}, {"start", 0}, {"end", 1000}, {"afterExport", "createNewProject"}})
			.at("project") != file);

	run(project.client, "project.load", {{"path", file}});
	const Json created = run(project.client, "project.get");
	REQUIRE(created.at("tracks").size() == 2);
	CHECK(created.at("tracks").at(0).at("name") == "Bass");
	CHECK(created.at("tracks").at(1).at("name") == "Lead");
	CHECK(created.at("tempo") == before.at("tempo"));
	REQUIRE(created.at("audioEvents").size() == 2);
	CHECK(startOf(created.at("audioEvents").at(0), 97.5) == 1000);
	const std::vector<float> samples =
		readFile(project.exportedFile({{"start", 1000}, {"end", 4000}, {"sampleFormat", "float32"}})).samples;
	std::vector<float> sum = readFile(result.at("files").at(0).at("path").get<std::string>()).samples;
	const std::vector<float> second = readFile(result.at("files").at(1).at("path").get<std::string>()).samples;
	for (size_t i = 0; i < sum.size(); ++i)
		sum[i] += second[i];
	CHECK(firstDifference(samples, sum) == -1);

	CHECK_THAT(reject(project.client, "mixdown.export",
				   {{"folder", project.folder.path().u8string()}, {"name", "no"}, {"format", "flac"},
					   {"afterExport", "createNewProject"}}),
		ContainsSubstring("uncompressed"));
}

TEST_CASE("Update Display shows the levels of a mixdown on the meters and keeps their maxima", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	const auto peakMax = [&](Client& client)
	{
		const Json peaks = run(client, "meter.get", {{"channels", {bass}}}).at("channels").at(0).at("peakMax");
		return peaks.empty() || peaks.at(0).is_null() ? -200.0 : peaks.at(0).get<double>();
	};
	// The UI's reader, on the job's thread while the render waits for it.
	float shown = 0.0F;
	float shownMain = 0.0F;
	project.engine.setJobProgressHook(
		[&](uint64_t, const std::string&)
		{
			MeterFrame frame;
			frame.channels = {bass};
			project.engine.readMeters(frame);
			shown = std::max(shown, frame.levels.at(0).peak[0]);
			shownMain = std::max(shownMain, frame.main.peak[0]);
		});
	const Json range = {{"start", 0}, {"end", 6000}};
	project.exportMixdown(range);
	CHECK(shown == 0.0F);
	CHECK(peakMax(project.client) == -200.0);

	Json updating = range;
	updating[GENERATE("updateDisplay", "realTime")] = true; // Real Time Export shows them anyway
	project.exportMixdown(updating);
	project.engine.setJobProgressHook({});
	CHECK(shown > 0.4F);
	CHECK(shownMain > 0.4F);
	// The maxima stay, to see whether it clipped, until the meters are reset.
	CHECK(peakMax(project.client) > -10.0);
	MeterFrame frame;
	frame.channels = {bass};
	project.engine.readMeters(frame);
	CHECK(frame.levels.at(0).peak[0] == 0.0F);
	CHECK(frame.levels.at(0).peakMax[0] > 0.4F);
	run(project.client, "meter.reset");
	CHECK(peakMax(project.client) == -200.0);
}

TEST_CASE("Update Display shows the gain reduction of a mixdown", "[integration]")
{
	Session project;
	const ObjectId bass = project.addTrack("Bass", 0);
	run(project.client, "channel.set",
		{{"channel", bass}, {"strip", {{"limiter", {{"on", true}, {"threshold", -20.0}}}}}});
	Client reader(project.engine);
	// No REQUIRE in it, as the hook calls it on the job's thread; -1 for a failed command.
	const auto read = [&]
	{
		const Result got = reader.call("meter.get", {{"channels", {bass}}});
		if (!got.ok())
			return -1.0F;
		const Json reduction = got.value.at("channels").at(0).at("gainReduction").at("limiter");
		return reduction.is_null() ? 0.0F : reduction.get<float>();
	};
	const auto readFrame = [&]
	{
		MeterFrame frame;
		frame.channels = {bass};
		project.engine.readMeters(frame);
		return frame.reductions.at(0)[LimiterModule].value_or(0.0F);
	};
	float shown = 0.0F;
	float shownFrame = 0.0F;
	project.engine.setJobProgressHook(
		[&](uint64_t, const std::string&)
		{
			shown = std::max(shown, read());
			shownFrame = std::max(shownFrame, readFrame());
		});
	const bool update = GENERATE(false, true);
	CAPTURE(update);
	project.exportMixdown({{"start", 0}, {"end", 6000}, {"updateDisplay", update}});
	project.engine.setJobProgressHook({});
	CHECK((shown > 6.0F) == update);
	CHECK((shownFrame > 6.0F) == update);
	// Then the live strip's again, which has played nothing.
	CHECK(read() == 0.0F);
	CHECK(readFrame() == 0.0F);
}

TEST_CASE("Update Display measures what the main mix's file gets, whatever its ports and Listen", "[integration]")
{
	Session project;
	run(project.client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"outputChannels", 4}});
	const std::string format = GENERATE("stereo", "5.1");
	const bool listen = GENERATE(false, true);
	CAPTURE(format, listen);
	Json ports = {"Output 3", "Output 4"};
	if (format == "5.1")
		ports.insert(ports.end(), {"", "", "", ""});
	const Json bus = run(project.client, "bus.add", {{"direction", "output"}, {"format", format}, {"ports", ports}});
	run(project.client, "bus.set", {{"bus", bus.at("bus").at("id")}, {"mainMix", true}});
	const ObjectId lead = project.addTrack("Lead", 0);
	run(project.client, "channel.set", {{"channel", lead}, {"listen", listen}});
	int channels = 0;
	float shown = 0.0F;
	project.engine.setJobProgressHook(
		[&](uint64_t, const std::string&)
		{
			MeterFrame frame;
			project.engine.readMeters(frame);
			channels = std::max(channels, frame.main.channels);
			shown = std::max(shown, frame.main.peak[0]);
		});
	const Read file = readFile(project.exportedFile(
		{{"start", 0}, {"end", 6000}, {"tail", 0.2}, {"sampleFormat", "float32"}, {"updateDisplay", true}}));
	project.engine.setJobProgressHook({});
	REQUIRE(peakOf(file.samples) > 0.4F);
	CHECK(channels == file.info.channels);
	CHECK(shown == peakOf(file.samples));
	MeterFrame frame;
	project.engine.readMeters(frame);
	CHECK(frame.main.channels == file.info.channels);
	CHECK(frame.main.peakMax[0] == peakOf(file.samples));
	CHECK(frame.main.rmsMax[0] > 0.0F);
	CHECK(frame.loudness.truePeakHold[0] >= peakOf(file.samples));
}

TEST_CASE("Update Display leaves out what the export plays before its range", "[integration]")
{
	Session project;
	const ObjectId loud = project.addTrack("Loud", 0);
	const ObjectId quiet = project.addTrack("Quiet", 8000, 2000);
	const Read file = readFile(
		project.exportedFile({{"start", 8000}, {"end", 10000}, {"sampleFormat", "float32"}, {"updateDisplay", true}}));
	MeterFrame frame;
	frame.channels = {loud, quiet};
	project.engine.readMeters(frame);
	CHECK(frame.main.peakMax[0] == peakOf(file.samples));
	CHECK(frame.levels.at(0).peakMax[0] == 0.0F);
	CHECK(frame.levels.at(0).rmsMax[0] == 0.0F);
	// The RMS window starts empty too: the loud passage would raise it far above the range's peak.
	CHECK(frame.main.rmsMax[0] > 0.0F);
	CHECK(frame.main.rmsMax[0] <= frame.main.peakMax[0]);
	CHECK(frame.levels.at(1).rmsMax[0] > 0.0F);
	CHECK(frame.levels.at(1).rmsMax[0] <= frame.levels.at(1).peakMax[0]);
}

TEST_CASE("Update Display leaves the gain reduction before the range out", "[integration]")
{
	Session project;
	const std::string position = GENERATE("postPanner", "input");
	CAPTURE(position);
	run(project.client, "settings.set", {{"key", "meter.position"}, {"value", position}});
	// Only the loud passage before the range reaches the first channel's compressor and limiter, which are back at
	// rest when the range starts, less than the 100 ms of meter.get's values after it. The second channel's limiter
	// works in the range alone.
	const ObjectId loud = project.addTrack("Loud", 10000);
	const ObjectId burst = project.addTrack("Burst", 20000, 2000);
	run(project.client, "channel.set",
		{{"channel", loud},
			{"strip",
				{{"compressor", {{"on", true}, {"threshold", -30.0}, {"ratio", 20.0}, {"release", 10.0}}},
					{"limiter", {{"on", true}, {"threshold", -30.0}, {"release", 1.0}}}}}});
	run(project.client, "channel.set",
		{{"channel", burst}, {"strip", {{"limiter", {{"on", true}, {"threshold", -30.0}}}}}});
	Client reader(project.engine);
	std::array<float, 3> shown{};      // the frame's: the loud channel's compressor and limiter, the burst's limiter
	std::array<float, 3> shownValue{}; // meter.get's
	const auto keep = [](float& strongest, float value) { strongest = std::max(strongest, value); };
	project.engine.setJobProgressHook(
		[&](uint64_t, const std::string&)
		{
			MeterFrame frame;
			frame.channels = {loud, burst};
			project.engine.readMeters(frame);
			keep(shown[0], frame.reductions.at(0)[CompressorModule].value_or(0.0F));
			keep(shown[1], frame.reductions.at(0)[LimiterModule].value_or(0.0F));
			keep(shown[2], frame.reductions.at(1)[LimiterModule].value_or(0.0F));
			// No REQUIRE in the hook, which runs on the job's thread.
			const Result got = reader.call("meter.get", {{"channels", {loud, burst}}});
			if (!got.ok())
				return;
			const auto value = [&got](size_t channel, const char* module)
			{
				const Json& reduction = got.value.at("channels").at(channel).at("gainReduction").at(module);
				return reduction.is_null() ? 0.0F : reduction.get<float>();
			};
			keep(shownValue[0], value(0, "compressor"));
			keep(shownValue[1], value(0, "limiter"));
			keep(shownValue[2], value(1, "limiter"));
		});
	project.exportMixdown({{"start", 20000}, {"end", 30000}, {"updateDisplay", true}});
	project.engine.setJobProgressHook({});
	for (const std::array<float, 3>& strongest : {shown, shownValue})
	{
		CHECK(strongest[0] < 0.1F);
		CHECK(strongest[1] < 0.1F);
		CHECK(strongest[2] > 10.0F);
	}
}

TEST_CASE(
	"Update Display shows a bus's gain reduction from the range's start with inserts after its fader", "[integration]")
{
	Session project;
	// A burst at the range's start, shorter than the latency of the inserts after the fader, 1 ms each: the bus's
	// limiter has let go again when the burst leaves them.
	project.addTrack("Burst", 20000, 16);
	run(project.client, "audioEvent.set",
		{{"event", run(project.client, "project.get").at("audioEvents").back().at("id")}, {"offset", 3000}});
	const Json busses = run(project.client, "project.get").at("busses");
	const auto main =
		std::find_if(busses.begin(), busses.end(), [](const Json& bus) { return bus.value("mainMix", false); });
	REQUIRE(main != busses.end());
	const ObjectId mainMix = main->at("id").get<ObjectId>();
	for (int i = 0; i < 8; ++i)
	{
		const Json slot = run(project.client, "plugin.insert", {{"channel", mainMix}, {"plugin", "builtin:limiter"}});
		gnubase::test::waitForPlugin(project.client, slot.at("slot").at("id"));
	}
	run(project.client, "bus.set",
		{{"bus", mainMix}, {"preFaderSlots", 0},
			{"strip", {{"limiter", {{"on", true}, {"threshold", -30.0}, {"release", 1.0}}}}}});
	float shown = 0.0F;
	project.engine.setJobProgressHook(
		[&](uint64_t, const std::string&)
		{
			MeterFrame frame;
			frame.channels = {mainMix};
			project.engine.readMeters(frame);
			shown = std::max(shown, frame.reductions.at(0)[LimiterModule].value_or(0.0F));
		});
	project.exportMixdown({{"start", 20000}, {"end", 30000}, {"updateDisplay", true}});
	project.engine.setJobProgressHook({});
	CHECK(shown > 10.0F);
}

TEST_CASE("Update Display starts each meter where the range reaches it behind the path's latency", "[integration]")
{
	Session project;
	const std::string position = GENERATE("postPanner", "input");
	CAPTURE(position);
	run(project.client, "settings.set", {{"key", "meter.position"}, {"value", position}});
	// Loud up to the range's start, behind a limiter in an insert; a burst right at the start, on a channel whose
	// strip has the look-ahead; and the main mix's limiters, in an insert (#2911) and its strip. The bursts alone are
	// in the files.
	const ObjectId loud = project.addTrack("Loud", 2000);
	const Json slot = run(project.client, "plugin.insert", {{"channel", loud}, {"plugin", "builtin:limiter"}});
	gnubase::test::waitForPlugin(project.client, slot.at("slot").at("id"));
	const ObjectId burst = project.addTrack("Burst", 8000, 2000);
	const ObjectId start = project.addTrack("Start", 8000, 16);
	run(project.client, "audioEvent.set",
		{{"event", run(project.client, "project.get").at("audioEvents").back().at("id")}, {"offset", 3000}});
	const Json limiter = {{"limiter", {{"on", true}}}};
	run(project.client, "channel.set", {{"channel", start}, {"strip", limiter}});
	const Json busses = run(project.client, "project.get").at("busses");
	const auto main =
		std::find_if(busses.begin(), busses.end(), [](const Json& bus) { return bus.value("mainMix", false); });
	REQUIRE(main != busses.end());
	const ObjectId mainMix = main->at("id").get<ObjectId>();
	run(project.client, "bus.set", {{"bus", mainMix}, {"strip", limiter}});
	const Json busSlot = run(project.client, "plugin.insert", {{"channel", mainMix}, {"plugin", "builtin:limiter"}});
	gnubase::test::waitForPlugin(project.client, busSlot.at("slot").at("id"));
	const auto vca = run(project.client, "track.add", {{"type", "vca"}}).at("channel").at("id").get<ObjectId>();
	run(project.client, "linkGroup.add", {{"channels", {loud, start}}, {"vca", vca}});

	const Read file = readFile(
		project.exportedFile({{"start", 8000}, {"end", 10000}, {"sampleFormat", "float32"}, {"updateDisplay", true}}));
	const float peak = peakOf(file.samples);
	REQUIRE(peak > 0.3F);
	REQUIRE(peak < 0.5F);
	MeterFrame frame;
	frame.channels = {loud, burst, start, mainMix, vca};
	project.engine.readMeters(frame);
	CHECK(frame.main.peakMax[0] == peak);
	CHECK(frame.main.rmsMax[0] <= peak);
	CHECK(frame.loudness.truePeakHold[0] < 0.6F);
	CHECK(frame.levels.at(0).peakMax[0] == 0.0F); // nothing of the loud passage
	CHECK(frame.levels.at(1).peakMax[0] == Catch::Approx(2000.0 / 8192.0));
	CHECK(frame.levels.at(2).peakMax[0] == Catch::Approx(3016.0 / 8192.0)); // all of the start
	CHECK(frame.levels.at(3).peakMax[0] == peak);
	CHECK(frame.levels.at(4).peakMax[0] == Catch::Approx(3016.0 / 8192.0));
}

TEST_CASE("Update Display shows on a VCA fader's meter only its own channels that are exported", "[integration]")
{
	Session project;
	const ObjectId a = project.addTrack("A", 0, 4000);
	const ObjectId b = project.addTrack("B", 0, 2000);
	const ObjectId c = project.addTrack("C", 0, 3000);
	const auto vca = run(project.client, "track.add", {{"type", "vca"}}).at("channel").at("id").get<ObjectId>();
	const auto [controlled, exported, peak] = GENERATE_COPY(std::tuple{Json::array({a}), Json::array({b, c}), 0.0F},
		std::tuple{Json::array({a, b}), Json::array({b}), 2000.0F / 8192.0F});
	CAPTURE(controlled.dump(), exported.dump());
	run(project.client, "linkGroup.add", {{"channels", controlled}, {"vca", vca}});
	project.exportMixdown({{"channels", exported}, {"start", 0}, {"end", 6000}, {"updateDisplay", true}});
	MeterFrame frame;
	frame.channels = {vca, b};
	project.engine.readMeters(frame);
	CHECK(frame.levels.at(0).peakMax[0] == Catch::Approx(peak));
	CHECK(frame.levels.at(1).peakMax[0] == Catch::Approx(2000.0F / 8192.0F));
}

TEST_CASE("Reset on Start starts over the main mix's maxima that an export left", "[integration]")
{
	Session project;
	project.addTrack("Lead", 0);
	const std::string command = GENERATE("transport.play", "transport.record");
	CAPTURE(command);
	const auto maxima = [&project]
	{
		MeterFrame frame;
		project.engine.readMeters(frame);
		return std::pair{frame.main.peakMax[0], frame.loudness.truePeakHold[0]};
	};
	project.exportMixdown({{"start", 0}, {"end", 6000}, {"updateDisplay", true}});
	const auto exported = maxima();
	REQUIRE(exported.first > 0.4F);
	REQUIRE(exported.second > 0.4F);
	run(project.client, command);
	CHECK(maxima() == exported);
	run(project.client, "transport.stop");
	run(project.client, "settings.set", {{"key", "meter.resetOnStart"}, {"value", true}});
	run(project.client, command);
	CHECK(maxima() == std::pair{0.0F, 0.0F});
}

namespace
{
	// A disk whose files answer up to a frame, and beyond it only once it is released (#3193). The streams read further
	// ahead than any start waits for, so that a render meets the stall in the middle of its files.
	class HeldDisk
	{
	public:
		static constexpr int64_t g_from = 32768; // what a stream reads ahead: 8 blocks of 4096 frames

		explicit HeldDisk(Engine& engine) : m_state(std::make_shared<State>())
		{
			engine.setOpenFile(
				[state = m_state](const std::string& path)
				{
					{
						const std::scoped_lock lock(state->mutex);
						if (state->held > 0)
							++state->openedLate;
					}
					return std::make_unique<Reader>(path, state);
				});
		}
		~HeldDisk() { release(); } // so that the engine's disk threads can stop
		HeldDisk(const HeldDisk&) = delete;
		HeldDisk& operator=(const HeldDisk&) = delete;
		HeldDisk(HeldDisk&&) = delete;
		HeldDisk& operator=(HeldDisk&&) = delete;

		// Waits until a read is held.
		bool reading()
		{
			std::unique_lock lock(m_state->mutex);
			return m_state->wake.wait_for(lock, std::chrono::seconds(30), [this] { return m_state->held > 0; });
		}

		bool holding() const
		{
			const std::scoped_lock lock(m_state->mutex);
			return m_state->held > 0;
		}

		// The files opened while a read was held.
		int openedLate() const
		{
			const std::scoped_lock lock(m_state->mutex);
			return m_state->openedLate;
		}

		// Waits until every file is closed.
		bool closed()
		{
			std::unique_lock lock(m_state->mutex);
			return m_state->wake.wait_for(lock, std::chrono::seconds(30), [this] { return m_state->open == 0; });
		}

		void release()
		{
			const std::scoped_lock lock(m_state->mutex);
			m_state->released = true;
			m_state->wake.notify_all();
		}

	private:
		struct State
		{
			std::mutex mutex;
			std::condition_variable wake;
			bool released = false;
			int held = 0;
			int open = 0;
			int openedLate = 0;
		};

		class Reader : public AudioFileReader
		{
		public:
			Reader(const std::string& path, std::shared_ptr<State> state)
				: m_file(AudioFileReader::open(path)), m_state(std::move(state))
			{
				m_info = m_file->info();
				const std::scoped_lock lock(m_state->mutex);
				++m_state->open;
			}
			~Reader() override
			{
				m_file.reset();
				const std::scoped_lock lock(m_state->mutex);
				--m_state->open;
				m_state->wake.notify_all();
			}
			Reader(const Reader&) = delete;
			Reader& operator=(const Reader&) = delete;
			Reader(Reader&&) = delete;
			Reader& operator=(Reader&&) = delete;

			size_t read(float* buffer, size_t frames) override
			{
				if (m_position + static_cast<int64_t>(frames) > g_from)
				{
					std::unique_lock lock(m_state->mutex);
					++m_state->held;
					m_state->wake.notify_all();
					m_state->wake.wait(lock, [this] { return m_state->released; });
					--m_state->held;
				}
				const size_t got = m_file->read(buffer, frames);
				m_position += static_cast<int64_t>(got);
				return got;
			}

		protected:
			bool seekTo(int64_t frame) override
			{
				m_file->seek(frame);
				m_position = frame;
				return true;
			}

		private:
			std::unique_ptr<AudioFileReader> m_file;
			std::shared_ptr<State> m_state;
			int64_t m_position = 0;
		};

		std::shared_ptr<State> m_state; // a disk thread that the engine left to itself may outlive this
	};

	constexpr int64_t g_stallFrames = 40000;
	constexpr const char* g_stallError = "the render gave up waiting for audio files to be read: ";

	// A mono track that plays a file longer than what its stream reads ahead.
	class StalledSession : public Session
	{
	public:
		StalledSession()
		{
			gnubase::test::Audio audio;
			for (int64_t frame = 0; frame < g_stallFrames; ++frame)
				audio.samples.push_back(static_cast<float>((frame % 4093) + 1) / 8192.0f);
			const fs::path file = media.path() / "stalled.wav";
			gnubase::test::writeWav(file, audio);
			const Json added = run(client, "media.add", {{"path", file.u8string()}});
			longMedia = added.at("media").at("id").get<ObjectId>();
			longClip = run(client, "clip.add", {{"media", longMedia}}).at("clip").at("id").get<ObjectId>();
			track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 1}})
						.at("track")
						.at("id")
						.get<ObjectId>();
			run(client, "audioEvent.add",
				{{"track", track}, {"clip", longClip}, {"position", 0}, {"offset", 0}, {"length", g_stallFrames}});
		}

		Json range(const std::string& name) const
		{
			return {{"folder", folder.path().u8string()}, {"name", name}, {"start", 0}, {"end", g_stallFrames},
				{"sampleFormat", "float32"}};
		}

		ObjectId longMedia = 0;
		ObjectId longClip = 0;
		ObjectId track = 0;
	};
}

TEST_CASE("an offline render fails with the file's name when the disk doesn't answer (#3193)", "[integration]")
{
	StalledSession project;
	Client& client = project.client;
	HeldDisk disk(project.engine);
	project.engine.setOfflineStreamWait(std::chrono::milliseconds(100));
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	const std::string error = reject(client, "audio.render", {{"frames", 8192}});
	CHECK_THAT(error, ContainsSubstring(g_stallError));
	CHECK_THAT(error, ContainsSubstring("stalled.wav"));
	CHECK(disk.reading());
	run(client, "transport.stop");
	// Once the disk answers, a render works again.
	disk.release();
	project.engine.setOfflineStreamWait(std::chrono::seconds(30));
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 8192}});
	CHECK(run(client, "audio.get").at("playbackDropouts") == 0);
}

TEST_CASE("an offline render fails when an audition's file isn't read in time (#3193)", "[integration]")
{
	StalledSession project;
	Client& client = project.client;
	const HeldDisk disk(project.engine);
	project.engine.setOfflineStreamWait(std::chrono::milliseconds(100));
	run(client, "audition.start", {{"media", project.longMedia}, {"position", 0}});
	const std::string error = reject(client, "audio.render", {{"frames", 8192}});
	CHECK_THAT(error, ContainsSubstring(g_stallError));
	CHECK_THAT(error, ContainsSubstring("stalled.wav"));
}

TEST_CASE("an export or a freeze whose disk doesn't answer fails and leaves no files (#3193)", "[integration]")
{
	StalledSession project;
	Client& client = project.client;
	HeldDisk disk(project.engine);
	project.engine.setOfflineStreamWait(std::chrono::seconds(2)); // the disk thread gets to the held read by then
	std::string error;
	fs::path folder = project.folder.path();
	SECTION("an export")
	{
		error = reject(client, "mixdown.export", project.range("mix"));
	}
	SECTION("a freeze")
	{
		// Freeze files go next to the project file.
		run(client, "project.save", {{"path", (project.media.path() / "project.dawproject").u8string()}});
		folder = project.media.path() / "Freeze";
		error = reject(client, "track.freeze", {{"tracks", {project.track}}, {"tail", 0}});
		const Json document = run(client, "project.get");
		for (const Json& track : document.at("tracks"))
			CHECK(track.value("frozen", Json()).is_null());
	}
	CHECK_THAT(error, ContainsSubstring(g_stallError));
	CHECK_THAT(error, ContainsSubstring("stalled.wav"));
	CHECK(fs::directory_iterator(folder) == fs::directory_iterator());
	// The job ended although the read still doesn't.
	CHECK(disk.holding());
	disk.release();
	CHECK(disk.closed());
}

TEST_CASE("an export that waits for a disk that doesn't answer can be cancelled (#3193)", "[integration]")
{
	StalledSession project;
	Client& client = project.client;
	HeldDisk disk(project.engine);
	const Result exporting = client.call("mixdown.export", project.range("mix"));
	REQUIRE(exporting.ok());
	const auto id = exporting.value.at("job").at("id").get<uint64_t>();
	REQUIRE(disk.reading());
	run(client, "job.cancel", {{"job", id}});
	CHECK(gnubase::test::waitForJob(client, id).at("state") == "cancelled");
	CHECK(disk.holding());
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
	disk.release();
	CHECK(disk.closed());
}

TEST_CASE("an export that has all its frames doesn't wait for a disk that stalls after them (#3193)", "[integration]")
{
	StalledSession project;
	Client& client = project.client;
	HeldDisk disk(project.engine);
	// The last block empties the first of the stream's buffers, so the disk thread reads on past the range and stalls,
	// while nothing waits for it. A cancelled export can end between two blocks in the same way.
	Json range = project.range("mix");
	range["end"] = 4096;
	const Result exporting = client.call("mixdown.export", range);
	REQUIRE(exporting.ok());
	const auto id = exporting.value.at("job").at("id").get<uint64_t>();
	CHECK(gnubase::test::waitForJob(client, id).at("state") == "done");
	CHECK(disk.holding());
	disk.release();
	CHECK(disk.closed());
}

TEST_CASE("an export that a stalled disk ends opens no other file on it (#3193)", "[integration]")
{
	StalledSession project;
	Client& client = project.client;
	// The first file plays at the project's start, the one that stalls after it on the same track, and only its range
	// is exported.
	const ObjectId track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	run(client, "track.remove", {{"track", project.track}});
	run(client, "audioEvent.add",
		{{"track", track}, {"clip", project.clip}, {"position", 0}, {"offset", 0}, {"length", 6000}});
	run(client, "audioEvent.add",
		{{"track", track}, {"clip", project.longClip}, {"position", 12000}, {"offset", 0}, {"length", g_stallFrames}});
	Json range = project.range("later");
	range["start"] = 12000;
	range["end"] = 12000 + g_stallFrames;
	HeldDisk disk(project.engine);
	SECTION("one that fails")
	{
		project.engine.setOfflineStreamWait(std::chrono::seconds(2));
		CHECK_THAT(reject(client, "mixdown.export", range), ContainsSubstring(g_stallError));
	}
	SECTION("one that is cancelled")
	{
		const Result exporting = client.call("mixdown.export", range);
		REQUIRE(exporting.ok());
		const auto id = exporting.value.at("job").at("id").get<uint64_t>();
		REQUIRE(disk.reading());
		run(client, "job.cancel", {{"job", id}});
		CHECK(gnubase::test::waitForJob(client, id).at("state") == "cancelled");
	}
	CHECK(disk.holding());
	CHECK(disk.openedLate() == 0);
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
}

TEST_CASE("an export from a slow disk that answers in time has every frame (#3193)", "[integration]")
{
	StalledSession project;
	const std::string expected = run(project.client, "mixdown.export", project.range("expected"))
									 .at("files")
									 .at(0)
									 .at("path")
									 .get<std::string>();
	HeldDisk disk(project.engine);
	std::thread releasing(
		[&disk]
		{
			// Late, though not how late decides what the file has.
			if (disk.reading())
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
			disk.release();
		});
	const gnubase::test::StopAndJoin join(releasing);
	const std::string slow =
		run(project.client, "mixdown.export", project.range("slow")).at("files").at(0).at("path").get<std::string>();
	const std::vector<float> samples = readFile(slow).samples;
	CHECK(peakOf(samples) > 0.1f);
	CHECK(firstDifference(samples, readFile(expected).samples) == -1);
}

namespace
{
	// A disk on which the file whose path contains name goes wrong, and the others don't (#3195).
	class FaultyDisk
	{
	public:
		enum class Fault : uint8_t
		{
			ReadFails, // once the reads get past HeldDisk::g_from
			EndsEarly, // there
			Gone,      // can't be opened, though the file is there when a render looks for it at its start
			OpenHangs  // until the disk goes
		};

		FaultyDisk(Engine& engine, std::string name, Fault fault) : m_state(std::make_shared<State>())
		{
			engine.setOpenFile(
				[state = m_state, name = std::move(name), fault](const std::string& path)
				{
					if (path.find(name) == std::string::npos)
						return AudioFileReader::open(path);
					if (fault == Fault::OpenHangs)
					{
						std::unique_lock lock(state->mutex);
						++state->opening;
						state->wake.notify_all();
						state->wake.wait(lock, [&state] { return state->released; });
						--state->opening;
					}
					if (fault == Fault::Gone || fault == Fault::OpenHangs)
						throw AudioFileError("can't open " + path);
					return std::unique_ptr<AudioFileReader>(std::make_unique<Reader>(path, fault));
				});
		}
		~FaultyDisk()
		{
			const std::scoped_lock lock(m_state->mutex);
			m_state->released = true;
			m_state->wake.notify_all();
		}
		FaultyDisk(const FaultyDisk&) = delete;
		FaultyDisk& operator=(const FaultyDisk&) = delete;
		FaultyDisk(FaultyDisk&&) = delete;
		FaultyDisk& operator=(FaultyDisk&&) = delete;

		// Waits until the file is being opened.
		bool opening()
		{
			std::unique_lock lock(m_state->mutex);
			return m_state->wake.wait_for(lock, std::chrono::seconds(30), [this] { return m_state->opening > 0; });
		}

	private:
		struct State
		{
			std::mutex mutex;
			std::condition_variable wake;
			bool released = false;
			int opening = 0;
		};

		class Reader : public AudioFileReader
		{
		public:
			Reader(const std::string& path, Fault fault) : m_file(AudioFileReader::open(path)), m_fault(fault)
			{
				m_info = m_file->info();
			}

			size_t read(float* buffer, size_t frames) override
			{
				const auto left = static_cast<size_t>(std::max<int64_t>(HeldDisk::g_from - m_position, 0));
				if (frames > left && m_fault == Fault::ReadFails)
					throw AudioFileError("the disk is gone");
				const size_t got = m_file->read(buffer, std::min(frames, left));
				m_position += static_cast<int64_t>(got);
				return got;
			}

		protected:
			bool seekTo(int64_t frame) override
			{
				m_file->seek(frame);
				m_position = frame;
				return true;
			}

		private:
			std::unique_ptr<AudioFileReader> m_file;
			Fault m_fault;
			int64_t m_position = 0;
		};

		std::shared_ptr<State> m_state; // a thread that a job left to itself may outlive this
	};

	constexpr const char* g_unreadError = "the render couldn't read audio files";

	// Plays ramp.wav too, on a track of its own, once stalled.wav has started.
	void addLater(StalledSession& project)
	{
		project.addTrack("Later", 20000);
	}

	void addSamplerNotes(Client& client, ObjectId track, int pitch, int64_t at = 0)
	{
		const int64_t quarter = gnubase::time::g_ticksPerQuarter;
		const Json part =
			run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 16 * quarter}}).at("part");
		run(client, "note.add",
			{{"part", part.at("id")},
				{"notes", {{{"pitch", pitch}, {"position", at}, {"length", quarter}, {"velocity", 1.0}}}}});
	}
}

TEST_CASE("an offline render fails when a read of a file fails or the file ends early (#3195)", "[integration]")
{
	const auto fault = GENERATE(FaultyDisk::Fault::ReadFails, FaultyDisk::Fault::EndsEarly);
	StalledSession project;
	Client& client = project.client;
	const FaultyDisk disk(project.engine, "stalled.wav", fault);
	std::string error;
	fs::path folder = project.folder.path();
	SECTION("audio.render")
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 32768}}); // up to there nothing is missing
		error = reject(client, "audio.render", {{"frames", 8192}});
	}
	SECTION("an export")
	{
		error = reject(client, "mixdown.export", project.range("mix"));
	}
	SECTION("a freeze")
	{
		run(client, "project.save", {{"path", (project.media.path() / "project.dawproject").u8string()}});
		folder = project.media.path() / "Freeze";
		error = reject(client, "track.freeze", {{"tracks", {project.track}}, {"tail", 0}});
		CHECK(run(client, "project.get").at("tracks").at(0).value("frozen", Json()).is_null());
	}
	CHECK_THAT(error, ContainsSubstring(g_unreadError));
	CHECK_THAT(error, ContainsSubstring("stalled.wav"));
	CHECK(fs::directory_iterator(folder) == fs::directory_iterator());
}

TEST_CASE("an export up to where a file can't be read any further is done (#3195)", "[integration]")
{
	StalledSession project;
	const FaultyDisk disk(project.engine, "stalled.wav", FaultyDisk::Fault::EndsEarly);
	Json range = project.range("mix");
	range["end"] = HeldDisk::g_from;
	const auto file = run(project.client, "mixdown.export", range).at("files").at(0).at("path").get<std::string>();
	CHECK(readFile(file).samples.back() != 0.0f);
}

TEST_CASE("an export fails when a file can't be opened once its clip starts (#3195)", "[integration]")
{
	StalledSession project;
	const FaultyDisk disk(project.engine, "ramp.wav", FaultyDisk::Fault::Gone);
	addLater(project);
	const std::string error = reject(project.client, "mixdown.export", project.range("mix"));
	CHECK_THAT(error, ContainsSubstring(g_unreadError));
	CHECK_THAT(error, ContainsSubstring("ramp.wav"));
	CHECK(error.find("stalled.wav") == std::string::npos);
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());

	// Before that clip nothing is missing.
	Json before = project.range("before");
	before["end"] = 19000;
	CHECK(run(project.client, "mixdown.export", before).at("files").size() == 1);
}

TEST_CASE("a file whose opening hangs fails an export as a read that hangs does (#3195)", "[integration]")
{
	StalledSession project;
	Client& client = project.client;
	addLater(project);
	FaultyDisk disk(project.engine, "ramp.wav", FaultyDisk::Fault::OpenHangs);
	SECTION("one that waits too long")
	{
		project.engine.setOfflineStreamWait(std::chrono::seconds(5)); // the other file is read by then
		const std::string error = reject(client, "mixdown.export", project.range("mix"));
		CHECK_THAT(error, ContainsSubstring(g_stallError));
		CHECK_THAT(error, ContainsSubstring("ramp.wav"));
	}
	SECTION("one that is cancelled")
	{
		const Result exporting = client.call("mixdown.export", project.range("mix"));
		REQUIRE(exporting.ok());
		const auto id = exporting.value.at("job").at("id").get<uint64_t>();
		REQUIRE(disk.opening());
		run(client, "job.cancel", {{"job", id}});
		CHECK(gnubase::test::waitForJob(client, id).at("state") == "cancelled");
	}
	CHECK(disk.opening()); // still
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
}

TEST_CASE("a render plays files that were missing before it as silence and names them (#3195)", "[integration]")
{
	StalledSession project;
	Client& client = project.client;
	const std::string expected =
		run(client, "mixdown.export", project.range("expected")).at("files").at(0).at("path").get<std::string>();
	const std::string gone = (project.media.path() / "gone.wav").u8string();
	const Json media =
		run(client, "media.add", {{"path", gone}, {"sampleRate", 48000.0}, {"channels", 1}, {"length", 48000}})
			.at("media")
			.at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 1}});
	run(client, "audioEvent.add",
		{{"track", track.at("track").at("id")}, {"clip", clip}, {"position", 20000}, {"offset", 0}, {"length", 8000}});

	const Json result = run(client, "mixdown.export", project.range("mix"));
	CHECK(result.at("missingFiles") == Json::array({gone}));
	CHECK(firstDifference(readFile(result.at("files").at(0).at("path").get<std::string>()).samples,
			  readFile(expected).samples) == -1);
	run(client, "project.save", {{"path", (project.media.path() / "project.dawproject").u8string()}});
	CHECK(run(client, "track.freeze", {{"tracks", {track.at("track").at("id")}}, {"tail", 0}}).at("missingFiles") ==
		Json::array({gone}));

	// Not where the range doesn't play it.
	Json before = project.range("before");
	before["end"] = 19000;
	CHECK(!run(client, "mixdown.export", before).contains("missingFiles"));

	run(client, "transport.locate", {{"position", 19000}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4096}});
}

TEST_CASE("an export fails when a sampler's or drum pad's sample can't be read (#3222)", "[integration]")
{
	const bool sampler = GENERATE(true, false);
	const bool truncated = GENERATE(false, true);
	CAPTURE(sampler, truncated);
	Session project;
	Client& client = project.client;
	const std::string name = truncated ? "sample.flac" : "sample.wav";
	const fs::path file = project.media.path() / name;
	gnubase::test::Audio audio;
	audio.channels = 1;
	audio.samples.assign(6000, 0.25f);
	if (truncated)
	{
		WriteOptions options;
		options.format = AudioFormat::Flac;
		options.sampleFormat = SampleFormat::Int16;
		options.channels = 1;
		options.sampleRate = 48000.0;
		const std::unique_ptr<AudioFileWriter> writer = AudioFileWriter::create(file.u8string(), options);
		writer->write(audio.samples.data(), audio.samples.size());
		writer->close();
	}
	else
	{
		gnubase::test::writeWav(file, audio);
	}
	const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	gnubase::test::settlePeaks(client);
	// A file ended early, or one that is no audio at all.
	fs::resize_file(file, truncated ? fs::file_size(file) / 2 : 10);
	if (sampler)
	{
		const Json created = run(client, "sampler.create", {{"clip", clip}});
		addSamplerNotes(client, created.at("track").at("id").get<ObjectId>(), 60);
	}
	else
	{
		const Json created = run(client, "drum.create", {{"kit", false}});
		const auto track = created.at("track").at("id").get<ObjectId>();
		run(client, "drum.loadPad", {{"track", track}, {"pad", 36}, {"clip", clip}});
		addSamplerNotes(client, track, 36);
	}
	const std::string error = reject(client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 6000}});
	CHECK_THAT(error, ContainsSubstring("couldn't read"));
	CHECK_THAT(error, ContainsSubstring(name));
	CHECK(fs::directory_iterator(project.folder.path()) == fs::directory_iterator());
}

TEST_CASE("an export names a sampler's missing sample in missingFiles and goes on (#3222)", "[integration]")
{
	Session project;
	Client& client = project.client;
	const std::string gone = (project.media.path() / "gone.wav").u8string();
	const Json media =
		run(client, "media.add", {{"path", gone}, {"sampleRate", 48000.0}, {"channels", 1}, {"length", 48000}})
			.at("media")
			.at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	const Json created = run(client, "sampler.create", {{"clip", clip}});
	addSamplerNotes(client, created.at("track").at("id").get<ObjectId>(), 60);
	const Json result = run(client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 6000}});
	CHECK(result.at("missingFiles") == Json::array({gone}));
	REQUIRE(result.at("files").size() == 1);
	CHECK(fs::exists(result.at("files").at(0).at("path").get<std::string>()));
}

TEST_CASE("an export is done when a damaged sample is on a drum pad that no note plays (#3222)", "[integration]")
{
	Session project;
	Client& client = project.client;
	const fs::path file = project.media.path() / "sample.wav";
	gnubase::test::Audio audio;
	audio.channels = 1;
	audio.samples.assign(6000, 0.25f);
	gnubase::test::writeWav(file, audio);
	const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	gnubase::test::settlePeaks(client);
	fs::resize_file(file, 10);
	const Json created = run(client, "drum.create", {{"kit", true}});
	const auto track = created.at("track").at("id").get<ObjectId>();
	run(client, "drum.loadPad", {{"track", track}, {"pad", 36}, {"clip", clip}});
	addSamplerNotes(client, track, 38); // the snare synth plays, the damaged pad 36 doesn't
	const Json result = run(client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 6000}});
	CHECK(!result.contains("missingFiles"));
	REQUIRE(result.at("files").size() == 1);
	CHECK(fs::exists(result.at("files").at(0).at("path").get<std::string>()));
}

TEST_CASE("an export is done when a damaged sample is only played after its range (#3222)", "[integration]")
{
	Session project;
	Client& client = project.client;
	const fs::path file = project.media.path() / "sample.wav";
	gnubase::test::Audio audio;
	audio.channels = 1;
	audio.samples.assign(6000, 0.25f);
	gnubase::test::writeWav(file, audio);
	const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	gnubase::test::settlePeaks(client);
	fs::resize_file(file, 10);
	const Json created = run(client, "sampler.create", {{"clip", clip}});
	const int64_t late = 4 * gnubase::time::g_ticksPerQuarter;
	addSamplerNotes(client, created.at("track").at("id").get<ObjectId>(), 60, late);
	const Json result = run(client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 6000}});
	CHECK(!result.contains("missingFiles"));
	REQUIRE(result.at("files").size() == 1);
	CHECK(fs::exists(result.at("files").at(0).at("path").get<std::string>()));
}

TEST_CASE("playback on a device goes on when a file can't be read any further (#3195)", "[integration]")
{
	const auto fault = GENERATE(FaultyDisk::Fault::ReadFails, FaultyDisk::Fault::EndsEarly);
	StalledSession project;
	Client& client = project.client;
	const FaultyDisk disk(project.engine, "stalled.wav", fault);
	run(client, "transport.locate", {{"position", 0}});
	run(client, "audio.start");
	run(client, "transport.play");
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (run(client, "transport.get").at("position").get<int64_t>() < g_stallFrames &&
		std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	CHECK(run(client, "transport.get").at("position").get<int64_t>() >= g_stallFrames);
	CHECK(run(client, "transport.get").at("playing") == true);
	run(client, "audio.stop");
}
