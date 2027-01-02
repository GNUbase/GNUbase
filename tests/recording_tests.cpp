// SPDX-License-Identifier: GPL-3.0-or-later
// Audio recording (#96, reference manual pp. 335-346): record-enabled tracks record their input bus into files
// written off the audio thread, cycle laps become takes, the audio record modes, and audio pre-record.
#include "engine/audio/recorder.h"
#include "engine/audio/sequencer.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "platform/files.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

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
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::AudioFileReader;
using gnubase::engine::Client;
using gnubase::engine::Engine;
using gnubase::engine::Event;
using gnubase::engine::Json;
using gnubase::engine::Message;
using gnubase::engine::ObjectId;
using gnubase::engine::Result;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId idOf(const Json& result, const char* kind)
	{
		return result.at(kind).at("id").get<ObjectId>();
	}

	// Waits for the event name, such as recording.added, which the engine announces once a recording is in the
	// project; null after 10 s. failures gets the reasons of the recording.failed events before it.
	Json waitFor(Client& client, const std::string& name, std::vector<std::string>* failures = nullptr)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = client.wait(std::chrono::milliseconds(50));
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event != nullptr && event->name == name)
				return event->data;
			if (event != nullptr && event->name == "recording.failed" && failures != nullptr)
				failures->push_back(event->data.at("reason").get<std::string>());
		}
		return nullptr;
	}

	Json waitForRecording(Client& client)
	{
		return waitFor(client, "recording.added");
	}

	// Frame f of channel c of a ramp file: (f + 1) / 65536, negated on the second channel; exact in float.
	float ramp(int64_t frame, int channel)
	{
		const float value = static_cast<float>(frame + 1) / 65536.0f;
		return channel == 0 ? value : -value;
	}

	std::string writeRamp(const gnubase::test::TempDir& dir, int64_t frames)
	{
		gnubase::test::Audio audio;
		audio.channels = 2;
		for (int64_t f = 0; f < frames; ++f)
			for (int c = 0; c < 2; ++c)
				audio.samples.push_back(ramp(f, c));
		const std::filesystem::path file = dir.path() / "ramp.wav";
		gnubase::test::writeWav(file, audio);
		return file.u8string();
	}

	// The audio events of a track, sorted by position.
	std::vector<Json> eventsOn(Client& client, ObjectId track)
	{
		std::vector<Json> events;
		const Json project = run(client, "project.get");
		for (const Json& event : project.at("audioEvents"))
			if (event.at("track") == track)
				events.push_back(event);
		std::sort(events.begin(), events.end(),
			[](const Json& a, const Json& b) { return a.at("position") < b.at("position"); });
		return events;
	}

	// The path of the media file that an audio event plays, or empty.
	std::string pathOf(Client& client, const Json& event)
	{
		const Json project = run(client, "project.get");
		for (const Json& clip : project.at("clips"))
			if (clip.at("id") == event.at("clip"))
				for (const Json& media : project.at("media"))
					if (media.at("id") == clip.at("media"))
						return media.at("path").get<std::string>();
		return {};
	}

	// One channel of an audio file.
	std::vector<float> channelOf(const std::string& path, int channel)
	{
		const auto reader = AudioFileReader::open(path);
		const int channels = reader->info().channels;
		std::vector<float> interleaved(static_cast<size_t>(reader->info().frames * channels));
		interleaved.resize(reader->read(interleaved.data(), static_cast<size_t>(reader->info().frames)) *
			static_cast<size_t>(channels));
		std::vector<float> samples;
		for (auto i = static_cast<size_t>(channel); i < interleaved.size(); i += static_cast<size_t>(channels))
			samples.push_back(interleaved[i]);
		return samples;
	}

	std::vector<float> recorded(Client& client, int channel, int64_t start, int64_t frames)
	{
		return run(client, "audio.captureInput", {{"channel", channel}, {"start", start}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	}

	std::vector<float> slice(const std::vector<float>& samples, int64_t start, int64_t frames)
	{
		return {samples.begin() + start, samples.begin() + start + frames};
	}

	// A saved project (recordings go into its media folder) with a record-enabled stereo audio track on the main
	// input bus, which doesn't monitor: the loopback would feed it back. It records 32-bit float files, which hold
	// the input exactly.
	struct Setup
	{
		explicit Setup(const Json& device)
		{
			run(client, "audio.setDevice", device);
			run(client, "settings.set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
			run(client, "project.set", {{"recordBitDepth", "float32"}});
			run(client, "project.save", {{"path", (dir.path() / "take.dawproject").u8string()}});
			const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
			track = idOf(added, "track");
			channel = idOf(added, "channel");
			run(client, "channel.set", {{"channel", channel}, {"recordEnable", true}});
		}

		// Stops, and renders on until the input that was still on its way has arrived: the recording ends.
		Json stop()
		{
			run(client, "transport.stop");
			run(client, "audio.render", {{"frames", 640}});
			return waitForRecording(client);
		}

		gnubase::test::TempDir dir;
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
	};

	Json sineInput()
	{
		return {{"processor", "sine"}, {"parameters", {{"Frequency", 440.0}, {"Level", 0.5}}}};
	}

	// Hands a Recorder prepared for one channel and g_blockFrames frames block number index of the device's input,
	// recorded at its own position, or where plays says, or not recorded. discards counts the recordings that Re-Record
	// has thrown away so far.
	constexpr uint32_t g_blockFrames = 64;

	void processBlock(gnubase::engine::Recorder& recorder, gnubase::engine::PlayedPositions& played, uint64_t index,
		bool recording, const gnubase::engine::MidiTap::Sequencers& sequencers = {},
		std::optional<int64_t> plays = std::nullopt, uint64_t discards = 0)
	{
		namespace engine = gnubase::engine;
		std::vector<float> input(g_blockFrames, 0.25f);
		const float* const inputs[] = {input.data()};
		const gnubase::audio::MidiBuffer midiIn;
		gnubase::audio::MidiBuffer midiOut;
		const uint64_t position = index * g_blockFrames;
		const engine::graph::TransportSegment segment{
			0, g_blockFrames, plays.value_or(static_cast<int64_t>(position)), recording};
		engine::graph::TransportBlock transport;
		transport.playing = true;
		transport.segments = &segment;
		transport.segmentCount = 1;
		transport.recording = recording;
		transport.discards = discards;
		played.add(position, g_blockFrames, transport);
		recorder.process({inputs, nullptr, g_blockFrames, position, 0, midiIn, midiOut}, played, 0, sequencers,
			engine::graph::EventBuffer());
	}

	// A setup that records one mono track into folder.
	gnubase::engine::RecordSetup recordInto(const std::filesystem::path& folder)
	{
		gnubase::engine::RecordSetup setup;
		setup.folder = folder;
		setup.format.sampleFormat = gnubase::engine::SampleFormat::Float32;
		setup.tracks = {{1, "Audio", {0}}};
		return setup;
	}
}

TEST_CASE("recording through the dummy device matches its input sample-exactly", "[integration]")
{
	// A ramp leaves the outputs at 1000 and comes back through the loopback 257 frames later.
	Setup setup(
		{{"blockSize", 64}, {"captureSeconds", 1}, {"inputLatency", 100}, {"outputLatency", 157}, {"loopback", true}});
	Client& client = setup.client;
	const Json player = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", player.at("channel").at("id")}, {"input", 0}});
	const ObjectId media = idOf(run(client, "media.add", {{"path", writeRamp(setup.dir, 500)}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	run(client, "audioEvent.add", {{"track", idOf(player, "track")}, {"clip", clip}, {"position", 1000}});

	CHECK(run(client, "transport.record").at("recording") == true);
	run(client, "audio.render", {{"frames", 4800}});
	const Json added = setup.stop();
	REQUIRE(added.is_object());

	// One event that plays the take where it was played, from a 32-bit float WAV file in the media folder.
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == 0);
	CHECK(events[0].at("offset") == 0);
	CHECK(events[0].at("length") == 4800);
	CHECK(added.at("events") == Json::array({events[0].at("id")}));
	const std::string path = pathOf(client, events[0]);
	CHECK(std::filesystem::u8path(path).parent_path() == setup.dir.path() / "Audio");
	const auto reader = AudioFileReader::open(path);
	CHECK(reader->info().sampleFormat == gnubase::engine::SampleFormat::Float32);
	CHECK(reader->info().sampleRate == 48000.0);
	CHECK(reader->info().channels == 2);
	for (int c = 0; c < 2; ++c)
	{
		const std::vector<float> samples = channelOf(path, c);
		REQUIRE(samples.size() == 4800);
		CHECK(samples == recorded(client, c, 0, 4800)); // what the input brought, placed where it was played
		for (int64_t f = 0; f < 4800; ++f)
		{
			const float expected = f >= 1000 && f < 1500 ? ramp(f - 1000, c) : 0.0f;
			if (samples[static_cast<size_t>(f)] != expected)
				FAIL("channel " << c << " frame " << f << ": " << samples[static_cast<size_t>(f)]);
		}
	}

	// One undo step takes the recording out of the project again.
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Record");
	run(client, "history.undo");
	CHECK(eventsOn(client, setup.track).empty());
}

TEST_CASE("a recording's growing takes and peaks can be read while it records", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});

	// The disk thread writes blocks off the audio thread: wait until enough frames are in the takes.
	Json recording = Json{{"tracks", Json::array()}};
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (std::chrono::steady_clock::now() < deadline)
	{
		recording = run(client, "recording.get");
		if (!recording.at("tracks").empty())
		{
			const Json& files = recording.at("tracks").at(0).at("files");
			if (!files.empty() && files.at(0).at("takes").at(0).at("length").get<int64_t>() >= 2048)
				break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(!recording.at("tracks").empty());
	const Json& track = recording.at("tracks").at(0);
	CHECK(track.at("track") == setup.track);
	const Json& file = track.at("files").at(0);
	const auto media = file.at("media").get<uint64_t>();
	CHECK(file.at("channels") == 2);
	CHECK(file.at("sampleRate") == 48000.0);
	const Json& take = file.at("takes").at(0);
	const auto length = take.at("length").get<int64_t>();
	REQUIRE(length >= 2048);
	CHECK(take.at("position") == 0);
	CHECK(take.at("offset") == 0);

	const int64_t checked = length - (length % 256); // whole finest peaks, so the prefix matches the finished file
	REQUIRE(checked > 0);
	const Json growing =
		run(client, "media.peaks", {{"media", media}, {"start", 0}, {"frames", checked}, {"pixels", 8}});
	CHECK(growing.at("status") == "recording");
	CHECK(growing.at("available").get<int64_t>() >= length);
	REQUIRE(growing.at("channels").size() == 2);
	const Json changed = waitFor(client, "recording.changed");
	REQUIRE(changed.is_object());
	CHECK(changed.contains("tracks"));

	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(run(client, "recording.get").at("tracks").empty());
	const Json project = run(client, "project.get");
	ObjectId clip = 0;
	const ObjectId eventId = added.at("events").at(0).get<ObjectId>();
	for (const Json& event : project.at("audioEvents"))
		if (event.at("id") == eventId)
			clip = event.at("clip").get<ObjectId>();
	ObjectId finalMedia = 0;
	for (const Json& item : project.at("clips"))
		if (item.at("id") == clip)
			finalMedia = item.at("media").get<ObjectId>();
	REQUIRE(finalMedia != 0);
	const Json stopped =
		run(client, "media.peaks", {{"media", finalMedia}, {"start", 0}, {"frames", checked}, {"pixels", 8}});
	CHECK(stopped.at("status") == "ready");
	CHECK(stopped.at("channels") == growing.at("channels"));
}

TEST_CASE("recording.changed reports the takes of cycle and punch-in recordings", "[integration]")
{
	const std::string mode = GENERATE(std::string("cycle"), std::string("punchIn"));
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	if (mode == "cycle")
	{
		run(client, "transport.set", {{"left", 500}, {"right", 2000}, {"cycle", true}});
		run(client, "transport.locate", {{"position", 500}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 3700}});
	}
	else
	{
		run(client, "transport.set", {{"left", 2400}, {"punchIn", true}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 4800}});
	}
	Json recording = Json{{"tracks", Json::array()}};
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (std::chrono::steady_clock::now() < deadline)
	{
		recording = run(client, "recording.get");
		const Json& tracks = recording.at("tracks");
		if (!tracks.empty() && !tracks.at(0).at("files").empty())
		{
			const Json& takes = tracks.at(0).at("files").at(0).at("takes");
			if (!takes.empty() &&
				(mode == "cycle" ? takes.size() >= 2
								 : takes.at(0).at("position") == 2400 && takes.at(0).at("length").get<int64_t>() > 0))
				break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(!recording.at("tracks").empty());
	const Json& takes = recording.at("tracks").at(0).at("files").at(0).at("takes");
	REQUIRE(!takes.empty());
	if (mode == "cycle")
	{
		REQUIRE(takes.size() >= 2);
		CHECK(takes.at(0).at("position") == 500);
		CHECK(takes.at(1).at("position") == 500);
		CHECK(takes.at(1).at("offset").get<int64_t>() >= 1500);
	}
	else
	{
		CHECK(takes.at(0).at("position") == 2400);
	}
	REQUIRE(setup.stop().is_object());
}

TEST_CASE("input bus sections are printed into recordings while track sections are not", "[integration]")
{
	const int latency = GENERATE(0, 257);
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}, {"inputLatency", latency}});
	Client& client = setup.client;
	const Json project = run(client, "project.get");
	const ObjectId input = project.at("channels")[0].at("input").get<ObjectId>();
	run(client, "bus.set", {{"bus", input}, {"pre", {{"gain", -6.0}, {"phase", true}}}});
	// The track's own processing changes monitoring, not what is written to its file.
	run(client, "channel.set", {{"channel", setup.channel}, {"pre", {{"gain", 12.0}}}});
	const Json second = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	run(client, "channel.set", {{"channel", second.at("channel").at("id")}, {"recordEnable", true}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});
	REQUIRE(setup.stop().is_object());
	for (const ObjectId track : {setup.track, idOf(second, "track")})
	{
		const std::vector<Json> events = eventsOn(client, track);
		REQUIRE(events.size() == 1);
		const std::vector<float> samples = channelOf(pathOf(client, events[0]), 0);
		const std::vector<float> raw = recorded(client, 0, 0, 4800);
		REQUIRE(samples.size() == raw.size());
		const auto gain = static_cast<float>(-std::pow(10.0, -6.0 / 20.0));
		for (size_t i = 0; i < samples.size(); ++i)
			if (samples[i] != raw[i] * gain)
				FAIL("track " << track << " frame " << i << ": " << samples[i] << " != " << raw[i] * gain);
	}
}

TEST_CASE("a track records an external input of the control room after its input gain and phase", "[integration]")
{
	// The dummy device's inputs all carry the same sine; the external input reads the first of them.
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "controlRoom.addChannel",
		{{"type", "external"}, {"name", "CD"}, {"format", "mono"}, {"ports", {"Input 1"}}});
	run(client, "channel.set",
		{{"channel", setup.channel}, {"controlRoomInput", {{"type", "external"}, {"number", 1}}}});
	// No bus takes the device port: the control room's channel does.
	CHECK(run(client, "project.get").at("channels")[0].at("input") == 0);

	// The graph that plays takes the channel's ports, which the recorder's setup reads.
	run(client, "audio.render", {{"frames", 64}});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(run(client, "transport.record").at("recording") == true);
	run(client, "audio.render", {{"frames", 4800}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	const std::vector<float> samples = channelOf(pathOf(client, events[0]), 0);
	const std::vector<float> raw = recorded(client, 0, 0, 4800);
	REQUIRE(samples.size() == raw.size());
	for (size_t i = 0; i < samples.size(); ++i)
		if (samples[i] != raw[i])
			FAIL("frame " << i << ": " << samples[i] << " != " << raw[i]);

	// Its input gain and phase are the channel's: -6 dB turned around, which the next take records.
	run(client, "controlRoom.setChannel", {{"type", "external"}, {"number", 1}, {"gain", -6.0}, {"phase", true}});
	run(client, "history.undo"); // the take, still the one step to take back
	const Json take = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	run(client, "channel.set",
		{{"channel", take.at("channel").at("id")}, {"controlRoomInput", {{"type", "external"}, {"number", 1}}},
			{"recordEnable", true}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> second = eventsOn(client, idOf(take, "track"));
	REQUIRE(second.size() == 1);
	const std::vector<float> turned = channelOf(pathOf(client, second[0]), 0);
	const float gain = static_cast<float>(-std::pow(10.0, -6.0 / 20.0));
	// The transport went on from where the first take ended, and the input's sine with it: the take is compared
	// with what the device's input held at its position.
	const std::vector<float> turnedFrom =
		recorded(client, 0, second[0].at("position").get<int64_t>(), 4800);
	REQUIRE(turned.size() == turnedFrom.size());
	for (size_t i = 0; i < turned.size(); ++i)
		if (turned[i] != turnedFrom[i] * gain)
			FAIL("frame " << i << ": " << turned[i] << " != " << turnedFrom[i] << " * " << gain);
}

TEST_CASE("a track records the talkback of the control room", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "controlRoom.addChannel", {{"type", "talkback"}, {"ports", {"Input 1"}}});
	run(client, "channel.set",
		{{"channel", setup.channel}, {"controlRoomInput", {{"type", "talkback"}, {"number", 1}}}});

	// Neither talk nor a cue channel is needed: the track records the talkback's microphone.
	run(client, "audio.render", {{"frames", 64}});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(run(client, "transport.record").at("recording") == true);
	run(client, "audio.render", {{"frames", 4800}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	const std::vector<float> samples = channelOf(pathOf(client, events[0]), 0);
	const std::vector<float> raw = recorded(client, 0, 0, 4800);
	REQUIRE(samples.size() == raw.size());
	for (size_t i = 0; i < samples.size(); ++i)
		if (samples[i] != raw[i])
			FAIL("frame " << i << ": " << samples[i] << " != " << raw[i]);
}

TEST_CASE("a track keeps the control room input its project saves while the channel is gone", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	// External 1 exists, external 2 does not: the track's input is silent, and keeps the choice.
	run(client, "controlRoom.addChannel", {{"type", "external"}, {"format", "mono"}, {"ports", {"Input 1"}}});
	run(client, "channel.set",
		{{"channel", setup.channel}, {"controlRoomInput", {{"type", "external"}, {"number", 2}}}});
	const std::string path = (setup.dir.path() / "room.dawproject").u8string();
	CHECK(run(client, "project.save", {{"path", path}}).is_object());
	const Json choice = {{"type", "external"}, {"number", 2}};
	const auto stored = [&client, &choice]
	{
		REQUIRE(run(client, "project.get").at("channels").size() == 1);
		const Json channel = run(client, "project.get").at("channels")[0];
		CHECK(channel.at("controlRoomInput") == choice);
		CHECK(channel.at("input") == 0);
		return channel;
	};
	stored();

	// The project file keeps it.
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	REQUIRE(stored().at("recordEnable") == true);

	// The channel that comes back is the track's input again.
	run(client, "controlRoom.addChannel", {{"type", "external"}, {"format", "mono"}, {"ports", {"Input 1"}}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(run(client, "transport.record").at("recording") == true);
	run(client, "audio.render", {{"frames", 4800}});
	REQUIRE(setup.stop().is_object());
	REQUIRE(stored().at("id").is_number());
	const std::vector<Json> events =
		eventsOn(client, run(client, "project.get").at("tracks")[0].at("id").get<ObjectId>());
	REQUIRE(events.size() == 1);
	const std::vector<float> samples = channelOf(pathOf(client, events[0]), 0);
	const std::vector<float> raw = recorded(client, 0, 0, 4800);
	REQUIRE(samples.size() == raw.size());
	for (size_t i = 0; i < samples.size(); ++i)
		if (samples[i] != raw[i])
			FAIL("frame " << i << ": " << samples[i] << " != " << raw[i]);
}

TEST_CASE("an input bus's inserts are recorded with their effect, and their latency is compensated", "[integration]")
{
	const bool adjust = GENERATE(true, false);
	CAPTURE(adjust);
	Setup setup({{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()},
		{"adjustRecordLatency", adjust}});
	Client& client = setup.client;
	const ObjectId input = run(client, "project.get").at("channels")[0].at("input").get<ObjectId>();
	const ObjectId gain =
		idOf(run(client, "plugin.insert", {{"channel", input}, {"plugin", "builtin:gainPan"}}), "slot");
	const ObjectId limiter =
		idOf(run(client, "plugin.insert", {{"channel", input}, {"plugin", "builtin:limiter"}}), "slot");
	gnubase::test::waitForPlugin(client, gain);
	gnubase::test::waitForPlugin(client, limiter);
	run(client, "parameter.set",
		{{"channel", input}, {"target", {{"type", "plugin"}, {"slot", gain}, {"parameter", 0}}}, {"value", -6.0}});
	run(client, "parameter.set",
		{{"channel", input}, {"target", {{"type", "plugin"}, {"slot", limiter}, {"parameter", 1}}}, {"value", 0.0}});
	// A second track records another input bus's device input as it is.
	const ObjectId plain =
		idOf(run(client, "bus.add", {{"direction", "input"}, {"ports", {"Input 1", "Input 2"}}}), "bus");
	const Json second = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", idOf(second, "channel")}, {"input", plain}, {"recordEnable", true}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});
	REQUIRE(setup.stop().is_object());

	const auto take = [&](ObjectId track)
	{
		const std::vector<Json> events = eventsOn(client, track);
		REQUIRE(events.size() == 1);
		CHECK(events[0].at("position") == 0);
		return channelOf(pathOf(client, events[0]), 0);
	};
	const std::vector<float> processed = take(setup.track);
	const std::vector<float> raw = take(idOf(second, "track"));
	REQUIRE(processed.size() == 4800);
	REQUIRE(raw.size() == 4800);
	const auto gainValue = static_cast<float>(std::pow(10.0, -6.0 / 20.0));
	const size_t late = adjust ? 0 : 48; // the limiter's 1 ms look-ahead at 48 kHz
	for (size_t f = late; f < raw.size(); ++f)
	{
		const float expected = raw[f - late] * gainValue;
		if (std::abs(processed[f] - expected) > 1e-6f)
			FAIL("frame " << f << ": " << processed[f] << " != " << expected);
	}
}

TEST_CASE("a mono track records only the channel of a stereo input bus that it takes", "[integration]")
{
	const bool processed = GENERATE(false, true); // from the device's port, or after the bus's sections
	CAPTURE(processed);
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	// The left channel has no port, the right one the sine.
	const ObjectId input = run(client, "project.get").at("channels")[0].at("input").get<ObjectId>();
	run(client, "bus.set", {{"bus", input}, {"ports", {"", "Input 2"}}});
	if (processed)
		run(client, "bus.set", {{"bus", input}, {"pre", {{"phase", true}}}});
	run(client, "channel.set", {{"channel", setup.channel}, {"format", "mono"}});
	const auto addTrack = [&](int channel)
	{
		const Json added = run(client, "track.add",
			{{"type", "audio"}, {"timeBase", "linear"}, {"format", "mono"}, {"inputChannel", channel}});
		run(client, "channel.set", {{"channel", idOf(added, "channel")}, {"recordEnable", true}});
		return idOf(added, "track");
	};
	const ObjectId left = addTrack(0);
	const ObjectId right = addTrack(1);

	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});
	REQUIRE(setup.stop().is_object());
	const auto file = [&](ObjectId track)
	{
		const std::vector<Json> events = eventsOn(client, track);
		REQUIRE(events.size() == 1);
		return channelOf(pathOf(client, events[0]), 0);
	};
	std::vector<float> sine = recorded(client, 1, 0, 4800);
	if (processed)
		std::transform(sine.begin(), sine.end(), sine.begin(), [](float sample) { return -sample; });
	const std::vector<float> silence(4800, 0.0f);
	CHECK((file(right) == sine));
	CHECK((file(left) == silence));
	CHECK((file(setup.track) == silence)); // the whole bus: its first channel, as before
}

TEST_CASE("an input bus's own latency doesn't make its recordings late", "[integration]")
{
	const bool adjust = GENERATE(true, false);
	const int device = GENERATE(0, 257);
	CAPTURE(adjust, device);
	Setup setup({{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()},
		{"inputLatency", device}, {"adjustRecordLatency", adjust}});
	Client& client = setup.client;
	// A limiter that leaves the sine alone but for its 1 ms look-ahead, and a track on another input bus, which records
	// the device's input as it is.
	const ObjectId input = run(client, "project.get").at("channels")[0].at("input").get<ObjectId>();
	run(client, "bus.set", {{"bus", input}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
	const ObjectId plain =
		idOf(run(client, "bus.add", {{"direction", "input"}, {"ports", {"Input 1", "Input 2"}}}), "bus");
	const Json second = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", idOf(second, "channel")}, {"input", plain}, {"recordEnable", true}});
	// A third one records a group channel, which plays a ramp.
	const ObjectId group = idOf(run(client, "track.add", {{"type", "group"}}), "channel");
	const Json player = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", idOf(player, "channel")}, {"input", 0}, {"output", group}});
	const ObjectId media = idOf(run(client, "media.add", {{"path", writeRamp(setup.dir, 500)}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	run(client, "audioEvent.add", {{"track", idOf(player, "track")}, {"clip", clip}, {"position", 1000}});
	const Json third = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", idOf(third, "channel")}, {"input", group}, {"recordEnable", true}});
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});
	REQUIRE(setup.stop().is_object());

	const auto take = [&](ObjectId track)
	{
		const std::vector<Json> events = eventsOn(client, track);
		REQUIRE(events.size() == 1);
		CHECK(events[0].at("position") == 0);
		return channelOf(pathOf(client, events[0]), 0);
	};
	const std::vector<float> processed = take(setup.track);
	const std::vector<float> raw = take(idOf(second, "track"));
	REQUIRE(processed.size() == 4800);
	REQUIRE(raw.size() == 4800);
	const size_t late = adjust ? 0 : 48;
	for (size_t f = late; f < raw.size(); ++f)
		if (std::abs(processed[f] - raw[f - late]) > 1e-6f)
			FAIL("frame " << f << ": " << processed[f] << " != " << raw[f - late]);
	const std::vector<float> played = take(idOf(third, "track"));
	REQUIRE(played.size() == 4800);
	for (int64_t f = 0; f < 4800; ++f)
	{
		const float expected = f >= 1000 && f < 1500 ? ramp(f - 1000, 0) : 0.0f;
		if (played[static_cast<size_t>(f)] != expected)
			FAIL("group frame " << f << ": " << played[static_cast<size_t>(f)] << " != " << expected);
	}
}

TEST_CASE("arming a track on an input bus with latency doesn't split a running take", "[integration]")
{
	Setup setup({{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const ObjectId limited =
		idOf(run(client, "bus.add", {{"direction", "input"}, {"ports", {"Input 1", "Input 2"}}}), "bus");
	run(client, "bus.set", {{"bus", limited}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
	const ObjectId other =
		idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}}), "channel");
	run(client, "channel.set", {{"channel", other}, {"input", limited}});
	const auto arm = [&](bool on)
	{
		run(client, "channel.set", {{"channel", other}, {"recordEnable", on}});
		run(client, "audio.render", {{"frames", 1600}});
	};
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1600}});
	arm(true);
	arm(false);
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == 0);
	CHECK(events[0].at("length") == 4800);
	const std::vector<float> samples = channelOf(pathOf(client, events[0]), 0);
	REQUIRE(samples.size() == 4800);
	// The whole input, lined up with the project, as arming another track on a bus with latency doesn't move it.
	for (size_t f = 0; f < samples.size(); ++f)
	{
		const double cycles = static_cast<double>(f) * 440.0 / 48000.0;
		const double expected = 0.5 * std::sin(2.0 * 3.14159265358979323846 * cycles);
		if (std::abs(samples[f] - expected) > 1e-4)
			FAIL("frame " << f << ": " << samples[f] << " != " << expected);
	}
}

TEST_CASE("processed input busses beyond the capture limit still record device audio", "[integration]")
{
	constexpr int inputs = gnubase::engine::g_graphChannels + 8;
	const bool sections = GENERATE(false, true);
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"inputChannels", inputs}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	std::vector<ObjectId> tracks;
	tracks.reserve(inputs);
	for (int i = 0; i < inputs; ++i)
	{
		const ObjectId input =
			idOf(run(client, "bus.add",
					 {{"direction", "input"}, {"channels", 1}, {"ports", {"Input " + std::to_string(i + 1)}}}),
				"bus");
		if (sections)
			run(client, "bus.set", {{"bus", input}, {"pre", {{"gain", -6.0}}}});
		else
			run(client, "bus.set", {{"bus", input}, {"volume", -6.0}});
		const Json added = run(client, "track.add", {{"type", "audio"}, {"channels", 1}, {"timeBase", "linear"}});
		tracks.push_back(idOf(added, "track"));
		run(client, "channel.set",
			{{"channel", idOf(added, "channel")}, {"input", input}, {"output", 0}, {"recordEnable", true}});
	}
	// Let the bus faders take their values while stopped, before recording starts.
	run(client, "audio.render", {{"frames", 64}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(added.at("events").size() == tracks.size());
	for (size_t i = 0; i < tracks.size(); ++i)
	{
		INFO("input " << i + 1);
		const std::vector<Json> events = eventsOn(client, tracks[i]);
		REQUIRE(events.size() == 1);
		const std::vector<float> file = channelOf(pathOf(client, events[0]), 0);
		REQUIRE(file.size() == 4800);
		float peak = 0.0F;
		for (const float sample : file)
			peak = std::max(peak, std::abs(sample));
		// The sources that fit keep processing; the rest fall back to raw device input at unity gain.
		const double expected = i < gnubase::engine::g_graphChannels ? 0.5 * std::pow(10.0, -6.0 / 20.0) : 0.5;
		CHECK(std::abs(peak - expected) < 0.00001);
	}
}

TEST_CASE("recorded input bus gain keeps its ramp when processing returns to defaults", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const ObjectId input = run(client, "project.get").at("channels")[0].at("input").get<ObjectId>();
	run(client, "bus.set", {{"bus", input}, {"pre", {{"gain", -6.0}}}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 960}});
	run(client, "bus.set", {{"bus", input}, {"pre", {{"gain", 0.0}}}});
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	const std::vector<float> file = channelOf(pathOf(client, events[0]), 0);
	const std::vector<float> raw = recorded(client, 0, 0, 1600);
	REQUIRE(file.size() == raw.size());
	const double before = std::pow(10.0, -6.0 / 20.0);
	for (size_t i = 0; i < file.size(); ++i)
	{
		const double fraction = i < 960 ? 0.0 : std::min(1.0, static_cast<double>(i - 960) / 240.0);
		const auto gain = static_cast<float>(before + ((1.0 - before) * fraction));
		if (std::abs(file[i] - (raw[i] * gain)) > 0.000001F)
			FAIL("frame " << i << ": " << file[i] << " != " << raw[i] * gain);
	}
}

TEST_CASE("a track that records a group channel or an output bus records what it plays", "[integration]")
{
	// A downmix: the track's input is a group channel or an output bus, and it records what reaches its input from the
	// graph, where the tracks routed there played it (reference manual pp. 472-473), not the device's inputs.
	const auto record = [](bool bus)
	{
		Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"inputLatency", 100}, {"outputLatency", 157}});
		Client& client = setup.client;
		const Json source =
			bus ? run(client, "bus.add", {{"direction", "output"}}) : run(client, "track.add", {{"type", "group"}});
		const ObjectId id = bus ? idOf(source, "bus") : idOf(source, "channel");
		// A track that plays a ramp into it, and the record-enabled track of the setup, which records it.
		const Json player = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
		run(client, "channel.set", {{"channel", idOf(player, "channel")}, {"output", id}});
		run(client, "channel.set", {{"channel", setup.channel}, {"input", id}});
		const ObjectId media = idOf(run(client, "media.add", {{"path", writeRamp(setup.dir, 500)}}), "media");
		const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
		run(client, "audioEvent.add", {{"track", idOf(player, "track")}, {"clip", clip}, {"position", 1000}});

		CHECK(run(client, "transport.record").at("recording") == true);
		run(client, "audio.render", {{"frames", 4800}});
		const Json added = setup.stop();
		REQUIRE(added.is_object());

		// One event that plays the take where it was played, holding the ramp where the source played it.
		const std::vector<Json> events = eventsOn(client, setup.track);
		REQUIRE(events.size() == 1);
		CHECK(events[0].at("position") == 0);
		CHECK(events[0].at("length") == 4800);
		const std::string path = pathOf(client, events[0]);
		const auto reader = AudioFileReader::open(path);
		REQUIRE(reader->info().channels == 2);
		for (int c = 0; c < 2; ++c)
		{
			const std::vector<float> samples = channelOf(path, c);
			REQUIRE(samples.size() == 4800);
			for (int64_t f = 0; f < 4800; ++f)
			{
				const float expected = f >= 1000 && f < 1500 ? ramp(f - 1000, c) : 0.0f;
				if (samples[static_cast<size_t>(f)] != expected)
					FAIL("channel " << c << " frame " << f << ": " << samples[static_cast<size_t>(f)]);
			}
		}
	};
	SECTION("a group channel as input")
	{
		record(false);
	}
	SECTION("an output bus as input")
	{
		record(true);
	}
}

TEST_CASE("a recording keeps its sources while tracks are armed and disarmed (#2998)", "[integration]")
{
	// Two tracks that each record a group channel of their own, first above second, and two players that play the same
	// ramp into the groups, the second one 100 frames later, so that every frame tells which group it is from.
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"inputLatency", 100}, {"outputLatency", 157}});
	Client& client = setup.client;
	const Json below = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	const std::array<ObjectId, 2> tracks = {setup.track, idOf(below, "track")};
	const std::array<ObjectId, 2> channels = {setup.channel, idOf(below, "channel")};
	const ObjectId media = idOf(run(client, "media.add", {{"path", writeRamp(setup.dir, 9000)}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	std::array<ObjectId, 2> groups{};
	for (size_t i = 0; i < 2; ++i)
	{
		const Json group = run(client, "track.add", {{"type", "group"}});
		groups.at(i) = idOf(group, "channel");
		run(client, "channel.set", {{"channel", channels.at(i)}, {"input", groups.at(i)}});
		const Json player = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
		run(client, "channel.set", {{"channel", idOf(player, "channel")}, {"output", groups.at(i)}});
		run(client, "audioEvent.add", {{"track", idOf(player, "track")}, {"clip", clip}, {"position", 100 * i}});
	}
	const auto arm = [&](size_t index, bool on)
	{ run(client, "channel.set", {{"channel", channels.at(index)}, {"recordEnable", on}}); };
	// The newest event of the track, from position on, has the ramp of the track's own group from there to its end,
	// or up to silentFrom and silence after it.
	const auto check = [&](size_t index, int64_t position, int64_t length, int64_t silentFrom = 1 << 20)
	{
		const std::vector<Json> events = eventsOn(client, tracks.at(index));
		REQUIRE(!events.empty());
		CHECK(events.back().at("position") == position);
		CHECK(events.back().at("length") == length);
		const std::string path = pathOf(client, events.back());
		for (int c = 0; c < 2; ++c)
		{
			const std::vector<float> samples = channelOf(path, c);
			REQUIRE(samples.size() == static_cast<size_t>(length));
			for (int64_t f = 0; f < length; ++f)
			{
				const int64_t frame = position + f - (100 * static_cast<int64_t>(index));
				const float expected = frame < 0 || position + f >= silentFrom ? 0.0f : ramp(frame, c);
				if (samples[static_cast<size_t>(f)] != expected)
					FAIL("track " << index << " channel " << c << " frame " << f << ": "
								  << samples[static_cast<size_t>(f)] << " != " << expected);
			}
		}
	};

	SECTION("a track above the recording one is armed")
	{
		arm(0, false);
		arm(1, true);
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 2400}});
		arm(0, true);
		run(client, "audio.render", {{"frames", 2400}});
		REQUIRE(setup.stop().is_object());
		CHECK(eventsOn(client, tracks[0]).empty()); // not armed when it started
		check(1, 0, 4800);

		// The next recording takes both, each its own.
		run(client, "transport.locate", {{"position", 6000}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 1600}});
		REQUIRE(setup.stop().is_object());
		check(0, 6000, 1600);
		check(1, 6000, 1600);
	}
	SECTION("a recording track is disarmed while another one goes on")
	{
		arm(1, true);
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 2400}});
		arm(0, false);
		run(client, "audio.render", {{"frames", 2400}});
		REQUIRE(setup.stop().is_object());
		check(0, 0, 4800);
		check(1, 0, 4800);
	}
	SECTION("a track is armed after the stop, before the input still on its way has come in")
	{
		arm(0, false);
		arm(1, true);
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 4800}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 64}});
		arm(0, true);
		run(client, "audio.render", {{"frames", 640}});
		REQUIRE(waitForRecording(client).is_object());
		check(1, 0, 4800);
	}
	SECTION("every track is disarmed after the stop, before the input still on its way has come in")
	{
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 4800}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 64}});
		arm(0, false);
		run(client, "audio.render", {{"frames", 640}});
		REQUIRE(waitForRecording(client).is_object());
		check(0, 0, 4800);
	}
	SECTION("the group a track records is removed")
	{
		arm(1, true); // without a track that has an input the recording would end
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 2400}});
		Json group;
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == groups[0])
				group = channel.at("track");
		run(client, "track.remove", {{"track", group}});
		run(client, "audio.render", {{"frames", 2400}});
		REQUIRE(setup.stop().is_object());
		check(0, 0, 4800, 2400);
	}
}

TEST_CASE("a downmix recording lines up with a plugin latency on its path when Adjust for Record Latency is on",
	"[integration]")
{
	for (const bool adjust : {false, true})
	{
		CAPTURE(adjust);
		Setup setup(
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}, {"adjustRecordLatency", adjust}});
		Client& client = setup.client;
		const Json source = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
		const ObjectId sourceTrack = idOf(source, "track");
		const ObjectId sourceChannel = idOf(source, "channel");
		const ObjectId group = idOf(run(client, "track.add", {{"type", "group"}}), "channel");
		run(client, "channel.set", {{"channel", sourceChannel}, {"output", group}});
		const ObjectId slot =
			idOf(run(client, "plugin.insert", {{"channel", sourceChannel}, {"plugin", "builtin:limiter"}}), "slot");
		gnubase::test::waitForPlugin(client, slot);
		run(client, "channel.set", {{"channel", setup.channel}, {"input", group}});
		const ObjectId media = idOf(run(client, "media.add", {{"path", writeRamp(setup.dir, 500)}}), "media");
		const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
		run(client, "audioEvent.add", {{"track", sourceTrack}, {"clip", clip}, {"position", 1000}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 4800}});
		REQUIRE(setup.stop().is_object());
		const std::vector<Json> events = eventsOn(client, setup.track);
		REQUIRE(events.size() == 1);
		const std::vector<float> samples = channelOf(pathOf(client, events[0]), 0);
		REQUIRE(samples.size() == 4800);
		const int64_t start = 1000 + (adjust ? 0 : 48); // the limiter's 1 ms look-ahead at 48 kHz
		for (int64_t f = 0; f < 4800; ++f)
		{
			const float expected = f >= start && f < start + 500 ? ramp(f - start, 0) : 0.0f;
			if (samples[static_cast<size_t>(f)] != expected)
				FAIL("frame " << f << ": " << samples[static_cast<size_t>(f)] << " != " << expected);
		}
	}
}

TEST_CASE(
	"a recording after a count-in starts where playback starts, with the input's first frame after it", "[integration]")
{
	// A sine whose phase tells the device's frames apart: 441 Hz is three quarters of a cycle on after 1.75 s.
	const Json input = {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}};
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", input}});
	Client& client = setup.client;
	run(client, "metronome.set",
		{{"countIn",
			{{"enabled", true}, {"signature", "custom"},
				{"customSignature", {{"numerator", 7}, {"denominator", 8}}}}}});
	run(client, "transport.locate", {{"position", 1000}});
	CHECK(run(client, "transport.record").at("countingIn") == true);
	constexpr int64_t countIn = 84000; // a bar of 7/8 at 120 BPM: 1.75 s
	run(client, "audio.render", {{"frames", countIn + 4800}});
	setup.stop();

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == 1000);
	CHECK(events[0].at("length") == 4800);
	const std::vector<float> samples = channelOf(pathOf(client, events[0]), 0);
	REQUIRE(samples.size() == 4800);
	for (const int64_t f : {int64_t{0}, int64_t{1}, int64_t{4799}})
	{
		const double cycles = static_cast<double>(countIn + f) * 441.0 / 48000.0;
		const double expected = 0.5 * std::sin(2.0 * 3.14159265358979323846 * (cycles - std::floor(cycles)));
		INFO("frame " << f);
		CHECK(std::abs(samples[static_cast<size_t>(f)] - expected) < 1e-4);
	}
	CHECK(samples[0] < -0.49f); // not the input's first frame, which is 0
}

TEST_CASE("recordings are written in the project setup's record file type and bit depth", "[integration]")
{
	using gnubase::engine::AudioFormat;
	using gnubase::engine::SampleFormat;
	struct Case
	{
		const char* type;
		const char* depth;
		AudioFormat format;
		SampleFormat sampleFormat;
		const char* extension;
		float tolerance; // the quantization step
	};
	const Case cases[] = {
		{"wav", "int16", AudioFormat::Wav, SampleFormat::Int16, ".wav", 1.0f / 32768.0f},
		{"wav", "int32", AudioFormat::Wav, SampleFormat::Int32, ".wav", 1.0f / 8388608.0f},
		{"wav", "float64", AudioFormat::Wav, SampleFormat::Float64, ".wav", 0.0f},
		{"aiff", "int24", AudioFormat::Aiff, SampleFormat::Int24, ".aif", 1.0f / 8388608.0f},
		{"aiff", "int32", AudioFormat::Aiff, SampleFormat::Int32, ".aif", 1.0f / 8388608.0f},
		{"flac", "int16", AudioFormat::Flac, SampleFormat::Int16, ".flac", 1.0f / 32768.0f},
		{"flac", "int24", AudioFormat::Flac, SampleFormat::Int24, ".flac", 1.0f / 8388608.0f},
		{"broadcastWav", "float32", AudioFormat::Wav, SampleFormat::Float32, ".wav", 0.0f},
	};
	for (const Case& each : cases)
	{
		DYNAMIC_SECTION(each.type << " " << each.depth)
		{
			Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
			Client& client = setup.client;
			run(client, "project.set", {{"recordFileType", each.type}, {"recordBitDepth", each.depth}});
			run(client, "transport.record");
			run(client, "audio.render", {{"frames", 2000}});
			REQUIRE(setup.stop().is_object());

			const std::vector<Json> events = eventsOn(client, setup.track);
			REQUIRE(events.size() == 1);
			const std::string path = pathOf(client, events[0]);
			CHECK(std::filesystem::u8path(path).extension() == each.extension);
			const auto reader = AudioFileReader::open(path);
			CHECK(reader->info().format == each.format);
			CHECK(reader->info().sampleFormat == each.sampleFormat);
			CHECK(reader->info().broadcast.has_value() == (std::string(each.type) == "broadcastWav"));
			const std::vector<float> file = channelOf(path, 0);
			const std::vector<float> input = recorded(client, 0, 0, 2000);
			REQUIRE(file.size() == input.size());
			for (size_t f = 0; f < file.size(); ++f)
				if (std::abs(file[f] - input[f]) > each.tolerance)
					FAIL("frame " << f << ": " << file[f] << " instead of " << input[f]);
		}
	}
}

TEST_CASE("audio.waveOver4GB split records Wave files without RF64, which go on in a new file (#2096)", "[integration]")
{
	// Files of at most 10000 bytes instead of 4 GB: 2000 stereo 32-bit float frames need two.
	struct Limit
	{
		Limit() { gnubase::engine::detail::setFileSizeLimit(10000); }
		~Limit() { gnubase::engine::detail::setFileSizeLimit(0); }
		Limit(const Limit&) = delete;
		Limit& operator=(const Limit&) = delete;
		Limit(Limit&&) = delete;
		Limit& operator=(Limit&&) = delete;
	} const limit;
	const std::string choice = GENERATE("rf64", "split");
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.waveOver4GB"}, {"value", choice}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 2000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == (choice == "split" ? 2 : 1));
	size_t frames = 0;
	for (const Json& event : events)
		frames += channelOf(pathOf(client, event), 0).size();
	CHECK(frames == 2000);
}

TEST_CASE("Broadcast Wave recordings describe the track and where the file starts", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "track.set", {{"track", setup.track}, {"name", "Lead vocals"}});
	run(client, "project.set",
		{{"recordFileType", "broadcastWav"}, {"recordBitDepth", "int24"}, {"startTime", 3600.0}});
	run(client, "transport.locate", {{"position", 48000}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1000}});
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == 48000);
	const auto reader = AudioFileReader::open(pathOf(client, events[0]));
	CHECK(reader->info().sampleFormat == gnubase::engine::SampleFormat::Int24);
	REQUIRE(reader->info().broadcast.has_value());
	const gnubase::engine::BroadcastInfo info = reader->info().broadcast.value_or(gnubase::engine::BroadcastInfo{});
	CHECK(info.description == "Lead vocals");
	CHECK(info.originator == "GNUbase");
	CHECK(info.originationDate.size() == 10);
	CHECK(info.originationTime.size() == 8);
	CHECK(info.timeReference == 3601ULL * 48000); // the project start shows 1:00:00, and the file starts 1 s later
}

TEST_CASE(
	"Broadcast Wave recordings take the description, author and reference of the user settings (#580)", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "track.set", {{"track", setup.track}, {"name", "Lead vocals"}});
	// The author and the reference are cut to their fields' 32 bytes.
	const std::string author(40, 'a');
	run(client, "settings.set",
		{{"values",
			{{"audio.broadcastDescription", "Session one"}, {"audio.broadcastAuthor", author},
				{"audio.broadcastReference", "REF-0042"}}}});
	run(client, "project.set", {{"recordFileType", "broadcastWav"}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	const auto reader = AudioFileReader::open(pathOf(client, events[0]));
	const gnubase::engine::BroadcastInfo info = reader->info().broadcast.value_or(gnubase::engine::BroadcastInfo{});
	CHECK(info.description == "Session one");
	CHECK(info.originator == author.substr(0, 32));
	CHECK(info.originatorReference == "REF-0042");
}

TEST_CASE("Wave and AIFF recordings carry the description, author and reference as text (#580)", "[integration]")
{
	// The text of the first chunk with this id: a WAV size is little-endian and its text ends with a null character,
	// an AIFF size is big-endian.
	const auto chunkText = [](const std::string& path, const std::string& id, bool bigEndian)
	{
		std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
		const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		const size_t at = bytes.find(id);
		if (at == std::string::npos)
			return std::string("(none)");
		size_t size = 0;
		for (size_t i = 0; i < 4; ++i)
			size |= size_t{static_cast<unsigned char>(bytes[at + 4 + i])} << (8 * (bigEndian ? 3 - i : i));
		const std::string text = bytes.substr(at + 8, size);
		return text.substr(0, text.find('\0'));
	};
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "track.set", {{"track", setup.track}, {"name", "Lead vocals"}});
	run(client, "settings.set", {{"values", {{"audio.broadcastReference", "REF-0042"}}}});
	const bool aiff = GENERATE(false, true);
	run(client, "project.set", {{"recordFileType", aiff ? "aiff" : "wav"}, {"recordBitDepth", "int24"}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	const std::string path = pathOf(client, events[0]);
	CHECK(AudioFileReader::open(path)->info().frames > 0);
	CHECK(chunkText(path, aiff ? "NAME" : "ICMT", aiff) == "Lead vocals"); // the description, empty in the settings
	CHECK(chunkText(path, aiff ? "AUTH" : "IART", aiff) == "GNUbase");
	CHECK(chunkText(path, aiff ? "ANNO" : "ISRC", aiff) == "REF-0042");
}

TEST_CASE("a Broadcast Wave recording's time reference includes the pre-recorded input", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.preRecordSeconds"}, {"value", 0.05}}); // 2400 frames
	run(client, "project.set", {{"recordFileType", "broadcastWav"}, {"startTime", 3600.0}});
	run(client, "audio.render", {{"frames", 4800}}); // stopped
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1000}});
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("offset") == 2400);
	const auto reader = AudioFileReader::open(pathOf(client, events[0]));
	REQUIRE(reader->info().broadcast.has_value());
	CHECK(
		reader->info().broadcast.value_or(gnubase::engine::BroadcastInfo{}).timeReference == (3600ULL * 48000) - 2400);
}

TEST_CASE("a pre-record that reaches back before 0:00:00 gives a time reference of 0 (#580)", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.preRecordSeconds"}, {"value", 0.05}}); // 2400 frames
	run(client, "project.set", {{"recordFileType", "broadcastWav"}, {"startTime", 0.0}});
	run(client, "audio.render", {{"frames", 4800}}); // stopped
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1000}});
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("offset") == 2400);
	const auto reader = AudioFileReader::open(pathOf(client, events[0]));
	REQUIRE(reader->info().broadcast.has_value());
	CHECK(reader->info().broadcast.value_or(gnubase::engine::BroadcastInfo{}).timeReference == 0);
}

TEST_CASE("a long track name is cut between two UTF-8 characters for the description and the file name (#580)",
	"[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	// An ASCII character, 127 two-byte characters and a three-byte one: 258 bytes, so the file name's 200 would split
	// the 100th two-byte character and the description's 256 the three-byte one.
	std::string name = "a";
	for (int i = 0; i < 127; ++i)
		name += "\xc3\xa9";
	name += "\xe2\x82\xac";
	run(client, "track.set", {{"track", setup.track}, {"name", name}});
	run(client, "project.set", {{"recordFileType", "broadcastWav"}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	const std::string path = pathOf(client, events[0]);
	CHECK(std::filesystem::u8path(path).filename().u8string() == name.substr(0, 199) + ".wav");
	const auto reader = AudioFileReader::open(path);
	CHECK(reader->info().broadcast.value_or(gnubase::engine::BroadcastInfo{}).description == name.substr(0, 255));
}

TEST_CASE("a change of only the start time reaches the next Broadcast Wave recording (#581)", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "project.set", {{"recordFileType", "broadcastWav"}, {"startTime", 3600.0}});
	const auto record = [&](int64_t position)
	{
		run(client, "transport.locate", {{"position", position}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 640}});
		REQUIRE(setup.stop().is_object());
		std::string path;
		for (const Json& event : eventsOn(client, setup.track))
			if (event.at("position") == position)
				path = pathOf(client, event);
		REQUIRE(!path.empty());
		return AudioFileReader::open(path)->info().broadcast.value_or(gnubase::engine::BroadcastInfo{}).timeReference;
	};
	CHECK(record(0) == 3600ULL * 48000);
	run(client, "project.set", {{"startTime", 7200.0}});
	CHECK(record(48000) == 7201ULL * 48000);
	// 23:59:59 and 2 s into the project: past midnight, which the time reference doesn't wrap at.
	run(client, "project.set", {{"startTime", 86399.0}});
	CHECK(record(96000) == 86401ULL * 48000);
}

TEST_CASE("cycle recording makes a take per lap, all in one file", "[integration]")
{
	std::string mode = "keepHistory";
	SECTION("keep history keeps every lap")
	{
	}
	SECTION("replace keeps what the last lap recorded")
	{
		mode = "replace";
	}

	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	CHECK(run(client, "transport.set", {{"left", 500}, {"right", 2000}, {"cycle", true}, {"audioRecordMode", mode}})
			  .at("audioRecordMode") == mode);
	run(client, "transport.locate", {{"position", 500}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 3700}}); // two laps of 1500 frames and 700 of a third
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	const std::string path = pathOf(client, events.at(0));
	const std::vector<float> file = channelOf(path, 0);
	REQUIRE(file.size() == 3700);
	if (mode == "keepHistory")
	{
		REQUIRE(events.size() == 3);
		std::vector<int64_t> offsets;
		for (const Json& event : events)
		{
			CHECK(event.at("position") == 500);
			CHECK(pathOf(client, event) == path);
			offsets.push_back(event.at("offset").get<int64_t>());
		}
		std::sort(offsets.begin(), offsets.end());
		CHECK(offsets == std::vector<int64_t>{0, 1500, 3000});
	}
	else
	{
		// The third lap replaced the start of the second, which replaced the first.
		REQUIRE(events.size() == 2);
		CHECK(events[0].at("position") == 500);
		CHECK(events[0].at("offset") == 3000);
		CHECK(events[0].at("length") == 700);
		CHECK(events[1].at("position") == 1200);
		CHECK(events[1].at("offset") == 2200);
		CHECK(events[1].at("length") == 800);
	}
	// What the input recorded last at each position, which audio.captureInput keeps too.
	CHECK(slice(file, 3000, 700) == recorded(client, 0, 500, 700));
	CHECK(slice(file, 2200, 800) == recorded(client, 0, 1200, 800));
}

TEST_CASE("a four-lap cycle recording makes four takes on lanes of their own, the last one playing", "[integration]")
{
	const std::string mode = GENERATE("keepHistory", "cycleHistoryReplace");
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "transport.set", {{"left", 500}, {"right", 2000}, {"cycle", true}, {"audioRecordMode", mode}});
	run(client, "transport.locate", {{"position", 500}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 5800}}); // three laps of 1500 frames and 1300 of a fourth
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(added.at("events").size() == 4);

	std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 4);
	std::sort(events.begin(), events.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	for (size_t lap = 0; lap < 4; ++lap)
	{
		INFO("lap " << lap);
		CHECK(events[lap].at("lane") == lap);
		CHECK(events[lap].at("position") == 500);
		CHECK(events[lap].at("offset") == 1500 * static_cast<int64_t>(lap));
		CHECK(events[lap].at("length") == (lap < 3 ? 1500 : 1300));
	}
	// The last take was added last, so it plays where the takes overlap.
	CHECK(events[3].at("id") == added.at("events").at(3));
	// Its clip has a region per take (reference manual p. 226).
	const Json project = run(client, "project.get");
	for (const Json& clip : project.at("clips"))
		if (clip.at("id") == added.at("clips").at(0))
			CHECK(clip.at("regions").size() == 4);
	const Json info = run(client, "event.get", {{"events", Json::array({events[2].at("id")})}});
	CHECK(info.at("events").at(0).at("lane") == 2);
}

TEST_CASE("audio pre-record keeps the input from before recording started in the file", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.preRecordSeconds"}, {"value", 0.05}}); // 2400 frames
	run(client, "audio.render", {{"frames", 4800}});                                   // stopped
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1000}});
	REQUIRE(setup.stop().is_object());

	// The event starts where recording started; the pre-recorded input is before it in the file.
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == 0);
	CHECK(events[0].at("offset") == 2400);
	CHECK(events[0].at("length") == 1000);
	const std::vector<float> file = channelOf(pathOf(client, events[0]), 0);
	REQUIRE(file.size() == 3400);
	CHECK(slice(file, 2400, 1000) == recorded(client, 0, 0, 1000));
	CHECK(std::any_of(file.begin(), file.begin() + 2400, [](float sample) { return sample != 0.0f; }));
}

TEST_CASE("audio pre-record keeps processed input and output bus audio", "[integration]")
{
	const bool output = GENERATE(false, true);
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	ObjectId input = run(client, "project.get").at("channels")[0].at("input").get<ObjectId>();
	if (output)
	{
		input = idOf(run(client, "bus.add", {{"direction", "output"}}), "bus");
		const Json source = run(client, "track.add", {{"type", "audio"}});
		run(client, "channel.set", {{"channel", idOf(source, "channel")}, {"monitor", true}, {"output", input}});
		run(client, "channel.set", {{"channel", setup.channel}, {"output", 0}, {"input", input}});
	}
	run(client, "bus.set", {{"bus", input}, {"pre", {{"gain", -6.0}}}});
	run(client, "settings.set", {{"key", "audio.preRecordSeconds"}, {"value", 0.05}});
	run(client, "audio.render", {{"frames", 4800}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("offset") == 2400);
	const std::vector<float> file = channelOf(pathOf(client, events[0]), 0);
	REQUIRE(file.size() == 3400);
	float peak = 0.0F;
	for (const float sample : file)
		peak = std::max(peak, std::abs(sample));
	CHECK(std::abs(peak - static_cast<float>(0.5 * std::pow(10.0, -6.0 / 20.0))) < 0.00001F);
}

TEST_CASE("punch recording replaces only the punch range, after the pre-roll and before the post-roll", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const ObjectId media = idOf(run(client, "media.add", {{"path", writeRamp(setup.dir, 9600)}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	run(client, "audioEvent.add", {{"track", setup.track}, {"clip", clip}, {"position", 0}});
	run(client, "settings.set", {{"key", "audio.stopAfterPunchOut"}, {"value", true}});
	run(client, "transport.set",
		{{"left", 2400}, {"right", 4800}, {"punchIn", true}, {"punchOut", true}, {"preRoll", true},
			{"preRollAmount", 1200}, {"postRoll", true}, {"postRollAmount", 960}, {"audioRecordMode", "replace"}});
	run(client, "transport.locate", {{"position", 2400}});
	const Json started = run(client, "transport.record");
	CHECK(started.at("playing") == true);
	CHECK(started.at("recording") == false); // the pre-roll first
	CHECK(started.at("position") == 1200);
	run(client, "audio.render", {{"frames", 9600}});
	REQUIRE(waitForRecording(client).is_object()); // the punch out ended the recording
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("playing") == false); // stopped after the post-roll
	CHECK(transport.at("recording") == false);
	CHECK(transport.at("position") == 5760);

	// The take replaced the event between the locators and nothing else.
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 3);
	const auto span = [](const Json& event)
	{ return std::pair{event.at("position").get<int64_t>(), event.at("length").get<int64_t>()}; };
	CHECK(span(events[0]) == std::pair<int64_t, int64_t>{0, 2400});
	CHECK(span(events[1]) == std::pair<int64_t, int64_t>{2400, 2400});
	CHECK(span(events[2]) == std::pair<int64_t, int64_t>{4800, 4800});
	const std::vector<float> take = channelOf(pathOf(client, events[1]), 0);
	REQUIRE(take.size() == 2400);
	CHECK(take == recorded(client, 0, 2400, 2400));
}

TEST_CASE("switching off stop after punch out during the post-roll lets playback go on", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.stopAfterPunchOut"}, {"value", true}});
	run(client, "transport.set",
		{{"left", 640}, {"right", 1280}, {"punchIn", true}, {"punchOut", true}, {"postRoll", true},
			{"postRollAmount", 1280}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1920}}); // punched out at 1280, the stop waits at 2560
	REQUIRE(waitForRecording(client).is_object());
	run(client, "settings.set", {{"key", "audio.stopAfterPunchOut"}, {"value", false}});
	run(client, "audio.render", {{"frames", 1280}});
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("playing") == true);
	CHECK(transport.at("position") == 3200);
	run(client, "transport.stop");
}

TEST_CASE("only record-enabled audio tracks record, and nothing records without recording", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const ObjectId idle = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.record", {{"record", false}}); // punches out; playback goes on
	run(client, "audio.render", {{"frames", 640}});
	const Json added = waitForRecording(client);
	REQUIRE(added.is_object());
	run(client, "transport.stop");

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == 640);
	CHECK(events[0].at("length") == 640);
	CHECK(eventsOn(client, idle).empty());
	CHECK(std::filesystem::directory_iterator(setup.dir.path() / "Audio") != std::filesystem::directory_iterator());
}

TEST_CASE("audio tracks record into their record folders", "[integration]")
{
	// Set Record Folder (reference manual p. 343, #3373).
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const gnubase::test::TempDir drive;
	const Json second = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	const Json third = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	for (const Json& added : {second, third})
		run(client, "channel.set", {{"channel", idOf(added, "channel")}, {"recordEnable", true}});
	const std::vector<ObjectId> tracks{setup.track, idOf(second, "track"), idOf(third, "track")};
	for (const ObjectId track : tracks)
		run(client, "track.set", {{"track", track}, {"name", "Vocals"}});
	const auto folder = [&](ObjectId track, const std::filesystem::path& path)
	{
		return run(client, "track.set", {{"track", track}, {"recordFolder", path.u8string()}})
			.at("track")
			.at("recordFolder")
			.get<std::string>();
	};
	// Inside the project's folder it is relative to that, outside it stays as it is.
	CHECK(folder(tracks[1], setup.dir.path() / "Audio" / "Speech") == "Audio/Speech");
	CHECK(folder(tracks[1], "Audio/Speech/../Speech") == "Audio/Speech");
	CHECK(std::filesystem::u8path(folder(tracks[2], drive.path() / "Takes")) == drive.path() / "Takes");
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	CHECK(!client.call("track.set", {{"track", idOf(midi, "track")}, {"recordFolder", "Audio"}}).ok());
	const auto record = [&](std::vector<std::string>* failures = nullptr)
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 640}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 640}});
		const Json added = waitFor(client, "recording.added", failures);
		REQUIRE(added.is_object());
		std::vector<std::filesystem::path> files;
		for (const ObjectId track : tracks)
			for (const Json& event : eventsOn(client, track))
				if (const Json& ids = added.at("events");
					std::find(ids.begin(), ids.end(), event.at("id")) != ids.end())
					files.push_back(std::filesystem::u8path(pathOf(client, event)));
		return files;
	};
	using Files = std::vector<std::filesystem::path>;
	const std::filesystem::path project = setup.dir.path() / "Audio";
	CHECK(record() ==
		Files{project / "Vocals.wav", project / "Speech" / "Vocals.wav", drive.path() / "Takes" / "Vocals.wav"});

	SECTION("saved with the project, the folder inside goes with it")
	{
		const gnubase::test::TempDir moved;
		run(client, "project.save", {{"path", (moved.path() / "take.dawproject").u8string()}});
		run(client, "project.load", {{"path", (moved.path() / "take.dawproject").u8string()}});
		const Files files = record();
		CHECK(files[1].parent_path() == moved.path() / "Audio" / "Speech");
		CHECK(files[2].parent_path() == drive.path() / "Takes");
		folder(tracks[1], "");
		CHECK(record()[1].parent_path() == moved.path() / "Audio");
	}
	SECTION("another system's folder isn't taken for one in the project's")
	{
		const bool windows = gnubase::files::currentOs() == gnubase::files::Os::Windows;
		const std::vector<std::string> foreign = windows
			? std::vector<std::string>{"/mnt/takes", "D:Takes", "\\Takes"}
			: std::vector<std::string>{"D:\\Takes", "D:Takes", R"(\\server\share)"};
		for (const std::string& path : foreign)
			CHECK(!client.call("track.set", {{"track", tracks[0]}, {"recordFolder", path}}).ok());
		const gnubase::test::TempDir moved;
		const std::string file = (moved.path() / "take.dawproject").u8string();
		run(client, "project.save", {{"path", file}});
		std::map<std::string, std::string> entries = gnubase::test::readZip(file);
		Json extension = Json::parse(entries.at("gnubase.json"));
		size_t changed = 0;
		for (Json& track : extension.at("project").at("tracks"))
			if (track.contains("recordFolder"))
				track["recordFolder"] = foreign.at(changed++);
		REQUIRE(changed == foreign.size());
		entries["gnubase.json"] = extension.dump();
		gnubase::test::writeZip(file, entries);
		run(client, "project.load", {{"path", file}});
		std::vector<std::string> failures;
		for (const std::filesystem::path& recorded : record(&failures))
			CHECK(recorded.parent_path() == moved.path() / "Audio");
		CHECK(failures.empty());
	}
	SECTION("a folder that can't be made doesn't cost the take")
	{
		std::ofstream(drive.path() / "file") << "not a folder";
		folder(tracks[1], drive.path() / "file");
		std::vector<std::string> failures;
		CHECK(record(&failures) ==
			Files{project / "Vocals-2.wav", project / "Vocals-3.wav", drive.path() / "Takes" / "Vocals-2.wav"});
		REQUIRE(failures.size() == 1);
		CHECK_THAT(failures[0],
			Catch::Matchers::ContainsSubstring("can't create the record folder") &&
				Catch::Matchers::ContainsSubstring("into the project's"));
	}
}

TEST_CASE("tracks of the same name record into files of their own, next to the ones in the folder", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const Json other = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", other.at("channel").at("id")}, {"recordEnable", true}});
	const std::vector<ObjectId> tracks{setup.track, idOf(other, "track")};
	for (const ObjectId track : tracks)
		run(client, "track.set", {{"track", track}, {"name", "Vocals"}});
	const std::filesystem::path audio = setup.dir.path() / "Audio";
	std::filesystem::create_directories(audio);
	std::ofstream(audio / "VOCALS.wav") << "there"; // differs only in case: taken on every file system
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(setup.stop().is_object());

	std::set<std::string> names;
	for (const ObjectId track : tracks)
		for (const Json& event : eventsOn(client, track))
			names.insert(std::filesystem::u8path(pathOf(client, event)).filename().u8string());
	CHECK(names == std::set<std::string>{"Vocals-2.wav", "Vocals-3.wav"});
	CHECK(gnubase::test::readText(audio / "VOCALS.wav") == "there");
}

TEST_CASE(
	"a track named after a Windows device records into a file of its own name with _ added (#531)", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const auto name = GENERATE(as<std::string>{}, "con", "Nul .mix", "COM1", "lpt9.take", "Console");
	run(client, "track.set", {{"track", setup.track}, {"name", name}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	const std::string file = std::filesystem::u8path(pathOf(client, events[0])).filename().u8string();
	if (name == "Console")
		CHECK(file == "Console.wav");
	else if (name == "Nul .mix")
		CHECK(file == "Nul _.mix.wav");
	else
		CHECK(
			file == name.substr(0, name.find('.')) + "_" + name.substr(std::min(name.find('.'), name.size())) + ".wav");
}

TEST_CASE("a recording isn't added to a project opened while it was recorded", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const auto before = run(client, "project.revision").at("project").get<uint64_t>();
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});

	// The new project has an armed audio track too, which may well have the old track's id.
	run(client, "project.new");
	CHECK(run(client, "project.revision").at("project").get<uint64_t>() != before);
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	const Json failed = waitFor(client, "recording.failed");
	REQUIRE(failed.is_object());
	CHECK_THAT(failed.at("reason").get<std::string>(), ContainsSubstring("another project"));
	CHECK(run(client, "project.get").at("audioEvents").empty());
	CHECK(run(client, "history.get").at("steps").back().at("action") != "Record");
}

TEST_CASE("a locked track records nothing, and its Lock refuses a recording's start", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const Json other = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", other.at("channel").at("id")}, {"recordEnable", true}});
	run(client, "track.set", {{"track", setup.track}, {"name", "Vox"}, {"lock", true}});
	for (const Json& parameters : {Json::object(), Json{{"setting", "record"}}})
	{
		CHECK_THAT(reject(client, parameters.empty() ? "transport.record" : "transport.toggle", parameters),
			ContainsSubstring("Vox is locked"));
		CHECK(run(client, "transport.get").at("playing") == false);
	}

	// Without record enable it doesn't hold up the others.
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	CHECK(setup.stop().at("events").size() == 1);
	CHECK(eventsOn(client, idOf(other, "track")).size() == 1);

	// Automatic punch in records on the others only.
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", true}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.set",
		{{"lockPunchToLocators", false}, {"punchInPosition", 640}, {"punchOutPosition", 6400}, {"punchIn", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 1280}});
	CHECK(setup.stop().at("events").size() == 1);
	CHECK(eventsOn(client, setup.track).empty());
	run(client, "transport.set", {{"punchIn", false}});

	// Locked while it records: its take isn't added, which is announced, and the other's is.
	run(client, "track.set", {{"track", setup.track}, {"lock", false}});
	run(client, "transport.locate", {{"position", 48000}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	run(client, "track.set", {{"track", setup.track}, {"lock", true}});
	// Re-Record is refused before it throws the running recording away.
	run(client, "transport.set", {{"recordMode", "reRecord"}});
	CHECK_THAT(reject(client, "transport.record"), ContainsSubstring("Vox is locked"));
	CHECK(run(client, "transport.get").at("recording") == true);
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	std::vector<std::string> failures;
	const Json added = waitFor(client, "recording.added", &failures);
	REQUIRE(added.is_object());
	CHECK(added.at("events").size() == 1);
	REQUIRE(failures.size() == 1);
	CHECK_THAT(failures[0], ContainsSubstring("Vox is locked"));
	CHECK(eventsOn(client, setup.track).empty());
}

TEST_CASE("the takes of a track removed while recording are skipped, the others still land", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const Json other = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", other.at("channel").at("id")}, {"recordEnable", true}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	run(client, "track.remove", {{"track", idOf(other, "track")}});
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	std::vector<std::string> failures;
	const Json added = waitFor(client, "recording.added", &failures);
	REQUIRE(added.is_object());
	REQUIRE(failures.size() == 1);
	CHECK_THAT(failures[0], ContainsSubstring("removed"));

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == 0);
	CHECK(events[0].at("length") == 1280);
	CHECK(added.at("events") == Json::array({events[0].at("id")}));
}

TEST_CASE("recording.add applies the audio record modes to the events a take overlaps", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	const std::string file = writeRamp(dir, 2000);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
	const ObjectId media = idOf(run(client, "media.add", {{"path", file}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	const ObjectId existing = idOf(
		run(client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 1000}}), "event");
	const auto add = [&](const std::string& mode, const Json& takes)
	{
		return run(client, "recording.add",
			{{"mode", mode}, {"tracks", Json::array({{{"track", track}, {"path", file}, {"takes", takes}}})}});
	};
	// [position, length] of the track's events, by position.
	const auto spans = [&]
	{
		std::vector<std::pair<int64_t, int64_t>> result;
		for (const Json& event : eventsOn(client, track))
			result.emplace_back(event.at("position").get<int64_t>(), event.at("length").get<int64_t>());
		return result;
	};
	const Json one = Json::array({{{"position", 400}, {"offset", 0}, {"length", 200}}});
	const Json two = Json::array(
		{{{"position", 400}, {"offset", 0}, {"length", 200}}, {{"position", 500}, {"offset", 200}, {"length", 200}}});
	using Spans = std::vector<std::pair<int64_t, int64_t>>;

	SECTION("keep history keeps what was there")
	{
		const Json result = add("keepHistory", one);
		CHECK(spans() == Spans{{0, 1000}, {400, 200}});
		CHECK(result.at("events").size() == 1);
		CHECK(result.at("media").size() == 1);
	}
	SECTION("replace cuts out what a take overlaps")
	{
		add("replace", one);
		CHECK(spans() == Spans{{0, 400}, {400, 200}, {600, 400}});
	}
	SECTION("cycle history + replace keeps every take and replaces what was there")
	{
		add("cycleHistoryReplace", two);
		CHECK(spans() == Spans{{0, 400}, {400, 200}, {500, 200}, {700, 300}});
	}
	SECTION("cycle history + replace cuts out only what each take overlaps")
	{
		add("cycleHistoryReplace",
			Json::array({{{"position", 100}, {"offset", 0}, {"length", 100}},
				{{"position", 700}, {"offset", 100}, {"length", 100}}}));
		CHECK(spans() == Spans{{0, 100}, {100, 100}, {200, 500}, {700, 100}, {800, 200}});
	}
	SECTION("a track's files, as a split recording sends them, are one recording that keeps every take")
	{
		const Json result = run(client, "recording.add",
			{{"mode", "cycleHistoryReplace"}, {"cycle", true},
				{"tracks",
					Json::array({{{"track", track}, {"path", file}, {"takes", Json::array({two[0]})}},
						{{"track", track}, {"path", file}, {"takes", Json::array({two[1]})}}})}});
		CHECK(result.at("events").size() == 2);
		CHECK(spans() == Spans{{0, 400}, {400, 200}, {500, 200}, {700, 300}});
		std::vector<std::pair<int64_t, int64_t>> lanes; // [position, lane]: the laps stack across the files
		for (const Json& event : eventsOn(client, track))
			lanes.emplace_back(event.at("position").get<int64_t>(), event.at("lane").get<int64_t>());
		std::sort(lanes.begin(), lanes.end());
		CHECK(lanes == std::vector<std::pair<int64_t, int64_t>>{{0, 0}, {400, 0}, {500, 1}, {700, 0}});
	}
	SECTION("a lap that the split cuts stays on one lane, and the regions follow the laps across the files (#2102)")
	{
		// Three laps over [0, 1000), the first file full after 1500 frames: the second lap goes on in the next file.
		const std::string mode = GENERATE("keepHistory", "cycleHistoryReplace");
		const Json result = run(client, "recording.add",
			{{"mode", mode}, {"cycle", true},
				{"tracks",
					Json::array({{{"track", track}, {"path", file},
									 {"takes",
										 Json::array({{{"position", 0}, {"offset", 0}, {"length", 1000}},
											 {{"position", 0}, {"offset", 1000}, {"length", 500}}})}},
						{{"track", track}, {"path", file},
							{"takes",
								Json::array({{{"position", 500}, {"offset", 0}, {"length", 500}, {"continues", true}},
									{{"position", 0}, {"offset", 500}, {"length", 1000}}})}}})}});
		std::vector<std::pair<int64_t, int64_t>> lanes; // [offset, lane] of the takes' events
		for (const Json& event : eventsOn(client, track))
			if (event.at("id") != existing)
				lanes.emplace_back(event.at("offset").get<int64_t>(), event.at("lane").get<int64_t>());
		std::sort(lanes.begin(), lanes.end());
		const int64_t first = mode == "keepHistory" ? 1 : 0; // after the existing event's lane, or in its place
		// Offsets 0 and 1000 are the first file's, 0 and 500 the second's: lap 1, lap 2 in both files, lap 3.
		CHECK(lanes ==
			std::vector<std::pair<int64_t, int64_t>>{{0, first}, {0, first + 1}, {500, first + 2}, {1000, first + 1}});
		std::vector<std::vector<std::string>> names; // the regions' names per clip
		const Json project = run(client, "project.get");
		for (const Json& id : result.at("clips"))
			for (const Json& each : project.at("clips"))
				if (each.at("id") == id)
				{
					names.emplace_back();
					for (const Json& region : each.at("regions"))
						names.back().push_back(region.at("name").get<std::string>());
				}
		CHECK(names == std::vector<std::vector<std::string>>{{"Take 1", "Take 2"}, {"Take 2", "Take 3"}});
	}
	SECTION("replace keeps only the last take where takes overlap")
	{
		add("replace", two);
		CHECK(spans() == Spans{{0, 400}, {400, 100}, {500, 200}, {700, 300}});
	}
	SECTION("the takes of a cycle recording go onto lanes after those of the events where they lie")
	{
		// [position, lane] of the track's events, by position and lane.
		const auto lanes = [&]
		{
			std::vector<std::pair<int64_t, int64_t>> result;
			for (const Json& event : eventsOn(client, track))
				result.emplace_back(event.at("position").get<int64_t>(), event.at("lane").get<int64_t>());
			std::sort(result.begin(), result.end());
			return result;
		};
		using Lanes = std::vector<std::pair<int64_t, int64_t>>;
		const std::string mode = GENERATE("keepHistory", "cycleHistoryReplace", "replace");
		add(mode, two);
		if (mode == "keepHistory")
			CHECK(lanes() == Lanes{{0, 0}, {400, 1}, {500, 2}});
		else if (mode == "cycleHistoryReplace") // what they overlapped is gone
			CHECK(lanes() == Lanes{{0, 0}, {400, 0}, {500, 1}, {700, 0}});
		else // only the last take stays where they overlap: no lanes
			CHECK(lanes() == Lanes{{0, 0}, {400, 0}, {500, 0}, {700, 0}});
		run(client, "history.undo");
		CHECK(lanes() == Lanes{{0, 0}});
	}
	SECTION("the lanes of the events in an audio part are the part's: the takes go after the part's lane")
	{
		run(client, "event.toPart", {{"events", {existing}}});
		run(client, "event.set", {{"events", {existing}}, {"lane", 2}}); // a lane in the part (audio part editor)
		add("keepHistory", two);
		std::vector<std::pair<int64_t, int64_t>> lanes;
		for (const Json& event : eventsOn(client, track))
			lanes.emplace_back(event.at("position").get<int64_t>(), event.at("lane").get<int64_t>());
		std::sort(lanes.begin(), lanes.end());
		CHECK(lanes == std::vector<std::pair<int64_t, int64_t>>{{0, 2}, {400, 1}, {500, 2}});
	}
	SECTION("a recording of one take stays on the first lane")
	{
		add("keepHistory", one);
		for (const Json& event : eventsOn(client, track))
			CHECK(event.at("lane") == 0);
	}
	SECTION("only takes that overlap another take go onto lanes of their own")
	{
		// The third take, after a locate during recording, overlaps no other take: it stays on the first lane.
		add("keepHistory",
			Json::array({{{"position", 400}, {"offset", 0}, {"length", 200}},
				{{"position", 500}, {"offset", 200}, {"length", 200}},
				{{"position", 1500}, {"offset", 400}, {"length", 100}}}));
		std::vector<std::pair<int64_t, int64_t>> lanes;
		for (const Json& event : eventsOn(client, track))
			lanes.emplace_back(event.at("position").get<int64_t>(), event.at("lane").get<int64_t>());
		std::sort(lanes.begin(), lanes.end());
		CHECK(lanes == std::vector<std::pair<int64_t, int64_t>>{{0, 0}, {400, 1}, {500, 2}, {1500, 0}});
	}
	SECTION("the takes' lanes stop at the last lane event.set can set")
	{
		run(client, "event.set", {{"events", {existing}}, {"lane", 999}});
		add("keepHistory",
			Json::array({{{"position", 400}, {"offset", 0}, {"length", 200}},
				{{"position", 400}, {"offset", 200}, {"length", 200}},
				{{"position", 400}, {"offset", 400}, {"length", 200}}}));
		for (const Json& event : eventsOn(client, track))
			if (event.at("id") != existing)
				CHECK(event.at("lane") == 1000);
	}
	SECTION("a cycle recording makes a region of each take on its clip")
	{
		const bool cycle = GENERATE(false, true);
		const Json added = run(client, "recording.add",
			{{"cycle", cycle}, {"tracks", Json::array({{{"track", track}, {"path", file}, {"takes", two}}})}});
		Json regions = Json::array();
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("clips"))
			if (each.at("id") == added.at("clips").at(0))
				regions = each.at("regions");
		if (!cycle) // a linear recording's takes, after a locate, are no laps
		{
			CHECK(regions.empty());
		}
		else
		{
			REQUIRE(regions.size() == 2);
			CHECK(regions[0].at("name") == "Take 1");
			CHECK(regions[0].at("start") == 0);
			CHECK(regions[0].at("end") == 200);
			CHECK(regions[1].at("name") == "Take 2");
			CHECK(regions[1].at("start") == 200);
			CHECK(regions[1].at("end") == 400);
		}
	}
	SECTION("a locked event stays")
	{
		run(client, "event.set", {{"events", {existing}}, {"lock", true}});
		add("replace", one);
		CHECK(spans() == Spans{{0, 1000}, {400, 200}});
	}
	SECTION("refusals")
	{
		CHECK_THAT(
			reject(client, "recording.add",
				{{"mode", "merge"}, {"tracks", Json::array({{{"track", track}, {"path", file}, {"takes", one}}})}}),
			ContainsSubstring("mode"));
		const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
		CHECK_THAT(reject(client, "recording.add",
					   {{"tracks", Json::array({{{"track", midi}, {"path", file}, {"takes", one}}})}}),
			ContainsSubstring("audio track"));
		CHECK_THAT(reject(client, "recording.add",
					   {{"tracks",
						   Json::array({{{"track", track}, {"path", file},
							   {"takes", Json::array({{{"position", 0}, {"offset", 1900}, {"length", 200}}})}}})}}),
			ContainsSubstring("file"));
		CHECK(spans() == Spans{{0, 1000}});
	}
}

TEST_CASE("the audio record mode is a transport setting", "[integration]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "transport.get").at("audioRecordMode") == "keepHistory");
	CHECK(run(client, "transport.set", {{"audioRecordMode", "cycleHistoryReplace"}}).at("audioRecordMode") ==
		"cycleHistoryReplace");
	CHECK_THAT(reject(client, "transport.set", {{"audioRecordMode", "merge"}}), ContainsSubstring("audioRecordMode"));
	CHECK(run(client, "transport.get").at("audioRecordMode") == "cycleHistoryReplace");
}

TEST_CASE("Recorder::setup doesn't wait for the disk thread, which reports a recording under its lock", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::mutex mutex;
	std::condition_variable changed;
	bool finishing = false;
	bool setUp = false;
	bool sawSetUp = false;
	{
		// The disk thread holds its lock while it reports the recording: it waits there for setup to come back.
		engine::Recorder recorder(
			[&](const std::string& name, const Json&)
			{
				if (name != "recording.finished")
					return;
				std::unique_lock lock(mutex);
				finishing = true;
				changed.notify_all();
				sawSetUp = changed.wait_for(lock, 5s, [&] { return setUp; });
			});
		recorder.prepare(1, g_blockFrames);
		recorder.setup(recordInto(dir.path()));

		// A recorded block, then one that isn't: the recording ends.
		engine::PlayedPositions played(size_t{4} * g_blockFrames);
		processBlock(recorder, played, 0, true);
		processBlock(recorder, played, 1, false);
		{
			std::unique_lock lock(mutex);
			REQUIRE(changed.wait_for(lock, 5s, [&] { return finishing; }));
		}
		recorder.setup({});
		{
			const std::scoped_lock lock(mutex);
			setUp = true;
		}
		changed.notify_all();
	}
	CHECK(sawSetUp);
}

TEST_CASE("a track whose own record folder takes no file records into the project's", "[unit]")
{
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	const std::filesystem::path own = dir.path() / "own";
	const std::filesystem::path project = dir.path() / "project";
	std::mutex mutex;
	std::vector<std::string> failures;
	std::vector<std::filesystem::path> paths;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				const std::scoped_lock lock(mutex);
				if (name == "recording.failed")
					failures.push_back(data.at("reason").get<std::string>());
				else if (name == "recording.finished")
					for (const Json& track : data.at("tracks"))
						paths.push_back(std::filesystem::u8path(track.at("path").get<std::string>()));
			},
			[&own](const std::string& path, const engine::WriteOptions& options)
			{
				if (std::filesystem::u8path(path).parent_path() == own)
					throw std::runtime_error("the disk is full");
				return engine::AudioFileWriter::create(path, options);
			});
		recorder.prepare(1, g_blockFrames);
		engine::RecordSetup setup = recordInto(project);
		setup.tracks[0].folder = own;
		recorder.setup(setup);
		engine::PlayedPositions played(size_t{4} * g_blockFrames);
		processBlock(recorder, played, 0, true);
		processBlock(recorder, played, 1, false);
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (recorder.busy() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		REQUIRE(!recorder.busy());
	}
	CHECK(paths == std::vector<std::filesystem::path>{project / "Audio.wav"});
	REQUIRE(failures.size() == 1);
	CHECK_THAT(failures[0],
		ContainsSubstring("the disk is full") && ContainsSubstring("records into the project's record folder"));
	CHECK(std::filesystem::is_empty(own)); // also not the file that was made to keep the name
}

TEST_CASE("a retrospective buffer keeps 4 MiB of SysEx, the latest", "[unit]")
{
	// #3373
	namespace engine = gnubase::engine;
	engine::Recorder recorder([](const std::string&, const Json&) {});
	recorder.prepare(1, g_blockFrames);
	engine::RecordSetup setup;
	setup.retrospective = 1000;
	recorder.setup(setup);
	engine::PlayedPositions played(size_t{4} * g_blockFrames);
	constexpr size_t limit = size_t{4} << 20U;
	constexpr size_t kept = limit / engine::g_maxSysex;
	std::vector<uint8_t> bytes(engine::g_maxSysex);
	for (size_t i = 0; i < kept + 3; ++i)
	{
		bytes[1] = static_cast<uint8_t>(i); // which one it is
		const auto device = std::make_shared<engine::MidiSequencer>();
		engine::graph::ProcessEvent event;
		event.type = engine::graph::ProcessEvent::Type::SysEx;
		event.data = bytes.data();
		event.size = static_cast<uint32_t>(bytes.size());
		device->input().add(event);
		processBlock(recorder, played, i, false, {{2, device}});
		const std::vector<engine::RetrospectiveEvent> events = recorder.retrospective(2); // empties the chunks too
		REQUIRE(events.size() == std::min(i + 1, kept));
		CHECK(events.front().sysex.at(1) == i + 1 - events.size());
		CHECK(events.back().sysex.at(1) == i);
	}
}

TEST_CASE("a recording the audio thread started keeps its setup when the next one comes first", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	const std::filesystem::path first = dir.path() / "first";
	const std::filesystem::path second = dir.path() / "second";
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<std::filesystem::path> paths;
	bool released = false;
	{
		// The disk thread waits in the report of the first recording while the audio thread starts the second one
		// and the next setup comes.
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				if (name != "recording.finished")
					return;
				std::unique_lock lock(mutex);
				for (const Json& track : data.at("tracks"))
					paths.push_back(std::filesystem::u8path(track.at("path").get<std::string>()));
				changed.notify_all();
				changed.wait_for(lock, 5s, [&] { return released; });
			});
		recorder.prepare(1, g_blockFrames);
		recorder.setup(recordInto(first));
		engine::PlayedPositions played(size_t{8} * g_blockFrames);
		processBlock(recorder, played, 0, true);
		processBlock(recorder, played, 1, false);
		{
			std::unique_lock lock(mutex);
			REQUIRE(changed.wait_for(lock, 5s, [&] { return !paths.empty(); }));
		}
		processBlock(recorder, played, 2, true);
		recorder.setup(recordInto(second));
		processBlock(recorder, played, 3, false);
		{
			std::unique_lock lock(mutex);
			released = true;
			changed.notify_all();
			REQUIRE(changed.wait_for(lock, 5s, [&] { return paths.size() == 2; }));
		}
	}
	for (const std::filesystem::path& path : paths)
		CHECK(path.parent_path() == first);
	CHECK(!std::filesystem::exists(second));
}

TEST_CASE("a cycle recording thrown away after its MIDI ended leaves the next one no cycle (#2893)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<Json> finished;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				if (name != "recording.finished")
					return;
				const std::scoped_lock lock(mutex);
				finished.push_back(data);
				changed.notify_all();
			});
		recorder.prepare(1, g_blockFrames);
		engine::RecordSetup cycle = recordInto(dir.path());
		cycle.midiTracks = {{2, 2, false, {}}};
		cycle.cycleLeft = 0;
		cycle.cycleRight = int64_t{2} * g_blockFrames;
		recorder.setup(cycle);
		engine::PlayedPositions played(size_t{8} * g_blockFrames);
		const auto keys = std::make_shared<engine::MidiSequencer>();
		engine::graph::ProcessEvent note;
		note.key = 60;
		note.velocity = 30000;
		keys->input().add(note);
		processBlock(recorder, played, 0, true, {{2, keys}});
		processBlock(recorder, played, 1, true);
		processBlock(recorder, played, 2, true, {}, 0); // the second lap
		engine::RecordSetup disarmed = cycle;
		disarmed.midiTracks.clear();
		recorder.setup(disarmed);
		processBlock(recorder, played, 3, true, {}, g_blockFrames); // the MIDI recording ends
		engine::RecordSetup next = recordInto(dir.path());
		next.midiTracks = cycle.midiTracks;
		recorder.setup(next);
		processBlock(recorder, played, 4, true, {{2, keys}}, 1000, 1); // Re-Record
		processBlock(recorder, played, 5, false, {}, 1000 + g_blockFrames, 1);
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, 5s, [&] { return finished.size() == 2; }));
	}
	CHECK(finished[0].value("discarded", false));
	CHECK(finished[0].at("cycle") == true);
	CHECK(!finished[1].contains("discarded"));
	CHECK(finished[1].at("tracks").size() == 2);
	CHECK(finished[1].at("cycle") == false);
}

TEST_CASE("the retrospective buffer doesn't wait while the disk thread creates a recording's files", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	// A file where the record folder should be: the disk thread reports the failure while it creates the files, and
	// waits there for the retrospective buffer to answer.
	const std::filesystem::path notAFolder = dir.path() / "file";
	std::ofstream(notAFolder) << "not a folder";
	std::mutex mutex;
	std::condition_variable changed;
	bool failing = false;
	bool answered = false;
	bool sawAnswer = false;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json&)
			{
				if (name != "recording.failed")
					return;
				std::unique_lock lock(mutex);
				if (failing)
					return;
				failing = true;
				changed.notify_all();
				sawAnswer = changed.wait_for(lock, 5s, [&] { return answered; });
			});
		recorder.prepare(1, g_blockFrames);
		recorder.setup(recordInto(notAFolder));
		engine::PlayedPositions played(size_t{4} * g_blockFrames);
		processBlock(recorder, played, 0, true);
		{
			std::unique_lock lock(mutex);
			REQUIRE(changed.wait_for(lock, 5s, [&] { return failing; }));
		}
		CHECK(recorder.retrospective(1).empty());
		recorder.clearRetrospective(0);
		{
			const std::scoped_lock lock(mutex);
			answered = true;
		}
		changed.notify_all();
	}
	CHECK(sawAnswer);
}

TEST_CASE("the retrospective buffer leaves a recording's start to the disk thread", "[unit]")
{
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	// A file where the record folder should be: the thread that starts a recording reports the failure.
	const std::filesystem::path notAFolder = dir.path() / "file";
	std::ofstream(notAFolder) << "not a folder";
	const std::thread::id commandThread = std::this_thread::get_id();
	std::atomic<bool> startedOnCommandThread{false};
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json&)
			{
				if (name == "recording.failed" && std::this_thread::get_id() == commandThread)
					startedOnCommandThread = true;
			});
		recorder.prepare(1, g_blockFrames);
		recorder.setup(recordInto(notAFolder));
		// The command comes right after the chunk that starts a recording, well within the disk thread's poll.
		engine::PlayedPositions played(size_t{64} * g_blockFrames);
		for (uint64_t index = 0; index < 32; index += 2)
		{
			processBlock(recorder, played, index, true);
			if (index % 4 == 0)
				CHECK(recorder.retrospective(1).empty());
			else
				recorder.clearRetrospective(0);
			processBlock(recorder, played, index + 1, false);
		}
	}
	CHECK_FALSE(startedOnCommandThread);
}

namespace
{
	// What a Recorder announces. Its disk thread waits in the first recording.finished until release(), as on a disk
	// that doesn't keep up, while the test hands it input.
	class SlowDisk
	{
	public:
		gnubase::engine::Recorder::Notify notify()
		{
			return [this](const std::string& name, const Json& data)
			{
				std::unique_lock lock(m_mutex);
				if (name == "recording.finished")
					m_finished.push_back(data);
				else if (name == "recording.inputLost")
					m_lost.push_back(data);
				m_changed.notify_all();
				if (name == "recording.finished" && m_finished.size() == 1)
					m_changed.wait_for(lock, std::chrono::seconds(30), [this] { return m_released; });
			};
		}
		void release()
		{
			const std::scoped_lock lock(m_mutex);
			m_released = true;
			m_changed.notify_all();
		}
		// The recordings that finished, once there are count.
		std::vector<Json> finished(size_t count) { return wait(m_finished, count); }
		// The recording.inputLost events, once there are count.
		std::vector<Json> lost(size_t count) { return wait(m_lost, count); }

	private:
		std::vector<Json> wait(const std::vector<Json>& events, size_t count)
		{
			std::unique_lock lock(m_mutex);
			REQUIRE(m_changed.wait_for(lock, std::chrono::seconds(20), [&] { return events.size() >= count; }));
			return events;
		}

		std::mutex m_mutex;
		std::condition_variable m_changed;
		std::vector<Json> m_finished;
		std::vector<Json> m_lost;
		bool m_released = false;
	};
}

TEST_CASE("a recording that lost input, as the disk didn't keep up, says how much (#641, #3288)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	SlowDisk disk;
	engine::Recorder recorder(disk.notify());
	recorder.prepare(1, g_blockFrames);
	engine::RecordSetup setup = recordInto(dir.path());
	setup.midiTracks = {{2, 2, false, {}}};
	recorder.setup(setup);
	engine::PlayedPositions played(size_t{4} * g_blockFrames);
	const auto keys = std::make_shared<engine::MidiSequencer>();
	const engine::MidiTap::Sequencers sequencers = {{2, keys}};
	processBlock(recorder, played, 0, true);
	processBlock(recorder, played, 1, false);
	disk.finished(1);

	// Input that isn't recorded is no loss of a recording's, however much there is.
	uint64_t index = 2;
	for (; index < 2 + 1100; ++index)
		processBlock(recorder, played, index, false);
	CHECK(recorder.dropped() == 0);
	keys->input().add({});
	keys->input().add({});
	constexpr uint64_t blocks = 300;
	for (; index < 2 + 1100 + blocks; ++index)
		processBlock(recorder, played, index, true, sequencers);
	CHECK(recorder.dropped() == blocks * g_blockFrames); // the pool's chunks hold the input before
	CHECK(recorder.droppedMidi() == uint64_t{2} * (blocks - 256));
	disk.release();
	REQUIRE(recorder.waitForChunks(20s));
	processBlock(recorder, played, index++, true);
	processBlock(recorder, played, index++, false);
	disk.finished(2);
	const Json lost = disk.lost(1).front();
	CHECK(lost.at("frames") == blocks * g_blockFrames);
	CHECK(lost.at("seconds") == static_cast<double>(blocks * g_blockFrames) / setup.format.sampleRate);
	CHECK(lost.at("midiEvents") == uint64_t{2} * (blocks - 256));

	// The next recording lost nothing.
	REQUIRE(recorder.waitForChunks(20s));
	processBlock(recorder, played, index++, true);
	processBlock(recorder, played, index++, false);
	disk.finished(3);
	recorder.prepare(1, g_blockFrames);
	CHECK(disk.lost(1).size() == 1);
}

TEST_CASE("a MIDI recording whose end finds no free MIDI chunk ends all the same, where it ended (#3288)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	SlowDisk disk;
	engine::Recorder recorder(disk.notify());
	recorder.prepare(1, g_blockFrames);
	recorder.setup(recordInto(dir.path()));
	engine::PlayedPositions played(size_t{4} * g_blockFrames);
	processBlock(recorder, played, 0, true);
	processBlock(recorder, played, 1, false);
	disk.finished(1);

	engine::RecordSetup setup = recordInto(dir.path());
	setup.tracks.clear();
	setup.midiTracks = {{2, 2, false, {}}};
	recorder.setup(setup);
	const auto keys = std::make_shared<engine::MidiSequencer>();
	engine::graph::ProcessEvent note;
	note.key = 60;
	note.velocity = 30000;
	keys->input().add(note);
	constexpr uint64_t blocks = 256; // as many as there are chunks
	uint64_t index = 2;
	for (; index < 2 + blocks; ++index)
		processBlock(recorder, played, index, true, {{2, keys}});
	for (; index < 2 + blocks + 8; ++index)
		processBlock(recorder, played, index, false);
	disk.release();
	REQUIRE(recorder.waitForChunks(20s));
	processBlock(recorder, played, index++, false);
	const Json tracks = disk.finished(2).back().at("tracks");
	REQUIRE(tracks.size() == 1);
	REQUIRE(tracks[0].at("takes").size() == 1);
	CHECK(tracks[0].at("takes")[0].at("position") == 2 * g_blockFrames);
	CHECK(tracks[0].at("takes")[0].at("length") == blocks * g_blockFrames);
}

TEST_CASE("Re-Record without a free MIDI chunk loses no audio if only MIDI tracks record (#3288)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	SlowDisk disk;
	engine::Recorder recorder(disk.notify());
	recorder.prepare(1, g_blockFrames);
	recorder.setup(recordInto(dir.path()));
	engine::PlayedPositions played(size_t{4} * g_blockFrames);
	processBlock(recorder, played, 0, true);
	processBlock(recorder, played, 1, false);
	disk.finished(1);

	engine::RecordSetup setup = recordInto(dir.path());
	setup.tracks.clear();
	setup.midiTracks = {{2, 2, false, {}}};
	recorder.setup(setup);
	const auto keys = std::make_shared<engine::MidiSequencer>();
	keys->input().add({});
	uint64_t index = 2;
	for (; index < 2 + 256; ++index) // as many as there are chunks
		processBlock(recorder, played, index, true, {{2, keys}});
	processBlock(recorder, played, index++, true, {{2, keys}}, 0, 1);
	CHECK(recorder.dropped() == 0);
	disk.release();
	REQUIRE(recorder.waitForChunks(20s));
}

TEST_CASE("recording.finish ends the recording and returns with its takes in the project (#3289)", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const auto recording = [&client] { return run(client, "transport.get").at("recording").get<bool>(); };

	SECTION("without one it changes nothing")
	{
		run(client, "transport.play");
		CHECK(run(client, "recording.finish").at("finished") == true);
		CHECK(run(client, "transport.get").at("playing") == true);
	}
	SECTION("while a device runs, with the input still on its way")
	{
		run(client, "audio.start");
		run(client, "transport.record");
		SECTION("that still records")
		{
		}
		SECTION("that was stopped just before")
		{
			while (run(client, "recording.get").at("tracks").empty())
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			run(client, "transport.stop");
		}
		while (recording() && run(client, "recording.get").at("tracks").empty())
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		CHECK(run(client, "recording.finish").at("finished") == true);
		CHECK(!recording());
		CHECK(eventsOn(client, setup.track).size() == 1);
	}
	SECTION("while a device runs, with only a MIDI track record-enabled")
	{
		run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
		const Json added = run(client, "track.add", {{"type", "midi"}});
		run(client, "channel.set", {{"channel", idOf(added, "channel")}, {"recordEnable", true}});
		run(client, "audio.start");
		run(client, "transport.record");
		run(client, "midi.inject",
			{{"channel", idOf(added, "channel")}, {"messages", {{{"position", 0}, {"bytes", {0x90, 60, 100}}}}}});
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (run(client, "recording.get").at("tracks").empty())
		{
			REQUIRE(std::chrono::steady_clock::now() < deadline);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		// The take is there from the recording's start on, the note from the next block: a stop before it leaves an
		// empty take, which makes no part.
		const auto position = [&client] { return run(client, "audio.get").at("position").get<int64_t>(); };
		const int64_t injected = position();
		while (position() < injected + 128)
		{
			REQUIRE(std::chrono::steady_clock::now() < deadline);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		CHECK(run(client, "recording.finish").at("finished") == true);
		CHECK(!recording());
		const Json parts = run(client, "project.get").at("midiParts");
		REQUIRE(parts.size() == 1);
		CHECK(parts[0].at("track") == idOf(added, "track"));
		CHECK(parts[0].at("notes").size() == 1);
	}
	SECTION("while the device stands, with what came in")
	{
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 640}});
		CHECK(run(client, "recording.finish").at("finished") == true);
		const std::vector<Json> events = eventsOn(client, setup.track);
		REQUIRE(events.size() == 1);
		CHECK(events[0].at("length") == 640);
		// What renders afterwards belongs to no recording, and the next one works.
		run(client, "audio.render", {{"frames", 640}});
		run(client, "recording.finish");
		CHECK(eventsOn(client, setup.track).size() == 1);
		run(client, "transport.locate", {{"position", 4800}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 640}});
		run(client, "recording.finish");
		CHECK(eventsOn(client, setup.track).size() == 2);
	}
	SECTION("a locked one only when confirmed")
	{
		run(client, "transport.set", {{"lockRecord", true}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 640}});
		CHECK_THAT(reject(client, "recording.finish"), ContainsSubstring("recording is locked"));
		CHECK(recording());
		CHECK(run(client, "recording.finish", {{"confirmed", true}}).at("finished") == true);
		CHECK(!recording());
		CHECK(eventsOn(client, setup.track).size() == 1);
	}
}

TEST_CASE("audio pre-record keeps only the armed tracks' input channels (#531)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::mutex mutex;
	std::condition_variable changed;
	std::string path;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				if (name != "recording.finished")
					return;
				const std::scoped_lock lock(mutex);
				path = data.at("tracks").at(0).at("path").get<std::string>();
				changed.notify_all();
			});
		// Four input channels, each frame of channel c c + 1 and the block's index tenths; the track records the third.
		recorder.prepare(4, g_blockFrames);
		engine::RecordSetup setup = recordInto(dir.path());
		setup.tracks = {{1, "Audio", {2}}};
		setup.preRecordFrames = int64_t{2} * g_blockFrames;
		recorder.setup(setup);
		engine::PlayedPositions played(size_t{8} * g_blockFrames);
		const auto block = [&](uint64_t index, bool recording)
		{
			std::vector<std::vector<float>> input(4);
			std::vector<const float*> inputs;
			for (size_t c = 0; c < input.size(); ++c)
			{
				input[c].assign(g_blockFrames, static_cast<float>(c + 1) + (static_cast<float>(index) / 10.0f));
				inputs.push_back(input[c].data());
			}
			const gnubase::audio::MidiBuffer midiIn;
			gnubase::audio::MidiBuffer midiOut;
			const engine::MidiTap::Sequencers sequencers;
			const uint64_t position = index * g_blockFrames;
			const engine::graph::TransportSegment segment{0, g_blockFrames, static_cast<int64_t>(position), recording};
			engine::graph::TransportBlock transport;
			transport.playing = true;
			transport.segments = &segment;
			transport.segmentCount = 1;
			transport.recording = recording;
			played.add(position, g_blockFrames, transport);
			recorder.process({inputs.data(), nullptr, g_blockFrames, position, 0, midiIn, midiOut}, played, 0,
				sequencers, engine::graph::EventBuffer());
		};
		for (uint64_t index = 0; index < 3; ++index)
			block(index, false);
		block(3, true);
		block(4, false);
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, 5s, [&] { return !path.empty(); }));
	}
	// The last two blocks before recording started, then the recorded one, all of the third channel.
	const std::vector<float> file = channelOf(path, 0);
	REQUIRE(file.size() == 3 * g_blockFrames);
	for (size_t f = 0; f < file.size(); ++f)
	{
		const size_t block = (f / g_blockFrames) + 1;
		REQUIRE(file[f] == 3.0f + (static_cast<float>(block) / 10.0f));
	}
}

TEST_CASE("a pre-record history that can't be allocated fails the pre-record, not the recording (#531)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<std::string> failures;
	bool finished = false;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				const std::scoped_lock lock(mutex);
				if (name == "recording.failed")
					failures.push_back(data.at("reason").get<std::string>());
				finished = finished || name == "recording.finished";
				changed.notify_all();
			});
		recorder.prepare(1, g_blockFrames);
		engine::RecordSetup setup = recordInto(dir.path());
		setup.preRecordFrames = int64_t{1} << 62; // more than a vector holds
		recorder.setup(setup);
		engine::PlayedPositions played(size_t{4} * g_blockFrames);
		processBlock(recorder, played, 0, false);
		processBlock(recorder, played, 1, true);
		processBlock(recorder, played, 2, false);
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, 5s, [&] { return finished; }));
	}
	REQUIRE(failures.size() == 1);
	CHECK_THAT(failures[0], ContainsSubstring("pre-record"));
}

TEST_CASE("a recording without a folder it can record into fails once and writes no file (#611)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::filesystem::path folder;
	SECTION("none, as without a settings or a temporary folder")
	{
	}
	SECTION("a file where the folder would be")
	{
		folder = dir.path() / "file";
		std::ofstream(folder) << "not a folder";
	}
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<std::string> failures;
	bool finished = false;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				const std::scoped_lock lock(mutex);
				if (name == "recording.failed")
					failures.push_back(data.at("reason").get<std::string>());
				finished = finished || name == "recording.finished";
				changed.notify_all();
			});
		recorder.prepare(1, g_blockFrames);
		recorder.setup(recordInto(folder));
		engine::PlayedPositions played(size_t{4} * g_blockFrames);
		processBlock(recorder, played, 0, true);
		processBlock(recorder, played, 1, false);
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, 5s, [&] { return !failures.empty(); }));
	} // the disk thread has ended
	REQUIRE(failures.size() == 1);
	CHECK_THAT(failures[0], ContainsSubstring("folder"));
	CHECK(!finished);
	CHECK(!std::filesystem::exists("Audio.wav")); // not in the working folder either
}

TEST_CASE(
	"an offline render that waits for the recorder's chunks loses none while the disk thread is slow (#531)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<std::string> paths;
	{
		// The disk thread takes a while to report the first recording, as on a slow disk.
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				if (name != "recording.finished")
					return;
				std::unique_lock lock(mutex);
				paths.push_back(data.at("tracks").at(0).at("path").get<std::string>());
				changed.notify_all();
				if (paths.size() == 1)
				{
					lock.unlock();
					std::this_thread::sleep_for(300ms);
				}
			});
		recorder.prepare(1, g_blockFrames);
		recorder.setup(recordInto(dir.path()));
		engine::PlayedPositions played(size_t{4} * g_blockFrames);
		processBlock(recorder, played, 0, true);
		processBlock(recorder, played, 1, false);
		{
			std::unique_lock lock(mutex);
			REQUIRE(changed.wait_for(lock, 5s, [&] { return paths.size() == 1; }));
		}
		// Twice the chunks the pool holds (65536 frames), each block after the wait an offline render makes.
		constexpr uint64_t blocks = 2048;
		for (uint64_t index = 2; index < 2 + blocks; ++index)
		{
			REQUIRE(recorder.waitForChunks(5s));
			processBlock(recorder, played, index, true);
		}
		processBlock(recorder, played, 2 + blocks, false);
		CHECK(recorder.dropped() == 0);
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, 5s, [&] { return paths.size() == 2; }));
		CHECK(channelOf(paths[1], 0).size() == blocks * g_blockFrames);
	}
}

TEST_CASE("the first save of a project copies its recordings into the project's media folder (#611)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	run(client, "channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitForRecording(client).is_object());
	const std::vector<Json> events = eventsOn(client, idOf(added, "track"));
	REQUIRE(events.size() == 1);
	const std::filesystem::path recording = std::filesystem::u8path(pathOf(client, events[0]));
	CHECK(recording.parent_path() == dir.path() / "settings" / "Recordings");

	SECTION("once, also when it is saved again meanwhile")
	{
		gnubase::test::HeldJob held(engine, "project.save");
		const Json saved = run(client, "project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}});
		REQUIRE(saved.at("job").is_object());
		REQUIRE(held.waitUntilHeld());
		CHECK(run(client, "project.save").at("job").is_null()); // the copies run already
		REQUIRE(held.release());
		REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
		const std::filesystem::path audio = dir.path() / "Audio";
		CHECK(pathOf(client, events[0]) == (audio / recording.filename()).u8string());
		CHECK(channelOf(pathOf(client, events[0]), 0) == channelOf(recording.u8string(), 0));
		CHECK(!std::filesystem::exists(audio / (recording.stem().u8string() + "-2.wav")));
	}

	SECTION("but not into a project folder inside the recordings folder")
	{
		const std::filesystem::path inside = recording.parent_path() / "Song.dawproject";
		CHECK(run(client, "project.save", {{"path", inside.u8string()}}).at("job").is_null());
		CHECK(pathOf(client, events[0]) == recording.u8string());
	}
}

TEST_CASE("a recording of an unsaved project stays in Recordings when it closes without saving (#611)", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path recordings = dir.path() / "settings" / "Recordings";
	std::filesystem::path recording;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
		Client client(engine);
		run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
		const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
		run(client, "channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 640}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 640}});
		REQUIRE(waitForRecording(client).is_object());
		const std::vector<Json> events = eventsOn(client, idOf(added, "track"));
		REQUIRE(events.size() == 1);
		recording = std::filesystem::u8path(pathOf(client, events[0]));
		CHECK(recording.parent_path() == recordings);
		CHECK(std::filesystem::exists(recording));

		// Closing the unsaved project deletes nothing.
		run(client, "project.new");
		CHECK(std::filesystem::exists(recording));
	}
	CHECK(std::filesystem::exists(recording));
	CHECK(!channelOf(recording.u8string(), 0).empty());
}

TEST_CASE("a recording that adds nothing leaves the project unmodified (#546)", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	const auto modified = [&client] { return run(client, "project.revision").at("modified").get<bool>(); };
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	SECTION("another project was opened")
	{
		run(client, "project.new");
	}
	SECTION("every recorded track was removed")
	{
		run(client, "track.remove", {{"track", setup.track}});
		run(client, "project.save");
	}
	REQUIRE(!modified());
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitFor(client, "recording.failed").is_object()); // recording.add runs on the command thread
	CHECK(!modified());
}

namespace
{
	// Writes the first 100 frames, or limit, then fails: as a full disk, or as AIFF and WAV without RF64 at 4 GB.
	template <typename Error> class Full final : public gnubase::engine::AudioFileWriter
	{
	public:
		explicit Full(std::unique_ptr<gnubase::engine::AudioFileWriter> writer, size_t limit = 100)
			: m_writer(std::move(writer)), m_limit(limit)
		{
		}
		void write(const float* buffer, size_t frames) override
		{
			if (m_frames + frames > m_limit)
				throw Error("the file is full");
			m_writer->write(buffer, frames);
			m_frames += frames;
		}
		void close() override { m_writer->close(); }

	private:
		std::unique_ptr<gnubase::engine::AudioFileWriter> m_writer;
		size_t m_limit;
		size_t m_frames = 0;
	};
}

TEST_CASE("a file that a write fails for ends its take there and still lands (#580)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<std::string> failures;
	Json finished;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				const std::scoped_lock lock(mutex);
				if (name == "recording.failed")
					failures.push_back(data.at("reason").get<std::string>());
				else if (name == "recording.finished") // not the recording.changed before it
					finished = data;
				changed.notify_all();
			},
			[](const std::string& path, const engine::WriteOptions& options)
			{
				std::unique_ptr<engine::AudioFileWriter> writer = engine::AudioFileWriter::create(path, options);
				if (path.find("Full") != std::string::npos)
					writer = std::make_unique<Full<engine::AudioFileError>>(std::move(writer));
				return writer;
			});
		recorder.prepare(1, g_blockFrames);
		engine::RecordSetup setup = recordInto(dir.path());
		setup.tracks = {{1, "Full", {0}}, {2, "Audio", {0}}};
		recorder.setup(setup);
		engine::PlayedPositions played(size_t{8} * g_blockFrames);
		for (uint64_t index = 0; index < 4; ++index)
			processBlock(recorder, played, index, true);
		processBlock(recorder, played, 4, false);
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, 5s, [&] { return finished.is_object(); }));
	}
	REQUIRE(failures.size() == 1);
	CHECK_THAT(failures[0], ContainsSubstring("the file is full"));
	const Json& tracks = finished.at("tracks");
	REQUIRE(tracks.size() == 2);
	for (const Json& track : tracks)
	{
		const bool full = track.at("track") == 1;
		INFO("track " << track.at("track"));
		const Json& takes = track.at("takes");
		REQUIRE(takes.size() == 1);
		CHECK(takes[0].at("position") == 0);
		CHECK(takes[0].at("length") == (full ? 1 : 4) * g_blockFrames); // the block that didn't fit isn't in it
		CHECK(channelOf(track.at("path").get<std::string>(), 0).size() == (full ? 1 : 4) * g_blockFrames);
	}
}

TEST_CASE("a full file, as a Wave file without RF64 or an AIFF file at 4 GB, goes on in a new file (#580)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<std::string> failures;
	Json finished;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				const std::scoped_lock lock(mutex);
				if (name == "recording.failed")
					failures.push_back(data.at("reason").get<std::string>());
				else if (name == "recording.finished") // not the recording.changed before it
					finished = data;
				changed.notify_all();
			},
			[](const std::string& path, const engine::WriteOptions& options)
			{ return std::make_unique<Full<engine::AudioFileFull>>(engine::AudioFileWriter::create(path, options)); });
		recorder.prepare(1, g_blockFrames);
		engine::RecordSetup setup = recordInto(dir.path());
		setup.format.broadcast = engine::BroadcastInfo{};
		setup.format.broadcast->timeReference = 1000;
		recorder.setup(setup);
		engine::PlayedPositions played(size_t{8} * g_blockFrames);
		for (uint64_t index = 0; index < 3; ++index)
			processBlock(recorder, played, index, true);
		processBlock(recorder, played, 3, false);
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, 5s, [&] { return finished.is_object(); }));
	}
	CHECK(failures.empty());
	// Each file takes one block: the take goes on in the next file, at the next position, and says so (#2102). The
	// Broadcast Wave time reference counts on from the file before (#2096).
	const Json& tracks = finished.at("tracks");
	REQUIRE(tracks.size() == 3);
	const char* const names[] = {"Audio.wav", "Audio-2.wav", "Audio-3.wav"};
	for (size_t i = 0; i < tracks.size(); ++i)
	{
		INFO("file " << i);
		const Json& track = tracks[i];
		CHECK(track.at("track") == 1);
		const std::string path = track.at("path").get<std::string>();
		CHECK(std::filesystem::u8path(path).filename().u8string() == names[i]);
		Json take = {{"position", i * g_blockFrames}, {"offset", 0}, {"length", g_blockFrames}};
		if (i > 0)
			take["continues"] = true;
		CHECK(track.at("takes") == Json::array({take}));
		CHECK(channelOf(path, 0).size() == g_blockFrames);
		CHECK(engine::AudioFileReader::open(path)->info().broadcast.value_or(engine::BroadcastInfo{}).timeReference ==
			1000 + (i * g_blockFrames));
	}
}

TEST_CASE("a next file that can't be written is removed, and the full one still lands (#2096)", "[unit]")
{
	using namespace std::chrono_literals;
	namespace engine = gnubase::engine;
	const gnubase::test::TempDir dir;
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<std::string> failures;
	Json finished;
	{
		engine::Recorder recorder(
			[&](const std::string& name, const Json& data)
			{
				const std::scoped_lock lock(mutex);
				if (name == "recording.failed")
					failures.push_back(data.at("reason").get<std::string>());
				else if (name == "recording.finished") // not the recording.changed before it
					finished = data;
				changed.notify_all();
			},
			[](const std::string& path, const engine::WriteOptions& options)
			{
				std::unique_ptr<engine::AudioFileWriter> writer = engine::AudioFileWriter::create(path, options);
				// The next file has its header, but its first write fails, as on a full disk.
				if (path.find("Audio-2") != std::string::npos)
					return std::unique_ptr<engine::AudioFileWriter>(
						std::make_unique<Full<engine::AudioFileError>>(std::move(writer), 0));
				return std::unique_ptr<engine::AudioFileWriter>(
					std::make_unique<Full<engine::AudioFileFull>>(std::move(writer)));
			});
		recorder.prepare(1, g_blockFrames);
		recorder.setup(recordInto(dir.path()));
		engine::PlayedPositions played(size_t{8} * g_blockFrames);
		for (uint64_t index = 0; index < 3; ++index)
			processBlock(recorder, played, index, true);
		processBlock(recorder, played, 3, false);
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, 5s, [&] { return finished.is_object(); }));
	}
	REQUIRE(failures.size() == 1);
	CHECK_THAT(failures[0], ContainsSubstring("in a new file"));
	const Json& tracks = finished.at("tracks");
	REQUIRE(tracks.size() == 1);
	CHECK(tracks[0].at("takes") == Json::array({{{"position", 0}, {"offset", 0}, {"length", g_blockFrames}}}));
	// Not CHECK_FALSE: Catch2's ContinueOnFailure | FalseTest trips clang-analyzer's EnumCastOutOfRange check
	CHECK(!std::filesystem::exists(dir.path() / "Audio-2.wav"));
}

TEST_CASE("unlocked punch points inside the cycle keep one recording with a take per lap", "[integration]")
{
	// Reference manual p. 337: recording stops at the punch out position and resumes at the punch in position.
	const std::string mode = GENERATE("keepHistory", "cycleHistoryReplace");
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "transport.set",
		{{"left", 500}, {"right", 2500}, {"cycle", true}, {"audioRecordMode", mode}, {"lockPunchToLocators", false},
			{"punchInPosition", 1000}, {"punchOutPosition", 2000}, {"punchIn", true}, {"punchOut", true}});
	run(client, "transport.locate", {{"position", 500}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 7000}}); // three laps and half of a fourth punch range
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(added.at("clips").size() == 1);

	std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 4);
	std::sort(events.begin(), events.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	for (size_t lap = 0; lap < 4; ++lap)
	{
		INFO("lap " << lap);
		CHECK(events[lap].at("lane") == lap);
		CHECK(events[lap].at("position") == 1000);
		CHECK(events[lap].at("offset") == 1000 * static_cast<int64_t>(lap));
		CHECK(events[lap].at("length") == (lap < 3 ? 1000 : 500));
	}
	// The capture holds the last lap over the ones before: the fourth's first half, the third's second.
	const std::vector<float> file = channelOf(pathOf(client, events[0]), 0);
	REQUIRE(file.size() == 3500);
	CHECK(slice(file, 3000, 500) == recorded(client, 0, 1000, 500));
	CHECK(slice(file, 2500, 500) == recorded(client, 0, 1500, 500));
}

TEST_CASE("punching out by hand between a cycle's punch points ends the recording", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "transport.set",
		{{"left", 500}, {"right", 2500}, {"cycle", true}, {"lockPunchToLocators", false}, {"punchInPosition", 1000},
			{"punchOutPosition", 2000}, {"punchIn", true}, {"punchOut", true}});
	run(client, "transport.locate", {{"position", 500}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1700}}); // punched out at frame 1500
	run(client, "transport.record", {{"record", false}});
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitForRecording(client).is_object()); // without a stop
	CHECK(eventsOn(client, setup.track).size() == 1);
}

TEST_CASE("a punch in again takes the audio pre-record as the first one did", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.preRecordSeconds"}, {"value", 0.005}}); // 240 frames
	run(client, "transport.set",
		{{"left", 500}, {"right", 2500}, {"cycle", true}, {"lockPunchToLocators", false}, {"punchInPosition", 1000},
			{"punchOutPosition", 2000}, {"punchIn", true}, {"punchOut", true}});
	run(client, "transport.locate", {{"position", 500}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 3200}}); // into the second punch range
	REQUIRE(setup.stop().is_object());

	std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 2);
	std::sort(events.begin(), events.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	CHECK(events[0].at("offset") == 240);
	CHECK(events[1].at("offset") == 240 + 1000 + 240);
	CHECK(events[1].at("length") == 700);
	// Before the second take's offset, the input from just before the second punch in.
	const std::vector<float> file = channelOf(pathOf(client, events[0]), 0);
	REQUIRE(file.size() == 2180);
	CHECK(slice(file, 1240, 240) == recorded(client, 0, 760, 240));
	CHECK(slice(file, 1480, 700) == recorded(client, 0, 1000, 700));
}

TEST_CASE("a locate past the right locator after a cycle's punch out ends the recording", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "transport.set",
		{{"left", 500}, {"right", 2500}, {"cycle", true}, {"lockPunchToLocators", false}, {"punchInPosition", 1000},
			{"punchOutPosition", 2000}, {"punchIn", true}, {"punchOut", true}});
	run(client, "transport.locate", {{"position", 500}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1700}}); // punched out at frame 1500
	run(client, "transport.locate", {{"position", 3000}});
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitForRecording(client).is_object()); // without a stop
	CHECK(eventsOn(client, setup.track).size() == 1);
}

TEST_CASE("a cycle lap from the right locator counts with punch points inside the cycle", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "transport.set",
		{{"left", 500}, {"right", 2500}, {"cycle", true}, {"lockPunchToLocators", false}, {"punchInPosition", 1000},
			{"punchOutPosition", 2000}, {"punchIn", true}, {"punchOut", true}});
	run(client, "transport.locate", {{"position", 2200}}); // after the punch out position
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1900}}); // to the right locator and on to the punch out
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(eventsOn(client, setup.track).size() == 2);
	// In cycle mode the clip has a region per take.
	const Json project = run(client, "project.get");
	for (const Json& clip : project.at("clips"))
		if (clip.at("id") == added.at("clips").at(0))
			CHECK(clip.at("regions").size() == 2);
}

namespace
{
	// Unplugs the dummy device, or plugs it in again, and waits until the engine has lost it, or has it back.
	void plug(Setup& setup, bool connected)
	{
		Client watcher(setup.engine);
		run(setup.client, "audio.simulateDeviceLoss", {{"connected", connected}});
		REQUIRE(gnubase::test::waitForEvent(watcher, "audio.changed",
			[connected](const Json& data) { return data.at("lost").is_null() == connected; }));
	}

	bool recording(Client& client)
	{
		const Json transport = run(client, "transport.get");
		return transport.at("recording").get<bool>() || transport.at("recordWaiting").get<bool>() ||
			transport.at("countingIn").get<bool>();
	}
}

TEST_CASE("Re-Record throws the recording away and starts it again from where it started (#2893)", "[integration]")
{
	const std::string lead = GENERATE(as<std::string>(), "none", "pre-roll", "count-in", "punched in", "twice");
	INFO("lead: " << lead);
	Setup setup({{"blockSize", 64}, {"captureSeconds", 4}, {"inputLatency", 100}, {"outputLatency", 157},
		{"input", sineInput()}});
	Client& client = setup.client;
	const Json keys = run(client, "track.add", {{"type", "instrument"}});
	run(client, "channel.set", {{"channel", idOf(keys, "channel")}, {"recordEnable", true}});
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	constexpr int64_t start = 96000; // the second bar
	int64_t before = 0;              // frames before the recording goes on again
	if (lead == "pre-roll")
	{
		before = 500;
		run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", before}});
	}
	if (lead == "count-in")
	{
		before = 96000;
		run(client, "metronome.set", {{"countIn", {{"enabled", true}, {"bars", 1}}}});
	}
	run(client, "transport.set", {{"recordMode", "reRecord"}});
	const auto steps = run(client, "history.get").at("steps").size();
	const auto toggle = [&] { return run(client, "transport.toggle", {{"setting", "record"}}); };
	const auto play = [&](int pitch, int64_t frames)
	{
		const auto from = run(client, "audio.get").at("position").get<int64_t>() + before;
		run(client, "midi.inject",
			{{"channel", idOf(keys, "channel")},
				{"messages",
					{{{"position", from + 300}, {"bytes", {0x90, pitch, 100}}},
						{{"position", from + 700}, {"bytes", {0x80, pitch, 0}}}}}});
		run(client, "audio.render", {{"frames", before + frames}});
	};
	run(client, "transport.locate", {{"position", lead == "punched in" ? start - 640 : start}});
	if (lead == "punched in")
	{
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 640}});
	}
	toggle();
	if (lead != "twice")
		play(60, 3200);

	CHECK(toggle().at("playing") == true);
	play(62, 1600);
	CHECK(run(client, "transport.get").at("position") == start + 1600);
	if (lead != "twice")
	{
		const Json discarded = waitFor(client, "recording.discarded");
		REQUIRE(discarded.is_object());
		CHECK(discarded.at("media").size() == 1);
		CHECK(discarded.at("events").empty());
		CHECK(run(client, "history.get").at("steps").size() == steps);
	}
	REQUIRE(setup.stop().is_object());

	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == start);
	CHECK(events[0].at("length") == 1600);
	CHECK(channelOf(pathOf(client, events[0]), 0) == recorded(client, 0, start, 1600));
	const Json project = run(client, "project.get");
	REQUIRE(project.at("midiParts").size() == 1);
	REQUIRE(project.at("midiParts").at(0).at("notes").size() == 1);
	CHECK(project.at("midiParts").at(0).at("notes").at(0).at("pitch") == 62);

	// The file of the first pass stays in the pool, also after an undo, which has one step for the recording.
	const size_t kept = lead == "twice" ? 0 : 1;
	CHECK(project.at("media").size() == kept + 1);
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	run(client, "history.undo");
	CHECK(eventsOn(client, setup.track).empty());
	CHECK(run(client, "project.get").at("midiParts").empty());
	CHECK(run(client, "project.get").at("media").size() == kept);
}

TEST_CASE("Record goes on punching out, and Re-Record asks Lock Record first (#2893)", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "transport.toggle", {{"setting", "record"}});
	run(client, "audio.render", {{"frames", 1600}});
	const Json state = run(client, "transport.toggle", {{"setting", "record"}});
	CHECK(state.at("recordMode") == "punchInOut");
	CHECK(state.at("recording") == false);
	CHECK(state.at("playing") == true);
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitForRecording(client).is_object());

	run(client, "transport.set", {{"recordMode", "reRecord"}, {"lockRecord", true}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 1600}});
	CHECK_THAT(reject(client, "transport.record"), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "transport.toggle", {{"setting", "record"}}), ContainsSubstring("locked"));
	run(client, "transport.record", {{"confirmed", true}});
	run(client, "audio.render", {{"frames", 1600}});
	CHECK(waitFor(client, "recording.discarded").is_object());
	// Punching out stays possible with record false.
	CHECK(run(client, "transport.record", {{"record", false}, {"confirmed", true}}).at("recording") == false);
	run(client, "audio.render", {{"frames", 640}});
	CHECK(waitForRecording(client).is_object());
	CHECK(eventsOn(client, setup.track).size() == 2);
}

TEST_CASE("a recording from stop starts at the cursor, the left locator or the selection (#2893)", "[integration]")
{
	Setup setup({{"blockSize", 64}, {"input", sineInput()}});
	Client& client = setup.client;
	const Json keys = run(client, "track.add", {{"type", "instrument"}});
	run(client, "channel.set", {{"channel", idOf(keys, "channel")}, {"recordEnable", true}});
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "transport.set", {{"left", 48000}, {"right", 96000}});
	// Records 1600 frames after the frames before it, a pre-roll or a count-in, and returns where the audio event and
	// the MIDI part start, in samples. With locate, the cursor goes there a little later.
	const auto recordedAt = [&](int64_t before = 0, std::optional<int64_t> locate = std::nullopt)
	{
		run(client, "transport.locate", {{"position", 2400}});
		run(client, "transport.record");
		if (locate)
		{
			run(client, "audio.render", {{"frames", 640}});
			CHECK(run(client, "transport.get").at("countingIn") == true);
			run(client, "transport.locate", {{"position", *locate}});
		}
		run(client, "midi.inject",
			{{"channel", idOf(keys, "channel")},
				{"messages",
					Json::array({{{"position", run(client, "audio.get").at("position").get<int64_t>() + before + 100},
						{"bytes", {0x90, 60, 100}}}})}});
		run(client, "audio.render", {{"frames", before + 1600}});
		REQUIRE(setup.stop().is_object());
		const Json event = eventsOn(client, setup.track).at(0);
		const Json project = run(client, "project.get");
		CHECK(event.at("length") == 1600);
		// 1720320 ticks are a beat of 24000 samples at 120 BPM.
		const auto part = project.at("midiParts").at(0).at("position").get<int64_t>() * 24000 / 1720320;
		run(client, "history.undo");
		return std::pair{event.at("position").get<int64_t>(), part};
	};
	const auto both = [](int64_t position) { return std::pair{position, position}; };
	CHECK(run(client, "transport.get").at("recordStart") == "cursor");
	CHECK(recordedAt() == both(2400));

	run(client, "transport.set", {{"recordStart", "leftLocator"}});
	CHECK(recordedAt() == both(48000));
	run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4800}});
	CHECK(recordedAt(4800) == both(48000));
	run(client, "transport.set", {{"preRoll", false}});
	// A count-in of a bar plays before it; a locate while it counts in moves the start.
	run(client, "metronome.set", {{"countIn", {{"enabled", true}, {"bars", 1}}}});
	CHECK(recordedAt(96000) == both(48000));
	CHECK(recordedAt(96000, 12000) == both(12000));
	run(client, "metronome.set", {{"countIn", {{"enabled", false}}}});
	run(client, "transport.set", {{"punchIn", true}, {"lockPunchToLocators", false}});
	run(client, "transport.set", {{"punchInPosition", 72000}});
	CHECK(recordedAt() == both(72000));
	run(client, "transport.set", {{"punchIn", false}});

	run(client, "transport.set", {{"recordStart", "selection"}});
	CHECK_THAT(reject(client, "transport.record"), ContainsSubstring("selection"));
	run(client, "transport.setSelection", {{"start", 24000}, {"end", 30000}, {"tracks", Json::array()}});
	CHECK(recordedAt() == both(24000));
	// Playback still starts where the start mode says.
	run(client, "transport.locate", {{"position", 2400}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 640}});
	CHECK(run(client, "transport.get").at("position") == 3040);
	CHECK_THAT(reject(client, "transport.set", {{"recordStart", "end"}}), ContainsSubstring("recordStart"));
	CHECK_THAT(reject(client, "transport.set", {{"recordMode", "again"}}), ContainsSubstring("recordMode"));
}

TEST_CASE("losing the audio device ends the recording, with a fallback device and without one (#2952)", "[integration]")
{
	const std::string fallback = GENERATE("none", "default", "dummy");
	INFO("fallback " << fallback);
	Setup setup({{"blockSize", 64}, {"captureSeconds", 1}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.fallbackDevice"}, {"value", fallback}});
	// Replace would cut the take up to the loss if a second one went over it, and the cycle comes back to the punch in.
	run(client, "transport.set",
		{{"left", 0}, {"right", 9600}, {"cycle", true}, {"punchIn", true}, {"audioRecordMode", "replace"}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 2400}});
	run(client, "audio.reset"); // the driver asked for it, and the device opens again: recording goes on
	CHECK(recording(client));
	run(client, "audio.render", {{"frames", 2400}});
	REQUIRE(gnubase::test::waitForEvent(client, "recording.added")); // the take up to the reset

	Client observer(setup.engine);
	plug(setup, false);
	REQUIRE(gnubase::test::waitForEvent(client, "recording.added")); // the take up to the loss
	const Json changed = gnubase::test::waitForEvent(observer, "transport.changed").value_or(Json());
	REQUIRE(changed.is_object());
	CHECK(changed.at("recording") == false);
	CHECK(changed.at("playing") == true);
	CHECK(!recording(client));
	const std::vector<Json> events = eventsOn(client, setup.track);
	REQUIRE(events.size() == 2);
	CHECK(events[1].at("position") == 2400);
	CHECK(events[1].at("length") == 2400);

	// Playback goes on, on the fallback, and then on the device once it is back, over the punch in: nothing records.
	if (fallback != "none")
	{
		run(client, "audio.render", {{"frames", 9600}});
		CHECK(run(client, "transport.get").at("position") == 4800);
		CHECK(!recording(client));
	}
	plug(setup, true);
	run(client, "audio.render", {{"frames", 9600}});
	CHECK(run(client, "transport.get").at("position") == 4800);
	CHECK(!recording(client));
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	CHECK(run(client, "recording.get").at("tracks").empty());
	CHECK(eventsOn(client, setup.track) == events);

	// The next recording is the user's, and records as ever.
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	CHECK(recording(client));
	CHECK(setup.stop().is_object());
}

TEST_CASE("losing the audio device while counting in ends the count-in and the recording (#2952)", "[integration]")
{
	const std::string fallback = GENERATE("none", "dummy");
	INFO("fallback " << fallback);
	Setup setup({{"blockSize", 64}, {"input", sineInput()}});
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.fallbackDevice"}, {"value", fallback}});
	run(client, "metronome.set", {{"countIn", {{"enabled", true}, {"bars", 1}}}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(run(client, "transport.get").at("countingIn") == true);

	Client observer(setup.engine);
	plug(setup, false);
	const Json changed = gnubase::test::waitForEvent(observer, "transport.changed").value_or(Json());
	REQUIRE(changed.is_object());
	CHECK(changed.at("playing") == false);
	CHECK(changed.at("countingIn") == false);
	plug(setup, true);
	run(client, "audio.render", {{"frames", 96000 + 640}}); // past where the count-in would have ended
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("playing") == false);
	CHECK(transport.at("position") == 0);
	CHECK(!recording(client));
	CHECK(eventsOn(client, setup.track).empty());
}
