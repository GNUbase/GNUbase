// SPDX-License-Identifier: GPL-3.0-or-later
// External instruments (#1867, docs/features/external-hardware.md): an instrument track plays hardware through the
// audio device's return ports and a MIDI device's output port, with delay compensation, delay and return gain.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "platform/audio/device.h"
#include "platform/midi/dummyport.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using gnubase::test::ticks;
using gnubase::test::waitForInstrument;
using gnubase::test::waitForPlugin;

namespace
{
	constexpr int64_t g_roundTrip = 256; // the loopback's: inputLatency 100 + outputLatency 156
	constexpr int64_t g_ramp = 1000;     // frames of the event that the tracks play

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
		INFO(command << " returned " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	float ramp(int64_t frame)
	{
		return frame >= 0 && frame < g_ramp ? static_cast<float>(frame + 1) / 65536.0f : 0.0f;
	}

	// Four outputs and inputs with the dummy device's loopback, and the dummy MIDI loopbacks "Synth" and "Second".
	struct Rig
	{
		gnubase::test::TempDir dir;
		static std::unique_ptr<gnubase::midi::DummyBackend> makeMidi()
		{
			auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
			dummy->addLoopback("Synth");
			dummy->addLoopback("Second");
			return dummy;
		}
		static std::vector<std::unique_ptr<gnubase::midi::Backend>> midiBackends(
			std::unique_ptr<gnubase::midi::DummyBackend> dummy)
		{
			std::vector<std::unique_ptr<gnubase::midi::Backend>> result;
			result.push_back(std::move(dummy));
			return result;
		}
		std::unique_ptr<gnubase::midi::DummyBackend> midi = makeMidi();
		gnubase::midi::DummyBackend* backend = midi.get();
		mutable std::mutex mutex;
		std::vector<std::vector<int>> messages; // the MIDI messages that arrived at Synth
		Engine engine;
		Client client{engine};
		std::unique_ptr<gnubase::midi::Input> input;
		std::vector<std::string> inputs;
		std::vector<std::string> outputs;
		ObjectId lastTrack = 0; // the one addTrack added last

		Rig() : engine(gnubase::audio::makeBackends(), dir.path(), midiBackends(std::move(midi)))
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 4}, {"outputChannels", 4}, {"inputLatency", 100},
					{"outputLatency", 156}, {"loopback", true}, {"captureSeconds", 1}});
			const Json ports = run(client, "audio.ports");
			for (const Json& port : ports.at("inputs"))
				inputs.push_back(port.at("name").get<std::string>());
			for (const Json& port : ports.at("outputs"))
				outputs.push_back(port.at("name").get<std::string>());
			run(client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", false}});
			input = backend->openInput("Synth",
				[this](const gnubase::audio::MidiMessage& message, gnubase::HostTime /*time*/)
				{
					std::vector<int> bytes;
					bytes.reserve(message.size);
					for (size_t i = 0; i < message.size; ++i)
						bytes.push_back(message.bytes[i]);
					const std::scoped_lock lock(mutex);
					messages.push_back(std::move(bytes));
				});
			run(client, "midiDevice.install", {{"name", "Rack"}});
			run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"output", "dummy/out/Synth"}});
		}

		void addInstrument(const std::string& name, std::vector<std::string> ports)
		{
			run(client, "externalInstrument.add",
				{{"name", name}, {"returnPorts", std::move(ports)}, {"midiDevice", "Rack"}});
		}

		// A track that plays the ramp from the project's start, a stereo one inverted on the right; returns its
		// channel.
		ObjectId addTrack(int channels = 2)
		{
			ObjectId& clip = m_clips[channels];
			if (clip == 0)
			{
				gnubase::test::Audio audio;
				audio.channels = channels;
				audio.sampleRate = 48000;
				for (int64_t f = 0; f < g_ramp; ++f)
					for (int c = 0; c < channels; ++c)
						audio.samples.push_back(c == 0 ? ramp(f) : -ramp(f));
				const std::filesystem::path file = dir.path() / ("ramp" + std::to_string(channels) + ".wav");
				gnubase::test::writeWav(file, audio);
				const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
				clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
			}
			const Json added =
				run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", channels}});
			lastTrack = added.at("track").at("id").get<ObjectId>();
			run(client, "audioEvent.add",
				{{"track", lastTrack}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", g_ramp}});
			return added.at("channel").at("id").get<ObjectId>();
		}

		// An instrument track playing the external instrument, with a part of one note and a program change at the
		// start.
		ObjectId addInstrumentTrack(const std::string& name)
		{
			const Json added = run(client, "track.add", {{"type", "instrument"}});
			lastTrack = added.at("track").at("id").get<ObjectId>();
			const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"instrument", "externalInstrument:" + name}});
			const ObjectId part =
				run(client, "midiPart.add", {{"track", lastTrack}, {"position", 0}, {"length", ticks(2000)}})
					.at("part")
					.at("id")
					.get<ObjectId>();
			run(client, "note.add",
				{{"part", part},
					{"notes", {{{"position", 0}, {"length", ticks(500)}, {"pitch", 60}, {"velocity", 0.5}}}}});
			run(client, "controller.add",
				{{"part", part}, {"controllers", {{{"position", 0}, {"type", "program"}, {"number", 5}}}}});
			return channel;
		}

		// The output that the project plays from its start, once whatever played before has come back.
		std::vector<float> play(int channel = 0)
		{
			constexpr int64_t frames = 2048;
			run(client, "transport.stop");
			run(client, "transport.locate", {{"position", 0}});
			run(client, "audio.render", {{"frames", frames}});
			m_position += frames;
			run(client, "transport.play");
			run(client, "audio.render", {{"frames", frames}});
			const Json captured =
				run(client, "audio.capture", {{"channel", channel}, {"start", m_position}, {"frames", frames}});
			m_position += frames;
			return captured.at("samples").get<std::vector<float>>();
		}

		bool hasMessage(int status, int data1, bool needsVelocityData) const
		{
			const std::scoped_lock lock(mutex);
			return std::any_of(messages.begin(), messages.end(),
				[&](const std::vector<int>& bytes)
				{
					if (bytes.size() < 2 || bytes[0] != status || bytes[1] != data1)
						return false;
					return !needsVelocityData || (bytes.size() >= 3 && bytes[2] > 0);
				});
		}

		// Waits until ready holds, at most 10 s.
		static bool waitUntil(const std::function<bool()>& ready)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			for (;;)
			{
				if (ready())
					return true;
				if (std::chrono::steady_clock::now() > deadline)
					return false;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		void waitForInstrumentStatus(ObjectId channel, const std::string& status)
		{
			const auto matches = [&]
			{
				const Result result = client.call("plugin.sideChainRouting", {{"slot", channel}});
				return result.ok() && result.value.at("status") == status;
			};
			if (!waitUntil(matches))
			{
				INFO("the instrument didn't become " << status);
				REQUIRE(false);
			}
		}

	private:
		std::map<int, ObjectId> m_clips; // the ramp by its channels
		int64_t m_position = 0;
	};
}

TEST_CASE(
	"an external instrument receives the track's MIDI and its return plays in line with other tracks", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});

	// The hardware's audio output: a track whose external effect sends the ramp to the output ports that loop back
	// into the return ports.
	run(client, "externalEffect.add",
		{{"name", "Feed"}, {"sendPorts", {rig.outputs[2], rig.outputs[3]}}, {"returnPorts", {""}}});
	const ObjectId feed = rig.addTrack();
	const ObjectId feedSlot = run(client, "plugin.insert", {{"channel", feed}, {"plugin", "external:Feed"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
	waitForPlugin(client, feedSlot);
	rig.addTrack(); // the plain track the instrument's return lines up with
	const ObjectId instrument = rig.addInstrumentTrack("Synth");
	waitForInstrument(client, instrument);

	// What goes out to the hardware comes back the round trip later, in line with the other tracks.
	std::vector<float> played = rig.play();
	for (int64_t f = 0; f < g_roundTrip; ++f)
		REQUIRE(played.at(static_cast<size_t>(f)) == 0.0f);
	for (int64_t f = 0; f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(played.at(static_cast<size_t>(f + g_roundTrip)) == 2.0f * ramp(f));
	}

	// The track's MIDI reaches the MIDI device's output port.
	REQUIRE(rig.waitUntil(
		[&]
		{
			return rig.hasMessage(0x90, 60, true) && rig.hasMessage(0x80, 60, false) && rig.hasMessage(0xC0, 5, false);
		}));

	// A delay makes the return come early against the compensation, as for an external effect.
	run(client, "externalInstrument.set", {{"name", "Synth"}, {"delay", 1.0}});
	waitForInstrument(client, instrument);
	played = rig.play();
	CHECK_THAT(played.at(static_cast<size_t>(g_roundTrip + 500)), WithinAbs(ramp(500) + ramp(500 - 48), 1e-6));

	// The return gain scales what comes back.
	run(client, "externalInstrument.set", {{"name", "Synth"}, {"delay", 0.0}, {"returnGain", -6.0}});
	waitForInstrument(client, instrument);
	played = rig.play();
	CHECK_THAT(played.at(static_cast<size_t>(g_roundTrip + 500)),
		WithinAbs(ramp(500) * (1.0 + std::pow(10.0, -6.0 / 20.0)), 1e-6));

	// A new latency of the device moves the compensation along.
	run(client, "externalInstrument.set", {{"name", "Synth"}, {"returnGain", 0.0}});
	run(client, "audio.updateLatency", {{"inputLatency", 200}});
	waitForPlugin(client, feedSlot);
	waitForInstrument(client, instrument);
	played = rig.play();
	CHECK(played.at(static_cast<size_t>(356 + 500)) == 2.0f * ramp(500));
}

TEST_CASE(
	"external instruments are kept in the user settings, and a project keeps one that isn't set up", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	CHECK_THAT(
		reject(client, "externalInstrument.set", {{"name", "Synth"}}), ContainsSubstring("no external instrument"));
	const Json added = run(client, "externalInstrument.add", {{"name", "Synth"}}).at("instrument");
	CHECK(added.at("returnPorts") == Json{"", ""});
	CHECK(added.at("delay") == 0.0);
	CHECK(added.at("returnGain") == 0.0);
	CHECK(added.at("midiDevice") == "");
	CHECK(run(client, "externalInstrument.list").at("instruments").at(0).at("missingPorts").empty());
	CHECK_THAT(reject(client, "externalInstrument.add", {{"name", "Synth"}}), ContainsSubstring("already"));
	reject(client, "externalInstrument.set", {{"name", "Synth"}, {"returnPorts", Json::array()}});
	reject(client, "externalInstrument.set", {{"name", "Synth"}, {"returnGain", 30.0}});
	run(client, "externalInstrument.set",
		{{"name", "Synth"}, {"returnPorts", {rig.inputs[2], "Gone 1"}}, {"midiDevice", "Rack"}, {"delay", 2.5}});

	// A track can only play an external instrument that is set up.
	const Json track = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "channel.set", {{"channel", channel}, {"instrument", "externalInstrument:Gone"}}),
		ContainsSubstring("no external instrument Gone"));
	run(client, "channel.set", {{"channel", channel}, {"instrument", "externalInstrument:Synth"}});
	waitForInstrument(client, channel);
	const Json listed = run(client, "externalInstrument.list");
	REQUIRE(listed.at("instruments").size() == 1);
	CHECK(listed.at("instruments").at(0).at("used") == true);
	CHECK(listed.at("instruments").at(0).at("missingPorts") == Json{"Gone 1"});
	CHECK(listed.at("missing").empty());

	// Another engine on the same settings has it.
	{
		Engine second(
			gnubase::audio::makeBackends(), rig.dir.path(), std::vector<std::unique_ptr<gnubase::midi::Backend>>{});
		Client other(second);
		const Json again = run(other, "externalInstrument.list").at("instruments").at(0);
		CHECK(again.at("name") == "Synth");
		CHECK(again.at("delay") == 2.5);
		CHECK(again.at("midiDevice") == "Rack");
		CHECK(again.at("used") == false);
	}

	// Without it the project loads, keeps the instrument, and plays silence until it is set up again.
	const ObjectId trackId = track.at("track").at("id").get<ObjectId>();
	run(client, "midiPart.add", {{"track", trackId}, {"position", 0}, {"length", ticks(1000)}});
	const std::string file = (rig.dir.path() / "song.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "externalInstrument.remove", {{"name", "Synth"}});
	reject(client, "externalInstrument.remove", {{"name", "Synth"}});
	run(client, "project.load", {{"path", file}});
	rig.waitForInstrumentStatus(channel, "unavailable");
	CHECK(run(client, "project.get").at("channels").at(0).at("instrument") == "externalInstrument:Synth");
	CHECK(run(client, "externalInstrument.list").at("missing") == Json{"Synth"});
	bool problem = false;
	const Json problems = run(client, "plugin.problems");
	for (const Json& each : problems.at("plugins"))
		if (each.at("slot") == channel)
		{
			problem = true;
			CHECK(each.at("instrument") == true);
			CHECK(each.at("status") == "unavailable");
			CHECK(each.at("reason") == "externalInstrument");
			CHECK(each.at("name") == "Synth");
		}
	CHECK(problem);
	CHECK(rig.play().at(500) == 0.0f);
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	waitForInstrument(client, channel);
	CHECK(run(client, "externalInstrument.list").at("missing").empty());

	// Settings entries from before the MIDI device association still load, with no MIDI device.
	const Json old = {{"returnPorts", {""}}, {"delay", 0.0}, {"returnGain", 0.0}};
	run(client, "settings.set", {{"key", "audio.externalInstruments"}, {"value", {{"Old", old}}}});
	CHECK(run(client, "externalInstrument.list").at("instruments").at(0).at("midiDevice").get<std::string>().empty());
}

TEST_CASE(
	"exports and freezes play an external instrument and have its return, and previews refuse it", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	// The hardware's audio output, as above: it plays the ramp from the project's start.
	run(client, "externalEffect.add",
		{{"name", "Feed"}, {"sendPorts", {rig.outputs[2], rig.outputs[3]}}, {"returnPorts", {""}}});
	const ObjectId feed = rig.addTrack();
	const Json feedSlot =
		run(client, "plugin.insert", {{"channel", feed}, {"plugin", "external:Feed"}}).at("slot").at("id");
	waitForPlugin(client, feedSlot);
	rig.addTrack();
	const ObjectId instrument = rig.addInstrumentTrack("Synth");
	const ObjectId track = rig.lastTrack;
	// And a note that lasts beyond the export's range.
	const Json part =
		run(client, "midiPart.add", {{"track", track}, {"position", ticks(4000)}, {"length", ticks(90000)}});
	run(client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", ticks(80000)}, {"pitch", 72}, {"velocity", 0.5}}}}});
	waitForInstrument(client, instrument);
	CHECK_THAT(reject(client, "project.createPreview", Json::object()), ContainsSubstring("external"));

	// The job at its end, while audio.render drives the device, which the render through the hardware goes along with.
	const auto drive = [&client](const Json& job)
	{
		for (;;)
		{
			Json now = run(client, "job.get", {{"job", job.at("id")}}).at("job");
			INFO(now.dump());
			REQUIRE(now.at("state") != "failed");
			if (now.at("state") != "running")
				return now;
			run(client, "audio.render", {{"frames", 4096}});
		}
	};
	const auto played = [&rig]
	{
		return Rig::waitUntil(
			[&]
			{
				return rig.hasMessage(0x90, 60, true) && rig.hasMessage(0x80, 60, false) &&
					rig.hasMessage(0xC0, 5, false) && rig.hasMessage(0x90, 72, true) && rig.hasMessage(0x80, 72, false);
			});
	};
	const Json exportRequest = {{"folder", (rig.dir.path() / "out").u8string()}, {"name", "mix"}, {"start", 0},
		{"end", 48000}, {"sampleFormat", "float32"}};
	const Json done = drive(run(client, "mixdown.export", exportRequest).at("job"));
	const gnubase::test::Audio file = gnubase::test::readWav(
		std::filesystem::u8path(done.at("result").at("files").at(0).at("path").get<std::string>()));
	REQUIRE(file.channels == 2);
	for (int64_t f = 0; f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(file.samples.at(static_cast<size_t>(f) * 2) == 2.0f * ramp(f));
	}
	REQUIRE(played());

	// Freezing the track plays its notes to the hardware too.
	{
		const std::scoped_lock lock(rig.mutex);
		rig.messages.clear();
	}
	drive(run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}).at("job"));
	REQUIRE(played());
	run(client, "history.undo");

	// A render that is cancelled within a note ends it.
	waitForInstrument(client, instrument);
	{
		const std::scoped_lock lock(rig.mutex);
		rig.messages.clear();
	}
	Json longer = exportRequest;
	longer["name"] = "longer";
	longer["end"] = 4800000;
	const Json job = run(client, "mixdown.export", longer).at("job");
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (!rig.hasMessage(0x90, 72, true) && std::chrono::steady_clock::now() < deadline)
		run(client, "audio.render", {{"frames", 64}});
	REQUIRE(rig.hasMessage(0x90, 72, true));
	run(client, "job.cancel", {{"job", job.at("id")}});
	CHECK(drive(job).at("state") == "cancelled");
	CHECK(Rig::waitUntil([&] { return rig.hasMessage(0x80, 72, false); }));

	// Deactivated, the track holds no external instrument any more, so nothing has to drive the device.
	run(client, "instrument.setActive", {{"channel", instrument}, {"active", false}});
	run(client, "plugin.set", {{"slot", feedSlot}, {"bypass", true}});
	const Json dry = run(client, "mixdown.export", exportRequest).at("job");
	CHECK(gnubase::test::waitForJob(client, dry.at("id").get<uint64_t>()).at("state") == "done");
}

TEST_CASE("an export plays the notes of two external instruments in time order", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	// The second that a render buffers isn't a whole number of these blocks, so the device's blocks straddle the
	// render's: they start at the render blocks' frame 128.
	run(client, "audio.setDevice",
		{{"blockSize", 512}, {"inputChannels", 4}, {"outputChannels", 4}, {"inputLatency", 256}, {"outputLatency", 256},
			{"loopback", true}, {"captureSeconds", 1}});
	run(client, "midi.setPort", {{"backend", "dummy"}, {"id", "Second"}, {"input", true}, {"visible", false}});
	run(client, "midiDevice.install", {{"name", "Rack 2"}});
	run(client, "midiDevice.set", {{"name", "Rack 2"}, {"banks", Json::array()}, {"output", "dummy/out/Second"}});
	rig.addInstrument("Synth", {rig.inputs[2]});
	run(client, "externalInstrument.add",
		{{"name", "Second"}, {"returnPorts", {rig.inputs[3]}}, {"midiDevice", "Rack 2"}});

	// Pairs of notes of the same pitch, one per instrument, at the frames 25 and 325 of a render block, so on both
	// sides of a device block's start. The first instrument has the earlier note in every other pair, the second one in
	// the others.
	constexpr int pairs = 6;
	constexpr int64_t pairFrames = int64_t{25} * 512;
	constexpr int firstPitch = 30;
	std::vector<ObjectId> channels;
	for (const bool second : {false, true})
	{
		channels.push_back(rig.addInstrumentTrack(second ? "Second" : "Synth"));
		const Json part = run(
			client, "midiPart.add", {{"track", rig.lastTrack}, {"position", 0}, {"length", ticks(pairs * pairFrames)}});
		Json notes = Json::array();
		for (int pair = 0; pair < pairs; ++pair)
		{
			const bool later = second == (pair % 2 == 0);
			notes.push_back({{"position", ticks((pair * pairFrames) + (later ? 325 : 25))}, {"length", ticks(100)},
				{"pitch", firstPitch + pair}, {"velocity", 0.5}});
		}
		run(client, "note.add", {{"part", part.at("part").at("id")}, {"notes", notes}});
	}
	for (const ObjectId channel : channels)
		waitForInstrument(client, channel);

	std::mutex mutex;
	std::vector<std::pair<bool, int>> arrived; // the notes in the order they came: whether at Second, and the pitch
	const auto listen = [&](const std::string& port, bool second)
	{
		return rig.backend->openInput(port,
			[&mutex, &arrived, second](const gnubase::audio::MidiMessage& message, gnubase::HostTime /*time*/)
			{
				if (message.size != 3 || (message.bytes[0] & 0xF0) != 0x90 || message.bytes[2] == 0)
					return;
				const std::scoped_lock lock(mutex);
				if (message.bytes[1] < firstPitch + pairs)
					arrived.emplace_back(second, message.bytes[1]);
			});
	};
	const std::unique_ptr<gnubase::midi::Input> first = listen("Synth", false);
	const std::unique_ptr<gnubase::midi::Input> other = listen("Second", true);
	const Json job = run(client, "mixdown.export",
		{{"folder", (rig.dir.path() / "out").u8string()}, {"name", "two"}, {"start", 0}, {"end", 96000}})
						 .at("job");
	Json now = job;
	while (now.at("state") == "running")
	{
		run(client, "audio.render", {{"frames", 4096}});
		now = run(client, "job.get", {{"job", job.at("id")}}).at("job");
	}
	INFO(now.dump());
	REQUIRE(now.at("state") == "done");
	REQUIRE(Rig::waitUntil(
		[&]
		{
			const std::scoped_lock lock(mutex);
			return arrived.size() >= size_t{2} * pairs;
		}));
	const std::scoped_lock lock(mutex);
	REQUIRE(arrived.size() == size_t{2} * pairs);
	for (int pair = 0; pair < pairs; ++pair)
	{
		CAPTURE(pair);
		const auto at = static_cast<size_t>(pair) * 2;
		const bool secondFirst = pair % 2 != 0;
		CHECK(arrived[at].second == firstPitch + pair);
		CHECK(arrived[at].first == secondFirst);
		CHECK(arrived[at + 1].second == firstPitch + pair);
		CHECK(arrived[at + 1].first == !secondFirst);
	}
}

TEST_CASE("an export through an external instrument plays from half a minute before its range", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	run(client, "audio.setDevice", // fewer blocks, as the export takes half a minute of them
		{{"blockSize", 2048}, {"inputChannels", 4}, {"outputChannels", 4}, {"inputLatency", 1024},
			{"outputLatency", 1024}, {"loopback", true}, {"captureSeconds", 1}});
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	const ObjectId instrument = rig.addInstrumentTrack("Synth");
	const Json part =
		run(client, "midiPart.add", {{"track", rig.lastTrack}, {"position", ticks(960000)}, {"length", ticks(48000)}});
	run(client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", ticks(500)}, {"pitch", 72}, {"velocity", 0.5}}}}});
	waitForInstrument(client, instrument);
	const Json job = run(client, "mixdown.export",
		{{"folder", (rig.dir.path() / "out").u8string()}, {"name", "late"}, {"start", 40 * 48000},
			{"end", (40 * 48000) + 480}})
						 .at("job");
	Json now = job;
	while (now.at("state") == "running")
	{
		run(client, "audio.render", {{"frames", 16384}});
		now = run(client, "job.get", {{"job", job.at("id")}}).at("job");
	}
	INFO(now.dump());
	CHECK(now.at("state") == "done");
	// The note 20 s before the range plays. The one at the project's start doesn't, but the program set there does.
	CHECK(Rig::waitUntil([&] { return rig.hasMessage(0x90, 72, true) && rig.hasMessage(0x80, 72, false); }));
	CHECK(rig.hasMessage(0xC0, 5, false));
	CHECK(!rig.hasMessage(0x90, 60, true));
}
