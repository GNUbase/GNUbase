// SPDX-License-Identifier: GPL-3.0-or-later
// External instruments (#1867, docs/features/external-hardware.md): an instrument track plays hardware through the
// audio device's return ports and a MIDI device's output port, with delay compensation, delay and return gain.
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/document/renderinplace.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/processors/builtinplugin.h"
#include "platform/audio/device.h"
#include "platform/midi/dummyport.h"
#include "pluginhost/testformat.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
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

		// Renders through the hardware run in real time: blocks of 64 frames leave a slow machine 1.3 ms for each.
		explicit Rig(int blockSize = 64)
			: engine(gnubase::audio::makeBackends(), dir.path(), midiBackends(std::move(midi)))
		{
			run(client, "audio.setDevice",
				{{"blockSize", blockSize}, {"inputChannels", 4}, {"outputChannels", 4},
					{"inputLatency", std::max(100, blockSize / 2)}, {"outputLatency", std::max(156, blockSize / 2)},
					{"loopback", true}, {"captureSeconds", 1}});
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

		// What arrived at Synth so far, in its order.
		std::vector<std::vector<int>> taken() const
		{
			const std::scoped_lock lock(mutex);
			return messages;
		}

		void forget()
		{
			const std::scoped_lock lock(mutex);
			messages.clear();
		}

		// The system messages that arrived so far, by place, as the checks below read them: a failing check says what
		// the clock and the timecode destinations got.
		std::string described() const
		{
			const std::scoped_lock lock(mutex);
			std::string text;
			char hex[8];
			for (size_t i = 0; i < messages.size(); ++i)
			{
				if (messages[i].empty() || (messages[i][0] & 0xF0) != 0xF0)
					continue;
				std::snprintf(hex, sizeof hex, "%02X", messages[i][0]);
				text += (text.empty() ? "" : " ") + std::to_string(i) + ":" + hex;
			}
			return text;
		}

		// The hardware's audio output: a track whose external effect sends the ramp to the output ports that loop back
		// into the return ports, so that an export of the project is a render through the hardware.
		ObjectId addFeed()
		{
			run(client, "externalEffect.add",
				{{"name", "Feed"}, {"sendPorts", {outputs[2], outputs[3]}}, {"returnPorts", {""}}});
			const ObjectId feed = addTrack();
			const Json inserted = run(client, "plugin.insert", {{"channel", feed}, {"plugin", "external:Feed"}});
			waitForPlugin(client, inserted.at("slot").at("id"));
			return feed;
		}

		// An export of the frames [start, end) of the project into the rig's folder.
		Json exportRequest(const std::string& name, int64_t end, int64_t start = 0) const
		{
			return {{"folder", (dir.path() / "out").u8string()}, {"name", name}, {"start", start}, {"end", end},
				{"sampleFormat", "float32"}};
		}

		// The job at its end, while audio.render drives the device, which a render through the hardware goes along
		// with.
		Json drive(const Json& job)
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
		}

		// How many messages with this status arrived.
		static int count(const std::vector<std::vector<int>>& received, int status)
		{
			return static_cast<int>(std::count_if(received.begin(), received.end(),
				[status](const std::vector<int>& bytes) { return !bytes.empty() && bytes[0] == status; }));
		}
		static std::vector<int> sppValues(const std::vector<std::vector<int>>& received)
		{
			std::vector<int> values;
			for (const std::vector<int>& bytes : received)
				if (bytes.size() == 3 && bytes[0] == 0xF2)
					values.push_back(bytes[1] | (bytes[2] << 7));
			return values;
		}
		// How many messages with this status arrived at the places from to to.
		static int countBetween(const std::vector<std::vector<int>>& received, size_t from, size_t to, int status)
		{
			return static_cast<int>(std::count_if(received.begin() + static_cast<std::ptrdiff_t>(from),
				received.begin() + static_cast<std::ptrdiff_t>(to),
				[status](const std::vector<int>& bytes) { return !bytes.empty() && bytes[0] == status; }));
		}
		static size_t indexOf(const std::vector<std::vector<int>>& received, int status, size_t from = 0)
		{
			for (size_t i = from; i < received.size(); ++i)
				if (!received[i].empty() && received[i][0] == status)
					return i;
			return received.size();
		}

		// Waits until ready holds, at most test::g_waitTimeout: the waits below reach a render's start and a second
		// of its audio, which takes several seconds under the sanitizers on a busy machine.
		static bool waitUntil(const std::function<bool()>& ready)
		{
			const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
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
	CHECK(added.at("furtherReturns") == Json::array());
	CHECK(added.at("delay") == 0.0);
	CHECK(added.at("returnGain") == 0.0);
	CHECK(added.at("midiDevice") == "");
	CHECK(run(client, "externalInstrument.list").at("instruments").at(0).at("missingPorts").empty());
	CHECK_THAT(reject(client, "externalInstrument.add", {{"name", "Synth"}}), ContainsSubstring("already"));
	reject(client, "externalInstrument.set", {{"name", "Synth"}, {"returnPorts", Json::array()}});
	reject(client, "externalInstrument.set", {{"name", "Synth"}, {"returnGain", 30.0}});
	const Json surround = Json::array({Json{"", "", ""}}); // a further return is mono or stereo
	reject(client, "externalInstrument.set", {{"name", "Synth"}, {"furtherReturns", surround}});
	run(client, "externalInstrument.set",
		{{"name", "Synth"}, {"returnPorts", {rig.inputs[2], "Gone 1"}}, {"midiDevice", "Rack"}, {"delay", 2.5},
			{"furtherReturns", Json::array({Json{rig.inputs[3], "Gone 2"}})}});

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
	CHECK(listed.at("instruments").at(0).at("missingPorts") == Json{"Gone 1", "Gone 2"});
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

	// Settings entries from before the MIDI device association and further returns still load, without either.
	const Json old = {{"returnPorts", {""}}, {"delay", 0.0}, {"returnGain", 0.0}};
	run(client, "settings.set", {{"key", "audio.externalInstruments"}, {"value", {{"Old", old}}}});
	CHECK(run(client, "externalInstrument.list").at("instruments").at(0).at("midiDevice").get<std::string>().empty());
	CHECK(run(client, "externalInstrument.list").at("instruments").at(0).at("furtherReturns").empty());
}

TEST_CASE(
	"each return of an external instrument plays on a channel of its own, and all bypass with it", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	// The main return, a stereo one with the sides the other way round and a mono one.
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	const Json further = {{rig.inputs[3], rig.inputs[2]}, Json::array({rig.inputs[2]})};
	run(client, "externalInstrument.set", {{"name", "Synth"}, {"furtherReturns", further}});
	rig.addFeed();
	const ObjectId instrument = rig.addInstrumentTrack("Synth");
	waitForInstrument(client, instrument);

	const Json outputs = run(client, "instrument.outputs", {{"channel", instrument}}).at("outputs");
	REQUIRE(outputs.size() == 3);
	CHECK(outputs.at(0) == Json{{"output", 0}, {"name", "Return"}, {"channels", 2}, {"main", true}, {"return", 0}});
	CHECK(outputs.at(1) == Json{{"output", 1}, {"name", "Return 2"}, {"channels", 2}, {"main", false}, {"return", 0}});
	CHECK(outputs.at(2) == Json{{"output", 2}, {"name", "Return 3"}, {"channels", 1}, {"main", false}, {"return", 0}});
	const auto activate = [&](int output)
	{
		const Json added =
			run(client, "instrument.setOutputActive", {{"channel", instrument}, {"output", output}, {"active", true}});
		waitForInstrument(client, instrument);
		return added.at("channel").get<ObjectId>();
	};
	const ObjectId stereo = activate(1);
	const ObjectId mono = activate(2);

	// Each channel has its own return, in line with the others.
	const auto alone = [&](ObjectId channel)
	{
		for (const ObjectId each : {instrument, stereo, mono})
			run(client, "channel.set", {{"channel", each}, {"mute", each != channel}});
		return rig.play();
	};
	const auto at = [](int64_t frame) { return static_cast<size_t>(g_roundTrip + frame); };
	const std::vector<float> first = alone(instrument);
	const std::vector<float> second = alone(stereo);
	const std::vector<float> third = alone(mono);
	CHECK(first.at(at(0) - 1) == 0.0f);
	CHECK(second.at(at(0) - 1) == 0.0f);
	for (int64_t f = 0; f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(first.at(at(f)) == ramp(f));
		REQUIRE(second.at(at(f)) == -ramp(f));
	}
	CHECK(third.at(at(0) - 1) == 0.0f);
	CHECK(third.at(at(500)) > 0.5f * ramp(500));

	// The return gain is that of all returns.
	run(client, "externalInstrument.set", {{"name", "Synth"}, {"returnGain", -6.0}});
	waitForInstrument(client, instrument);
	CHECK_THAT(alone(stereo).at(at(500)), WithinAbs(-ramp(500) * std::pow(10.0, -6.0 / 20.0), 1e-6));
	run(client, "externalInstrument.set", {{"name", "Synth"}, {"returnGain", 0.0}});

	// Bypassed, all returns are silent, while the hardware still gets the notes. Delay compensation stays.
	rig.forget();
	const Json bypassed = run(client, "instrument.setBypass", {{"channel", instrument}, {"bypass", true}});
	CHECK(bypassed.at("channel").at("instrumentBypass") == true);
	for (const ObjectId each : {instrument, stereo, mono})
		run(client, "channel.set", {{"channel", each}, {"mute", false}});
	const ObjectId plain = rig.addTrack();
	const std::vector<float> silent = rig.play();
	for (int64_t f = 0; f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(silent.at(at(f)) == ramp(f)); // the added track alone
	}
	CHECK(Rig::waitUntil([&] { return rig.hasMessage(0x90, 60, true); }));

	// A render has the returns too, and needs no hardware for a bypassed instrument.
	const auto sample = [](const Json& job, size_t frame)
	{
		return gnubase::test::readWav(
			std::filesystem::u8path(job.at("result").at("files").at(0).at("path").get<std::string>()))
			.samples.at(2 * frame);
	};
	Json request = rig.exportRequest("bypassed", 4800);
	request["channels"] = {stereo};
	const Json dry = run(client, "mixdown.export", request).at("job");
	const Json ended = gnubase::test::waitForJob(client, dry.at("id").get<uint64_t>());
	REQUIRE(ended.at("state") == "done");
	CHECK(sample(ended, 500) == 0.0f);
	run(client, "instrument.setBypass", {{"channel", instrument}, {"bypass", false}});
	for (const ObjectId each : {instrument, mono})
		run(client, "channel.set", {{"channel", each}, {"mute", true}});
	run(client, "channel.set", {{"channel", plain}, {"mute", true}});
	const Json mix = run(client, "mixdown.export", rig.exportRequest("mix", 4800)).at("job");
	CHECK(sample(rig.drive(mix), 500) == -ramp(500));
	run(client, "instrument.setBypass", {{"channel", instrument}, {"bypass", true}});

	// The bypass is saved with the project, one undo step, and only an external instrument's.
	const std::string saved = (rig.dir.path() / "song.dawproject").u8string();
	run(client, "project.save", {{"path", saved}});
	run(client, "project.load", {{"path", saved}});
	const auto channelOf = [&client](ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == id)
				return each;
		return Json();
	};
	CHECK(channelOf(instrument).at("instrumentBypass") == true);
	run(client, "instrument.setBypass", {{"channel", instrument}, {"bypass", false}});
	CHECK(channelOf(instrument).at("instrumentBypass") == false);
	run(client, "history.undo");
	CHECK(channelOf(instrument).at("instrumentBypass") == true);
	run(client, "channel.set", {{"channel", instrument}, {"instrument", "testSynth"}});
	CHECK(channelOf(instrument).at("instrumentBypass") == false);
	CHECK_THAT(reject(client, "instrument.setBypass", {{"channel", instrument}, {"bypass", true}}),
		ContainsSubstring("only an external instrument"));
}

TEST_CASE("a patch of an external instrument's track reaches its MIDI device", "[integration]")
{
	using Bytes = std::vector<std::vector<int>>;
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addInstrument("Other", {rig.inputs[2], rig.inputs[3]});
	const Json track = run(client, "track.add", {{"type", "instrument"}});
	const Json channel = track.at("channel").at("id");
	const auto set = [&](Json parameters)
	{
		parameters["channel"] = channel;
		return run(client, "channel.set", std::move(parameters)).at("channel");
	};
	CHECK_THAT(reject(client, "channel.set", {{"channel", channel}, {"program", 5}}),
		ContainsSubstring("play an external instrument"));
	const auto instrument = [&](const std::string& name)
	{
		set({{"instrument", name}});
		waitForInstrument(client, channel);
	};
	instrument("externalInstrument:Synth");
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", channel}, {"midiChannel", 2}}), ContainsSubstring("only MIDI"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", channel}, {"program", 128}}), ContainsSubstring("program"));

	// The bank selects, program changes and note-ons that left for the device since the last call.
	run(client, "midi.capture", {{"start", true}});
	const auto sent = [&]
	{
		run(client, "audio.render", {{"frames", 2048}});
		Bytes patches;
		const Json captured = run(client, "midi.capture");
		for (const Json& each : captured.at("captured"))
			if (const auto message = each.at("bytes").get<std::vector<int>>(); message[0] == 0xC0 ||
				message[0] == 0x90 || (message[0] == 0xB0 && (message[1] == 0 || message[1] == 32)))
				patches.push_back(message);
		return patches;
	};
	sent();
	const Bytes patch = {{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}};

	// Chosen while stopped it goes out at once, and again where playback starts, before the first note.
	CHECK(set({{"program", 5}, {"bank", 300}}).at("program") == 5);
	CHECK(sent() == patch);
	CHECK(sent().empty());
	const Json part =
		run(client, "midiPart.add", {{"track", track.at("track").at("id")}, {"position", 0}, {"length", ticks(2000)}});
	run(client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", ticks(500)}, {"pitch", 60}, {"velocity", 0.5}}}}});
	CHECK(sent().empty());
	run(client, "transport.play");
	const Bytes played = sent();
	REQUIRE(played.size() >= 4);
	CHECK(Bytes(played.begin(), played.begin() + 3) == patch);
	CHECK(played[3][0] == 0x90);
	run(client, "transport.stop");
	run(client, "transport.locate", {{"position", 0}});
	sent();

	// A MIDI device that moves to another port gets it there, and again when it comes back.
	const auto connect = [&client](const std::string& port)
	{ run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"output", port}}); };
	connect("dummy/out/Second");
	CHECK(sent() == patch);
	rig.forget();
	connect("dummy/out/Synth");
	CHECK(sent() == patch);
	CHECK(Rig::waitUntil([&rig] { return rig.hasMessage(0xC0, 5, false); }));

	// A project and a track preset keep it, and undo takes a change back.
	const std::string file = (rig.dir.path() / "patch.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "track.savePreset", {{"tracks", {track.at("track").at("id")}}, {"name", "Strings"}});
	set({{"program", 7}, {"bank", nullptr}});
	const auto current = [&] { return run(client, "project.get").at("channels").at(0); };
	run(client, "history.undo");
	CHECK(current().at("program") == 5);
	CHECK(current().at("bank") == 300);

	// Another instrument starts without one.
	instrument("externalInstrument:Other");
	CHECK(current().at("program").is_null());
	CHECK(current().at("bank").is_null());
	run(client, "track.loadPreset", {{"tracks", {track.at("track").at("id")}}, {"name", "Strings"}});
	CHECK(current().at("program") == 5);
	run(client, "project.load", {{"path", file}});
	waitForInstrument(client, channel);
	CHECK(current().at("program") == 5);
	CHECK(current().at("bank") == 300);

	// A render through the hardware sends it before the first note.
	rig.addFeed();
	sent();
	rig.forget();
	rig.drive(run(client, "mixdown.export", rig.exportRequest("patch", 9600)).at("job"));
	REQUIRE(Rig::waitUntil([&rig] { return rig.hasMessage(0x90, 60, true); }));
	const Bytes rendered = rig.taken();
	const auto note = std::find_if(
		rendered.begin(), rendered.end(), [](const std::vector<int>& message) { return message[0] == 0x90; });
	CHECK(std::find(rendered.begin(), note, std::vector<int>{0xC0, 5}) != note);
}

TEST_CASE("a preset that keeps only the MIDI tracks' channel gives an instrument track its own patch", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addInstrument("Other", {rig.inputs[2], rig.inputs[3]});
	// A MIDI track and an instrument track with patches: their ids and their channels'.
	struct Pair
	{
		Json tracks = Json::array();
		std::vector<Json> channels;
	};
	const auto addPair = [&client](const std::string& instrument, int program, int bank, int midiChannel)
	{
		Pair pair;
		for (const char* type : {"midi", "instrument"})
		{
			const Json added = run(client, "track.add", {{"type", type}});
			pair.tracks.push_back(added.at("track").at("id"));
			pair.channels.push_back(added.at("channel").at("id"));
		}
		run(client, "channel.set",
			{{"channel", pair.channels[0]}, {"program", program}, {"bank", bank}, {"midiChannel", midiChannel}});
		run(client, "channel.set", {{"channel", pair.channels[1]}, {"instrument", instrument}});
		if (instrument != "testSynth")
			run(client, "channel.set", {{"channel", pair.channels[1]}, {"program", program}, {"bank", bank}});
		return pair;
	};
	const auto patch = [&client](const Json& id)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return Json{
					channel.at("instrument"), channel.at("program"), channel.at("bank"), channel.at("midiChannel")};
		return Json();
	};
	for (const bool external : {true, false})
	{
		const std::string instrument = external ? "externalInstrument:Synth" : "testSynth";
		CAPTURE(instrument);
		const Pair saved = addPair(instrument, 5, 300, 4);
		run(client, "track.savePreset", {{"tracks", saved.tracks}, {"name", "Channel"}, {"keep", "channel"}});
		const Pair target = addPair("externalInstrument:Other", 9, 1, 2);
		run(client, "track.loadPreset", {{"tracks", target.tracks}, {"name", "Channel"}});
		CHECK(patch(target.channels[0]) == Json{"", 9, 1, 4}); // the MIDI track's own patch, the preset's channel
		CHECK(patch(target.channels[1]) == patch(saved.channels[1]));
		CHECK(patch(target.channels[1]) ==
			(external ? Json{instrument, 5, 300, nullptr} : Json{instrument, nullptr, nullptr, nullptr}));
	}
}

TEST_CASE("exports, freezes and previews play an external instrument and have its return", "[integration]")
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

	// So does the project's preview, which the project file then has.
	rig.forget();
	const Json previewed = drive(run(client, "project.createPreview").at("job"));
	CHECK(previewed.at("result").at("seconds") == 5.0);
	REQUIRE(played());
	const std::string saved = (rig.dir.path() / "song.dawproject").u8string();
	run(client, "project.save", {{"path", saved}});
	const auto preview = readDawProjectPreview(saved);
	REQUIRE((preview.has_value() && preview->samples.size() == size_t{2} * 5 * 48000));
	for (int64_t f = 0; preview && f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(preview->samples.at(static_cast<size_t>(f) * 2) == 2.0f * ramp(f));
	}
	// One whose project was closed meanwhile goes nowhere. Close Project's own can't wait for a device that only
	// audio.render moves on: the project closes without it.
	const Json late = run(client, "project.createPreview").at("job");
	run(client, "settings.set", {{"key", "project.createPreviewWhenClosing"}, {"value", true}});
	CHECK(run(client, "project.close").at("previewSaved") == false);
	for (;;)
	{
		const Json now = run(client, "job.get", {{"job", late.at("id")}}).at("job");
		if (now.at("state") != "running")
		{
			CHECK(now.at("state") == "failed");
			CHECK_THAT(now.at("error").get<std::string>(), ContainsSubstring("another project was opened"));
			break;
		}
		run(client, "audio.render", {{"frames", 4096}});
	}
	CHECK(run(client, "project.preview").at("available") == false);
	run(client, "project.load", {{"path", saved}});
	waitForPlugin(client, feedSlot);
	waitForInstrument(client, instrument);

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

TEST_CASE("closing a project waits for its preview through external hardware", "[integration][realtime]")
{
	Rig rig(1024);
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	waitForInstrument(client, rig.addInstrumentTrack("Synth"));
	const std::string file = (rig.dir.path() / "song.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "settings.set", {{"key", "project.createPreviewWhenClosing"}, {"value", true}});
	run(client, "audio.start");
	rig.forget();
	CHECK(run(client, "project.close").at("previewSaved") == true);
	CHECK(Rig::waitUntil([&] { return rig.hasMessage(0x90, 60, true) && rig.hasMessage(0x80, 60, false); }));
	const auto preview = readDawProjectPreview(file);
	REQUIRE(preview.has_value());
	CHECK((preview && preview->samples.at(size_t{2} * 500) == ramp(500)));
}

TEST_CASE("renders of an external instrument hold what MIDI tracks play into its MIDI device", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	const ObjectId instrument = rig.addInstrumentTrack("Synth"); // plays note 60
	const ObjectId track = rig.lastTrack;
	waitForInstrument(client, instrument);
	// A MIDI track with a note, which ends after the instrument's own; returns its channel.
	const auto addMidiTrack = [&client](int pitch, const Json& plays)
	{
		const Json added = run(client, "track.add", {{"type", "midi"}});
		const Json channel = added.at("channel").at("id");
		Json routing = plays;
		routing["channel"] = channel;
		run(client, "channel.set", routing);
		const Json part = run(client, "midiPart.add",
			{{"track", added.at("track").at("id")}, {"position", ticks(1000)}, {"length", ticks(9000)}})
							  .at("part")
							  .at("id");
		run(client, "note.add",
			{{"part", part},
				{"notes", {{{"position", 0}, {"length", ticks(9000)}, {"pitch", pitch}, {"velocity", 0.5}}}}});
		return channel.get<ObjectId>();
	};
	const ObjectId toPort = addMidiTrack(64, {{"midiPort", "dummy/out/Synth"}});
	addMidiTrack(65, {{"device", "Rack"}});
	addMidiTrack(66, {{"midiPort", "dummy/out/Second"}}); // another device's
	addMidiTrack(67, {{"output", instrument}});           // through the instrument's track
	addMidiTrack(68,
		{{"midiPort", "dummy/out/Second"},
			{"midiSends", {{"slots", {{{"effect", "transformer"}, {"output", "dummy/out/Synth"}}}}}}});

	// How often Synth got the note-on of each pitch from 60 to 68, once the last note ended there.
	const auto notes = [&rig]
	{
		REQUIRE(Rig::waitUntil([&] { return rig.hasMessage(0x80, 65, false); }));
		std::vector<int> counts(9);
		for (const std::vector<int>& bytes : rig.taken())
			if (bytes.size() == 3 && bytes[0] == 0x90 && bytes[2] > 0 && bytes[1] >= 60 && bytes[1] <= 68)
				++counts.at(static_cast<size_t>(bytes[1] - 60));
		rig.forget();
		return counts;
	};
	const std::vector<int> all{1, 0, 0, 0, 1, 1, 0, 1, 1};

	Json request = rig.exportRequest("mix", 12000);
	CHECK(rig.drive(run(client, "mixdown.export", request).at("job")).at("state") == "done");
	CHECK(notes() == all);
	request["name"] = "stem";
	request["channels"] = {instrument};
	CHECK(rig.drive(run(client, "mixdown.export", request).at("job")).at("state") == "done");
	CHECK(notes() == all);
	request["name"] = "alone";
	request["processing"] = "completeSignalPath";
	CHECK(rig.drive(run(client, "mixdown.export", request).at("job")).at("state") == "done");
	CHECK(notes() == all);

	// An export follows solo as playback does, which silences these tracks.
	run(client, "channel.set", {{"channel", instrument}, {"solo", true}});
	request = rig.exportRequest("solo", 12000);
	CHECK(rig.drive(run(client, "mixdown.export", request).at("job")).at("state") == "done");
	REQUIRE(Rig::waitUntil([&] { return rig.hasMessage(0x80, 67, false); }));
	CHECK(!rig.hasMessage(0x90, 64, true));
	CHECK(!rig.hasMessage(0x90, 65, true));
	CHECK(!rig.hasMessage(0x90, 68, true)); // nor the one that sends to the port
	rig.forget();

	// Render in place and freeze don't, and play to the end of the tracks' notes, which are locked meanwhile.
	for (const char* processing : {"channelSettings", "completeSignalPath"})
	{
		CAPTURE(processing);
		const Json job =
			run(client, "track.renderInPlace", {{"tracks", {track}}, {"processing", processing}}).at("job");
		CHECK_THAT(reject(client, "channel.set", {{"channel", toPort}, {"midiPort", ""}}),
			ContainsSubstring("being rendered"));
		const Json rendered = rig.drive(job);
		CHECK(rendered.at("state") == "done");
		CHECK(notes() == all);
		run(client, "history.undo");
		waitForInstrument(client, instrument);
	}
	rig.drive(run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}).at("job"));
	CHECK(notes() == all);
	const Json project = run(client, "project.get");
	for (const Json& each : project.at("tracks"))
		if (each.at("id") == track)
			CHECK(each.at("frozen").at("length") == 10000);

	// The project itself still plays to the devices it names.
	for (const Json& channel : project.at("channels"))
		if (channel.at("id") == toPort)
			CHECK(channel.at("midiPort") == "dummy/out/Synth");
}

namespace
{
	// A track of the type with the notes, each its position, length and pitch, and the channel settings; its track and
	// its channel.
	std::pair<ObjectId, ObjectId> addNotes(
		Client& client, const std::string& type, const std::vector<std::array<int64_t, 3>>& notes, Json settings)
	{
		const Json added = run(client, "track.add", {{"type", type}});
		const auto track = added.at("track").at("id").get<ObjectId>();
		const auto channel = added.at("channel").at("id").get<ObjectId>();
		settings["channel"] = channel;
		run(client, "channel.set", settings);
		const Json part = run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", ticks(24000)}});
		Json list = Json::array();
		for (const auto& [position, length, pitch] : notes)
			list.push_back(
				{{"position", ticks(position)}, {"length", ticks(length)}, {"pitch", pitch}, {"velocity", 0.5}});
		run(client, "note.add", {{"part", part.at("part").at("id")}, {"notes", list}});
		return {track, channel};
	}

	// How often Synth got the note-on of each pitch up to the note-off of the last one, which it waits for.
	std::map<int, int> noteOns(Rig& rig, int last)
	{
		CAPTURE(last);
		REQUIRE(Rig::waitUntil([&] { return rig.hasMessage(0x80, last, false); }));
		std::map<int, int> counts;
		for (const std::vector<int>& bytes : rig.taken())
		{
			if (bytes.size() == 3 && bytes[0] == 0x80 && bytes[1] == last)
				break;
			if (bytes.size() == 3 && bytes[0] == 0x90 && bytes[2] > 0)
				++counts[bytes[1]];
		}
		rig.forget();
		return counts;
	}

	// The same of the project, played from its start.
	std::map<int, int> playedNoteOns(Rig& rig, int last)
	{
		rig.forget();
		run(rig.client, "transport.locate", {{"position", 0}});
		run(rig.client, "transport.play");
		run(rig.client, "audio.render", {{"frames", 16384}});
		std::map<int, int> counts = noteOns(rig, last);
		run(rig.client, "transport.stop");
		run(rig.client, "audio.render", {{"frames", 4096}});
		rig.forget();
		return counts;
	}

	// A chord of the pitch and the major third and the fifth above it, from a MIDI send to Synth.
	Json chordSend()
	{
		return {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}};
	}
}

TEST_CASE("renders of an external instrument play MIDI sends to its device as playback does", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	const ObjectId instrument = rig.addInstrumentTrack("Synth"); // plays note 60
	const ObjectId track = rig.lastTrack;
	// To the track's own port, which its output plays to as well: for a MIDI track and the instrument's own.
	run(client, "channel.set", {{"channel", instrument}, {"midiSends", chordSend()}});
	addNotes(client, "midi", {{0, 500, 40}}, {{"midiPort", "dummy/out/Synth"}, {"midiSends", chordSend()}});
	// An instrument track's: one that is heard, one with its mute button on, and one whose mute automation lets go
	// after its first note.
	const auto addSender = [&client](const std::vector<std::array<int64_t, 3>>& notes)
	{ return addNotes(client, "instrument", notes, {{"instrument", "testSynth"}, {"midiSends", chordSend()}}); };
	addSender({{0, 500, 80}});
	const auto muted = addSender({{0, 500, 20}});
	run(client, "channel.set", {{"channel", muted.second}, {"mute", true}});
	const auto automated = addSender({{0, 500, 10}, {6000, 500, 110}});
	const Json lane =
		run(client, "automationLane.add", {{"track", automated.first}, {"target", {{"type", "mute"}}}}).at("lane");
	run(client, "automationPoint.add",
		{{"lane", lane.at("id")},
			{"points", {{{"position", 0}, {"value", 1}}, {{"position", ticks(4000)}, {"value", 0}}}}});
	run(client, "automationLane.set", {{"lane", lane.at("id")}, {"read", true}});
	// The last note of all.
	addNotes(client, "midi", {{9000, 500, 127}}, {{"midiPort", "dummy/out/Synth"}});
	waitForInstrument(client, instrument);

	const std::map<int, int> all{{40, 2}, {44, 1}, {47, 1}, {60, 2}, {64, 1}, {67, 1}, {80, 1}, {84, 1}, {87, 1},
		{110, 1}, {114, 1}, {117, 1}, {127, 1}};
	CHECK(playedNoteOns(rig, 127) == all);
	Json request = rig.exportRequest("mix", 12000);
	CHECK(rig.drive(run(client, "mixdown.export", request).at("job")).at("state") == "done");
	CHECK(noteOns(rig, 127) == all);
	request["name"] = "alone";
	request["channels"] = {instrument};
	request["processing"] = "completeSignalPath";
	CHECK(rig.drive(run(client, "mixdown.export", request).at("job")).at("state") == "done");
	CHECK(noteOns(rig, 127) == all);

	const Json job = run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}).at("job");
	// The mute of an instrument track counts in this render, so it is locked too.
	CHECK_THAT(reject(client, "channel.set", {{"channel", muted.second}, {"mute", false}}),
		ContainsSubstring("being rendered"));
	rig.drive(job);
	CHECK(noteOns(rig, 127) == all);
	run(client, "track.unfreeze", {{"tracks", {track}}});
	waitForInstrument(client, instrument);

	// With only the instrument's track soloed, neither playback nor an export has what the others send.
	run(client, "channel.set", {{"channel", instrument}, {"solo", true}});
	const std::map<int, int> own{{60, 2}, {64, 1}, {67, 1}};
	CHECK(playedNoteOns(rig, 67) == own);
	CHECK(rig.drive(run(client, "mixdown.export", rig.exportRequest("solo", 12000)).at("job")).at("state") == "done");
	CHECK(noteOns(rig, 67) == own);
}

TEST_CASE("a render leaves out MIDI sends and drum sounds to an external instrument whose audio reaches their track",
	"[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	const ObjectId instrument = rig.addInstrumentTrack("Synth");
	const ObjectId ownTrack = rig.lastTrack;
	run(client, "channel.set", {{"channel", instrument}, {"midiSends", chordSend()}});
	const Json settings = {{"instrument", "testSynth"}, {"midiSends", chordSend()}};
	const auto [keyedTrack, keyed] = addNotes(client, "instrument", {{0, 500, 80}}, settings);
	const auto [otherTrack, other] = addNotes(client, "instrument", {{0, 500, 90}}, settings);
	// The three share a drum map, whose sound of pitch 38 plays to the port, and that of 36 to another one.
	const Json map = run(client, "drumMap.add",
		{{"sounds",
			Json::array(
				{{{"pitch", 38}, {"output", "dummy/out/Synth"}}, {{"pitch", 36}, {"output", "dummy/out/Second"}}})}})
						 .at("map")
						 .at("id");
	for (const ObjectId track : {ownTrack, keyedTrack, otherTrack})
	{
		run(client, "track.set", {{"track", track}, {"drumMap", map}});
		const Json part =
			run(client, "midiPart.add", {{"track", track}, {"position", ticks(24000)}, {"length", ticks(1000)}});
		run(client, "note.add",
			{{"part", part.at("part").at("id")},
				{"notes",
					{{{"position", 0}, {"length", ticks(500)}, {"pitch", 38}, {"velocity", 0.5}},
						{{"position", 0}, {"length", ticks(500)}, {"pitch", 36}, {"velocity", 0.5}}}}});
	}
	Project project = projectFromJson(run(client, "project.get"));
	SideChainSource source;
	source.channel = instrument;
	project.channels.at(keyed).instrumentSideChain.push_back(source);
	HardwarePorts ports;
	ports.instruments["Synth"] = "dummy/out/Synth";
	REQUIRE(playThroughInstruments(project, {instrument}, ports));
	// It would play on the sender's own instrument. The others' sends stay, and the instrument's own merges with it.
	CHECK(!project.channels.at(keyed).midiSends.slots[0].on);
	CHECK(project.channels.at(other).midiSends.slots[0].on);
	CHECK(project.channels.at(instrument).midiSends.slots[0].on);
	const auto snapshot = compile(project, 0);
	for (const RenderChannel& channel : snapshot->channels)
	{
		CAPTURE(channel.id, keyed, other, instrument);
		const int output = channel.midiSendOutputs[0];
		CHECK((output >= 0) == (channel.id == other));
		if (output >= 0)
			CHECK(snapshot->channels.at(static_cast<size_t>(output)).id == instrument);
		CHECK(channel.midiSends.slots[0].followsMute == (channel.id == other));
		// The drum sound goes with the send: to the instrument from the other track, on the instrument's own track
		// with its output, and not at all where it would play on the track's own instrument. The sound that plays to
		// another port stays on all three.
		std::map<int, std::vector<std::string>> played;
		for (const RenderNote& note : channel.notes)
			if (note.start >= 24000)
				played[note.pitch].push_back(note.output > 0 ? channel.soundOutputs.at(note.output - 1) : "");
		std::map<int, std::vector<std::string>> expected{{36, {"dummy/out/Second"}}};
		if (channel.id != keyed)
			expected[38] = {channel.id == other ? std::to_string(instrument) : ""};
		CHECK(played == expected);
	}
}

TEST_CASE(
	"exports follow a track loop also when MIDI tracks play into an external instrument's device", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	const ObjectId instrument = rig.addInstrumentTrack("Synth"); // plays note 60 from 0 to 500
	waitForInstrument(client, instrument);
	const Json part = run(client, "project.get").at("midiParts").at(0).at("id");
	run(client, "editor.open", {{"editor", "window"}, {"parts", {part}}});
	run(client, "editor.set",
		{{"editor", "window"}, {"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", ticks(400000)}});
	// The loop starts anew with the project's cycle.
	run(client, "transport.set", {{"left", 3000}, {"right", 480000}, {"cycle", true}});
	// The last note of all, through the instrument's track.
	addNotes(client, "midi", {{4000, 200, 127}}, {{"output", instrument}});
	const auto exported = [&](const std::string& name, const Json& more)
	{
		Json request = rig.exportRequest(name, 5000);
		request.update(more);
		rig.forget();
		CHECK(rig.drive(run(client, "mixdown.export", request).at("job")).at("state") == "done");
		return noteOns(rig, 127);
	};
	const Json path = {{"channels", {instrument}}, {"processing", "completeSignalPath"}};
	// At 0 and, as the loop starts anew there, at the cycle's start. The next ones are seconds
	// later, as the render plays on until its job has the last return.
	CHECK(exported("loop", Json::object()) == std::map<int, int>{{60, 2}, {127, 1}});
	CHECK(exported("loop path", path) == std::map<int, int>{{60, 2}, {127, 1}});
	addNotes(client, "midi", {{0, 500, 70}}, {{"midiPort", "dummy/out/Synth"}});
	CHECK(exported("routed", Json::object()) == std::map<int, int>{{60, 2}, {70, 1}, {127, 1}});
	CHECK(exported("routed path", path) == std::map<int, int>{{60, 2}, {70, 1}, {127, 1}});
}

TEST_CASE("renders of an external instrument hold the drum sounds that play to its device", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	const ObjectId instrument = rig.addInstrumentTrack("Synth"); // plays note 60
	const ObjectId track = rig.lastTrack;
	waitForInstrument(client, instrument);
	// The sound of pitch 38 plays to Synth, the later one of pitch 36 to the track's own port.
	const ObjectId drums =
		addNotes(client, "midi", {{6000, 1000, 38}, {9000, 1000, 36}}, {{"midiPort", "dummy/out/Second"}}).first;
	const Json map = run(client, "drumMap.add",
		{{"track", drums}, {"sounds", Json::array({{{"pitch", 38}, {"output", "dummy/out/Synth"}}})}})
						 .at("map")
						 .at("id");
	const std::map<int, int> all{{38, 1}, {60, 1}};
	CHECK(rig.drive(run(client, "mixdown.export", rig.exportRequest("mix", 12000)).at("job")).at("state") == "done");
	CHECK(noteOns(rig, 38) == all);

	// A freeze goes to the end of the sound's last note, and locks it meanwhile.
	const Json job = run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}).at("job");
	CHECK_THAT(
		reject(client, "drumMap.set", {{"map", map}, {"sounds", Json::array({{{"pitch", 38}, {"output", ""}}})}}),
		ContainsSubstring("being rendered"));
	CHECK_THAT(reject(client, "track.set", {{"track", drums}, {"drumMap", 0}}), ContainsSubstring("being rendered"));
	rig.drive(job);
	CHECK(noteOns(rig, 38) == all);
	const Json project = run(client, "project.get");
	for (const Json& each : project.at("tracks"))
		if (each.at("id") == track)
			CHECK(each.at("frozen").at("length") == 7000);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("a track preset with another instrument starts it without the external instrument's bypass", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.engine.setRenderPluginFactory(
		[](const std::string& plugin, uint32_t channels,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin.rfind("test:", 0) == 0)
				return gnubase::testformat::createTestPlugin(plugin, host);
			return processors::BuiltinFactory(channels).create(plugin, host);
		});
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:synth";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.synth";
	descriptor.name = "GNUbase Test synth";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"instrument"};
	rig.engine.pluginManager().noteLoaded({descriptor.id, "", "GNUbase"}, descriptor);
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addInstrument("Other", {rig.inputs[2], rig.inputs[3]});

	const std::string preset = GENERATE("test:synth", "externalInstrument:Other", "externalInstrument:Synth");
	CAPTURE(preset);
	const Json source = run(client, "track.add", {{"type", "instrument"}});
	run(client, "channel.set", {{"channel", source.at("channel").at("id")}, {"instrument", preset}});
	run(client, "track.savePreset", {{"tracks", {source.at("track").at("id")}}, {"name", "Sound"}});
	run(client, "track.remove", {{"track", source.at("track").at("id")}});

	const ObjectId channel = rig.addInstrumentTrack("Synth");
	waitForInstrument(client, channel);
	run(client, "instrument.setBypass", {{"channel", channel}, {"bypass", true}});
	run(client, "track.loadPreset", {{"tracks", {rig.lastTrack}}, {"name", "Sound"}});
	waitForInstrument(client, channel);

	const Json project = run(client, "project.get");
	const auto loaded = std::find_if(project.at("channels").begin(), project.at("channels").end(),
		[channel](const Json& each) { return each.at("id") == channel; });
	REQUIRE(loaded != project.at("channels").end());
	CHECK(loaded->at("instrument") == preset);
	// The same instrument keeps its bypass.
	CHECK(loaded->at("instrumentBypass") == (preset == "externalInstrument:Synth"));
	if (preset == "test:synth")
	{
		const std::vector<float> played = rig.play();
		CHECK(std::any_of(played.begin(), played.end(), [](float sample) { return sample != 0.0f; }));
	}
}

TEST_CASE("renders that play a project of their own have the automation of hosted plugins", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.engine.setRenderPluginFactory(
		[](const std::string& plugin, uint32_t channels,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin.rfind("test:", 0) == 0)
				return gnubase::testformat::createTestPlugin(plugin, host);
			return processors::BuiltinFactory(channels).create(plugin, host);
		});
	for (const std::string name : {"gain", "sidechain"})
	{
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = "test:" + name;
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test." + name;
		descriptor.name = "GNUbase Test " + name;
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {"audio-effect"};
		rig.engine.pluginManager().noteLoaded({descriptor.id, "", "GNUbase"}, descriptor);
	}

	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	const ObjectId source = rig.addTrack();
	run(client, "channel.set", {{"channel", source}, {"output", 0}});
	const ObjectId instrument = rig.addInstrumentTrack("Synth");
	const ObjectId track = rig.lastTrack;
	waitForInstrument(client, instrument);
	// The instrument's track has the source's ramp from a plugin that adds its side-chain input, as the hardware
	// returns nothing in a render of the track alone, and after it the plugin with the automation.
	const Json adder =
		run(client, "plugin.insert", {{"channel", instrument}, {"plugin", "test:sidechain"}}).at("slot").at("id");
	waitForPlugin(client, adder);
	run(client, "plugin.set",
		{{"slot", adder},
			{"sideChain", Json::array({{{"input", 0}, {"channel", source}, {"level", 0.0}, {"preFader", true}}})}});
	const Json slot =
		run(client, "plugin.insert", {{"channel", instrument}, {"plugin", "test:gain"}}).at("slot").at("id");
	waitForPlugin(client, slot);
	// The engine tells the document the plugin's parameters once it is made.
	const auto listed = [&]
	{
		run(client, "audio.updatePlugins");
		const Json list = run(client, "parameter.list", {{"channel", instrument}}).at("parameters");
		return std::any_of(
			list.begin(), list.end(), [](const Json& parameter) { return parameter.value("name", "") == "Gain"; });
	};
	REQUIRE(Rig::waitUntil(listed));
	// Its gain is 0 dB without the lane, and up to frame 250, so the settings it has live don't pass for the lane.
	const Json lane = run(client, "automationLane.add",
		{{"track", track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 1}}}})
						  .at("lane")
						  .at("id");
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", ticks(250)}, {"value", -12.0}, {"shape", "step"}}}}});
	run(client, "automationLane.set", {{"lane", lane}, {"read", true}});
	const double gain = std::pow(10.0, -12.0 / 20.0);

	// How loud the file has the ramp.
	const auto level = [](const Json& path)
	{
		const gnubase::test::Audio file = gnubase::test::readWav(std::filesystem::u8path(path.get<std::string>()));
		return static_cast<double>(file.samples.at(static_cast<size_t>(file.channels) * 400)) / ramp(400);
	};
	const auto exported = [&](const std::string& name, const Json& more)
	{
		Json request = rig.exportRequest(name, 12000);
		request.update(more);
		const Json job = rig.drive(run(client, "mixdown.export", request).at("job"));
		return level(job.at("result").at("files").at(0).at("path"));
	};
	run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json event = run(client, "arranger.add", {{"position", 0}, {"end", 12000}}).at("event").at("id");
	run(client, "arranger.setChain", {{"addEvents", {event}}});
	const Json chain = run(client, "arranger.get").at("chain");
	// Without and with a note that goes to the instrument's device past its track.
	for (const bool routed : {false, true})
	{
		CAPTURE(routed);
		if (routed)
			addNotes(client, "midi", {{0, 500, 70}}, {{"midiPort", "dummy/out/Synth"}});
		const std::string name = routed ? "routed " : "plain ";
		CHECK_THAT(exported(name + "mix", Json::object()), WithinAbs(gain, 1e-4));
		CHECK_THAT(exported(name + "chain", {{"arrangerChains", {chain}}}), WithinAbs(gain, 1e-4));
		CHECK_THAT(exported(name + "path", {{"channels", {instrument}}, {"processing", "completeSignalPath"}}),
			WithinAbs(gain, 1e-4));
		for (const char* processing : {"channelSettings", "completeSignalPath"})
		{
			CAPTURE(processing);
			const Json job = rig.drive(
				run(client, "track.renderInPlace", {{"tracks", {track}}, {"processing", processing}}).at("job"));
			const Json id = job.at("result").at("media").at(0);
			const Json project = run(client, "project.get");
			for (const Json& media : project.at("media"))
				if (media.at("id") == id)
					CHECK_THAT(level(media.at("path")), WithinAbs(gain, 1e-4));
			run(client, "history.undo");
			waitForInstrument(client, instrument);
			waitForPlugin(client, adder);
			waitForPlugin(client, slot);
		}
		rig.drive(run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}).at("job"));
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == track)
				CHECK_THAT(level(each.at("frozen").at("path")), WithinAbs(gain, 1e-4));
		run(client, "track.unfreeze", {{"tracks", {track}}});
		waitForInstrument(client, instrument);
		waitForPlugin(client, adder);
		waitForPlugin(client, slot);
	}
}
#endif

TEST_CASE("nothing new plays into an external instrument's device while its track renders", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	const ObjectId instrument = rig.addInstrumentTrack("Synth");
	const ObjectId track = rig.lastTrack;
	waitForInstrument(client, instrument);
	const auto [drums, channel] = addNotes(client, "midi", {{0, 500, 38}}, Json::object());
	const Json map =
		run(client, "drumMap.add", {{"sounds", Json::array({{{"pitch", 38}, {"output", "dummy/out/Synth"}}})}})
			.at("map")
			.at("id");
	const Json job = run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}).at("job");
	for (const Json& routing : {Json{{"output", instrument}}, Json{{"midiPort", "dummy/out/Synth"}},
			 Json{{"device", "Rack"}}, Json{{"midiSends", chordSend()}}})
	{
		CAPTURE(routing.dump());
		Json parameters = routing;
		parameters["channel"] = channel;
		CHECK_THAT(reject(client, "channel.set", parameters), ContainsSubstring("being rendered"));
	}
	CHECK_THAT(reject(client, "track.set", {{"track", drums}, {"drumMap", map}}), ContainsSubstring("being rendered"));
	// Another device isn't the render's.
	run(client, "channel.set", {{"channel", channel}, {"midiPort", "dummy/out/Second"}});
	CHECK(rig.drive(job).at("state") == "done");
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

TEST_CASE("an export through external hardware clocks and timecodes the sync destinations it drives", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	waitForInstrument(client, rig.addInstrumentTrack("Synth"));
	// The destinations that hardware follows the project's clock on: the output port of the MIDI device that the
	// external instrument plays, which the test listens to.
	run(client, "sync.set",
		{{"midiClock", {{"ports", {"dummy/out/Synth"}}}}, {"mtc", {{"ports", {"dummy/out/Synth"}}}}});
	// A block takes the settings over before the export, so that it doesn't depend on the render connecting before the
	// live engine plays one.
	run(client, "audio.render", {{"frames", 64}});
	rig.forget();

	// One second of the project: two quarter notes at 120 BPM, and a clock every 1000 frames.
	const Json job = run(client, "mixdown.export", rig.exportRequest("clock", 48000)).at("job");
	REQUIRE(rig.drive(job).at("state") == "done");
	// The render's last messages leave with the device's blocks after it ended, once it let go of them.
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 64}});
			return Rig::count(rig.taken(), 0xFC) != 0;
		}));
	const std::vector<std::vector<int>> received = rig.taken();
	// The render starts at the project's start: the Song Position Pointer of the sixteenth there, and Start.
	REQUIRE(Rig::sppValues(received) == std::vector<int>{0});
	const size_t start = Rig::indexOf(received, 0xFA);
	REQUIRE(start < received.size());
	// Stop at the render's end, after the clocks of the range.
	const size_t stop = Rig::indexOf(received, 0xFC);
	REQUIRE(stop < received.size());
	CHECK(start < stop);
	// Clocks every 1000 frames, from the render's first frame on: 97 of them in its 96256 frames, and at least the 49
	// that the range's own second has, as the device may play up to its buffer of a second more of them before the
	// render lets go.
	CHECK(Rig::countBetween(received, start, stop, 0xF8) >= 49);
	CHECK(Rig::countBetween(received, start, stop, 0xF8) <= 97);
	// MIDI timecode runs along with it: the full frame that positions a receiver, then the quarter frames of the
	// render at the project's frame rate.
	CHECK(std::any_of(received.begin(), received.begin() + static_cast<std::ptrdiff_t>(stop),
		[](const std::vector<int>& bytes)
		{
			// MTC's full frame: F0 7F 7F 01 01, the time and F7.
			return bytes.size() == 10 && bytes[0] == 0xF0 && bytes[1] == 0x7F && bytes[2] == 0x7F && bytes[3] == 0x01 &&
				bytes[4] == 0x01;
		}));
	CHECK(Rig::countBetween(received, start, stop, 0xF1) >= 90);
}

TEST_CASE("an export through external hardware drives the destinations the settings gave it before its first block",
	"[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	waitForInstrument(client, rig.addInstrumentTrack("Synth"));
	// No block of the live engine plays between the settings and the export, and none takes them over while the render
	// does: the render takes them over at its first block if it connected before one (#3334). Its clocks reach the
	// port and its Stop ends them all the same.
	run(client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Synth"}}}}});
	rig.forget();

	const Json job = run(client, "mixdown.export", rig.exportRequest("taken", 48000)).at("job");
	const Json ended = rig.drive(job);
	REQUIRE(ended.at("state") == "done");
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 64}});
			return Rig::count(rig.taken(), 0xFC) != 0;
		}));
	const std::vector<std::vector<int>> received = rig.taken();
	const size_t start = Rig::indexOf(received, 0xFA);
	const size_t stop = Rig::indexOf(received, 0xFC);
	const int clocks = start < stop ? Rig::countBetween(received, start, stop, 0xF8) : -1;
	INFO("the job ended as " << ended.dump() << "; Start at " << start << " and Stop at " << stop << " of "
							 << received.size() << " messages, " << clocks
							 << " clocks between them: " << rig.described());
	REQUIRE(start < stop);
	// One every 1000 frames at the project's 120 BPM: at least the 49 that the range's own second has, and at most the
	// 97 of the render's 96256 frames, as the device may play up to its buffer of a second more of them before the
	// render lets go.
	CHECK(clocks >= 49);
	CHECK(clocks <= 97);
}

TEST_CASE("an export through external hardware stops the clock on the ports it drove", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	waitForInstrument(client, rig.addInstrumentTrack("Synth"));
	// The port that the settings name while the export plays, and that it never drives: what arrives there is what
	// went to a port that the render didn't play through.
	std::mutex mutex;
	std::vector<std::vector<int>> named;
	const std::unique_ptr<gnubase::midi::Input> listening = rig.backend->openInput("Second",
		[&mutex, &named](const gnubase::audio::MidiMessage& message, gnubase::HostTime /*time*/)
		{
			const std::scoped_lock lock(mutex);
			named.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
		});
	run(client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Synth"}}}}});
	// A block takes the settings over before the export, so that it doesn't depend on the render connecting before the
	// live engine plays one.
	run(client, "audio.render", {{"frames", 64}});
	rig.forget();

	const Json job = run(client, "mixdown.export", rig.exportRequest("driven", 48000)).at("job");
	// Three clocks say that the render connected and took the port over.
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 512}});
			return Rig::count(rig.taken(), 0xF8) >= 3;
		}));
	// While it plays, the settings name another port. No block of the live engine takes them over, so its clocks go on
	// to the one that it drove, and its Stop goes there too (#3334).
	run(client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Second"}}}}});
	REQUIRE(rig.drive(job).at("state") == "done");
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 64}});
			return Rig::count(rig.taken(), 0xFC) != 0;
		}));
	CHECK(Rig::count(rig.taken(), 0xFC) == 1);
	const std::scoped_lock lock(mutex);
	CHECK(named.empty());
}

TEST_CASE("an export through external hardware follows a tempo change with its clocks", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	waitForInstrument(client, rig.addInstrumentTrack("Synth"));
	run(client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Synth"}}}}});
	// A block takes the settings over before the export, so that it doesn't depend on the render connecting before the
	// live engine plays one.
	run(client, "audio.render", {{"frames", 64}});
	// The project plays its tempo track, where the change is: in fixed tempo mode the clocks would keep the project's
	// 120 BPM and the change would never reach them.
	run(client, "project.set", {{"tempoTrackActive", true}});
	// Halfway through the first of its two seconds, the tempo halves: a clock every 2000 frames from there on.
	run(client, "tempo.add", {{"position", gnubase::test::ticks(24000)}, {"bpm", 60.0}, {"ramp", false}});
	rig.forget();

	const Json job = run(client, "mixdown.export", rig.exportRequest("slower", 96000)).at("job");
	const Json ended = rig.drive(job);
	REQUIRE(ended.at("state") == "done");
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 64}});
			return Rig::count(rig.taken(), 0xFC) != 0;
		}));
	const std::vector<std::vector<int>> received = rig.taken();
	const size_t start = Rig::indexOf(received, 0xFA);
	const size_t stop = Rig::indexOf(received, 0xFC);
	const int clocks = start < stop ? Rig::countBetween(received, start, stop, 0xF8) : -1;
	INFO("the job ended as " << ended.dump() << "; Start at " << start << " and Stop at " << stop << " of "
							 << received.size() << " messages, " << clocks
							 << " clocks between them: " << rig.described());
	REQUIRE(start < stop);
	// Every 1000 frames up to the tempo change and every 2000 from there on: 85 clocks in the render's 144256 frames,
	// and at least the 61 that the range's own two seconds has, as the device may play up to its buffer of a second
	// more of them before the render lets go. A clock of the unchanged tempo would have made them at least 97, past
	// the limit: the two ranges don't overlap, so the count tells whether the change reached the clocks.
	CHECK(clocks >= 61);
	CHECK(clocks <= 85);
}

TEST_CASE("a render through external hardware keeps the live engine's clock off its destinations", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	waitForInstrument(client, rig.addInstrumentTrack("Synth"));
	run(client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Synth"}}}}});
	// The project plays elsewhere meanwhile, from one quarter note in, and its clock reaches the port.
	run(client, "transport.locate", {{"position", 24000}});
	run(client, "transport.play");
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 64}});
			return Rig::count(rig.taken(), 0xF8) >= 3;
		}));
	rig.forget();

	const Json job = run(client, "mixdown.export", rig.exportRequest("live", 48000)).at("job");
	REQUIRE(rig.drive(job).at("state") == "done");
	// The live engine starts afresh after the render.
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 64}});
			return Rig::count(rig.taken(), 0xFB) != 0;
		}));
	const std::vector<std::vector<int>> received = rig.taken();
	// The clock that ran until the render took over stops first, so that a receiver stands while the render positions
	// it: the Song Position Pointer of the project's start, and Start.
	const size_t handover = Rig::indexOf(received, 0xFC);
	const size_t start = Rig::indexOf(received, 0xFA);
	REQUIRE(handover < start);
	// Stop at the render's end, after the clocks of the range.
	const size_t stop = Rig::indexOf(received, 0xFC, start);
	REQUIRE(stop < received.size());
	// The render's own clocks, one every 1000 frames: those of the project that plays elsewhere meanwhile would have
	// made them more than the 97 of the render's 96256 frames.
	CHECK(Rig::countBetween(received, start, stop, 0xF8) >= 49);
	CHECK(Rig::countBetween(received, start, stop, 0xF8) <= 97);
	// And the live engine starts afresh after the render: the Song Position Pointer of where it plays, and Continue.
	const std::vector<int> pointers = Rig::sppValues(received);
	REQUIRE(pointers.size() == 2);
	CHECK(pointers.at(0) == 0);
	CHECK(pointers.at(1) != 0);
	CHECK(Rig::indexOf(received, 0xF2, stop) < Rig::indexOf(received, 0xFB, stop));
}

TEST_CASE("a cancelled export through external hardware stops the clock", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	waitForInstrument(client, rig.addInstrumentTrack("Synth"));
	run(client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Synth"}}}}});
	// A block takes the settings over before the export, so that it doesn't depend on the render connecting
	// before the live engine plays one.
	run(client, "audio.render", {{"frames", 64}});
	rig.forget();

	const Json job = run(client, "mixdown.export", rig.exportRequest("cancelled", 48000000)).at("job");
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 4096}});
			return Rig::count(rig.taken(), 0xF8) >= 3;
		}));
	run(client, "job.cancel", {{"job", job.at("id")}});
	CHECK(rig.drive(job).at("state") == "cancelled");
	REQUIRE(Rig::waitUntil(
		[&]
		{
			run(client, "audio.render", {{"frames", 64}});
			return Rig::count(rig.taken(), 0xFC) != 0;
		}));
	CHECK(Rig::count(rig.taken(), 0xFC) == 1);
}

TEST_CASE("a device that stops during an export through external hardware stops its clock", "[integration][realtime]")
{
	Rig rig;
	Client& client = rig.client;
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	rig.addFeed();
	waitForInstrument(client, rig.addInstrumentTrack("Synth"));
	run(client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Synth"}}}}});
	// A block takes the settings over before the export, so that it doesn't depend on the render connecting
	// before the live engine plays one.
	run(client, "audio.render", {{"frames", 64}});
	rig.forget();

	// The device plays by its own clock, so that it can stop while the export goes on.
	run(client, "audio.start");
	const Json job = run(client, "mixdown.export", rig.exportRequest("stopped", 48000000)).at("job");
	REQUIRE(Rig::waitUntil([&] { return Rig::count(rig.taken(), 0xFA) != 0; }));
	run(client, "audio.stop");
	// No block of the render ends its clock now: the destinations get its Stop all the same, once.
	REQUIRE(Rig::waitUntil([&] { return Rig::count(rig.taken(), 0xFC) != 0; }));
	CHECK(Rig::count(rig.taken(), 0xFC) == 1);
	const Json stopped = gnubase::test::waitForJob(client, job.at("id").get<uint64_t>());
	REQUIRE(stopped.at("state") == "failed");
	CHECK_THAT(stopped.at("error").get<std::string>(), ContainsSubstring("device stopped"));
}

TEST_CASE("an external instrument's settings are kept as a favorite and set up again from it", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	const Json unit = {{"name", "Synth"}};
	CHECK_THAT(
		reject(client, "externalInstrument.saveFavorite", unit), ContainsSubstring("no external instrument Synth"));
	CHECK_THAT(
		reject(client, "externalInstrument.applyFavorite", unit), ContainsSubstring("no external instrument favorite"));
	CHECK_THAT(reject(client, "externalInstrument.removeFavorite", unit),
		ContainsSubstring("no external instrument favorite"));
	rig.addInstrument("Synth", {rig.inputs[2], rig.inputs[3]});
	run(client, "externalInstrument.set",
		{{"name", "Synth"}, {"delay", 3.0}, {"returnGain", -6.0}, {"furtherReturns", Json::array({Json{"", ""}})}});
	const Json kept = run(client, "externalInstrument.saveFavorite", unit).at("instrument");
	CHECK(kept.at("delay") == 3.0);
	CHECK(kept.at("midiDevice") == "Rack");
	CHECK(kept.at("furtherReturns").size() == 1);
	CHECK(run(client, "externalInstrument.list").at("favorites") == Json::array({kept}));

	// Neither a change of the instrument nor its removal touches the favorite, which replaces the settings or sets the
	// instrument up again.
	run(client, "externalInstrument.set", {{"name", "Synth"}, {"returnPorts", {""}}, {"delay", 0.0}});
	CHECK(run(client, "externalInstrument.applyFavorite", unit).at("instrument") == kept);
	const auto instrument = [&client]
	{ return client.call("settings.get", {{"key", "audio.externalInstruments"}}).value; };
	CHECK(instrument().at("value").at("Synth").at("returnPorts") == kept.at("returnPorts"));
	CHECK(instrument().at("value").at("Synth").at("delay") == 3.0);
	run(client, "externalInstrument.remove", unit);
	CHECK(instrument().at("value").empty());
	run(client, "externalInstrument.applyFavorite", unit);
	CHECK(instrument().at("value").at("Synth").at("returnGain") == -6.0);
	CHECK(run(client, "externalInstrument.list").at("instruments").at(0).at("midiDevice") == "Rack");

	// Another engine on the same settings has it, until it is removed.
	Engine second(
		gnubase::audio::makeBackends(), rig.dir.path(), std::vector<std::unique_ptr<gnubase::midi::Backend>>{});
	Client other(second);
	CHECK(run(other, "externalInstrument.list").at("favorites") == Json::array({kept}));
	run(client, "externalInstrument.removeFavorite", unit);
	CHECK(run(client, "externalInstrument.list").at("favorites").empty());
	CHECK(run(client, "externalInstrument.list").at("instruments").size() == 1);
}
