// SPDX-License-Identifier: GPL-3.0-or-later
// MIDI output (#2173, reference manual p. 349): a MIDI track routed to a MIDI output port plays its events there, at
// the host times of their frames, through a queue the audio thread fills and a thread of its own empties.
#include "engine/audio/syncoutput.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr int64_t g_quarter = gnubase::time::g_ticksPerQuarter; // 24000 frames at 120 BPM and 48 kHz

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
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	// A note message as it arrived at the test port: its bytes and its host time.
	struct Arrived
	{
		std::vector<int> bytes;
		gnubase::HostTime time = 0;
		bool operator==(const Arrived& other) const { return bytes == other.bytes && time == other.time; }
	};

	// An engine with the dummy MIDI loopbacks "Synth" and "Drums", on the dummy device in blocks of 4096 frames, and
	// the notes that arrive at the loopbacks' inputs.
	struct Setup
	{
		Setup() : Setup(synth(), 4096) {}

		explicit Setup(int blockSize) : Setup(synth(), blockSize) {}

		explicit Setup(std::unique_ptr<gnubase::midi::DummyBackend> dummy, int blockSize = 4096)
			: backend(*dummy), engine(gnubase::audio::makeBackends(), {}, backends(std::move(dummy)))
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}});
			// These loopbacks observe outputs only; feeding their scheduled messages back into MIDI thru would
			// queue future input ahead of keyboard releases during offline rendering.
			for (const char* port : {"Synth", "Drums"})
				run(client, "midi.setPort", {{"backend", "dummy"}, {"id", port}, {"input", true}, {"visible", false}});
			input = backend.openInput("Synth", receive(arrived, &controls));
			drumsInput = backend.openInput("Drums", receive(drums, &drumsControls));
		}

		// Keeps the notes that arrive in into, and the controller messages in controlsInto if it is given.
		gnubase::midi::Receiver receive(std::vector<Arrived>& into, std::vector<std::vector<int>>* controlsInto)
		{
			return [this, &into, controlsInto](const gnubase::audio::MidiMessage& message, gnubase::HostTime time)
			{
				const auto status = message.bytes[0] & 0xF0;
				const std::scoped_lock lock(mutex);
				if (status == 0xB0 && controlsInto != nullptr)
					controlsInto->push_back({message.bytes[0], message.bytes[1], message.bytes[2]});
				else if (status == 0x80 || status == 0x90)
					into.push_back({{message.bytes[0], message.bytes[1]}, time});
			};
		}

		static std::unique_ptr<gnubase::midi::DummyBackend> synth()
		{
			auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
			dummy->addLoopback("Synth");
			dummy->addLoopback("Drums");
			return dummy;
		}

		static std::vector<std::unique_ptr<gnubase::midi::Backend>> backends(
			std::unique_ptr<gnubase::midi::DummyBackend> dummy)
		{
			std::vector<std::unique_ptr<gnubase::midi::Backend>> result;
			result.push_back(std::move(dummy));
			return result;
		}

		// A MIDI track with a part of notes ({position in ticks, length in ticks, pitch}), routed to the port.
		ObjectId midiTrack(const std::vector<std::vector<int64_t>>& notes, const Json& routing)
		{
			const Json added = run(client, "track.add", {{"type", "midi"}});
			const auto track = added.at("track").at("id").get<ObjectId>();
			const auto channel = added.at("channel").at("id").get<ObjectId>();
			const auto part =
				run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
					.at("part")
					.at("id")
					.get<ObjectId>();
			Json list = Json::array();
			for (const std::vector<int64_t>& note : notes)
				list.push_back({{"position", note[0]}, {"length", note[1]}, {"pitch", note[2]}, {"velocity", 0.5}});
			run(client, "note.add", {{"part", part}, {"notes", std::move(list)}});
			Json parameters = routing;
			parameters["channel"] = channel;
			run(client, "channel.set", parameters);
			return channel;
		}

		// Waits until count notes arrived at Synth, or at Drums, at most 10 s.
		std::vector<Arrived> wait(size_t count) { return waitFor(arrived, count); }
		std::vector<Arrived> waitForDrums(size_t count) { return waitFor(drums, count); }
		// The same for controller messages at Synth.
		std::vector<std::vector<int>> waitForControls(size_t count) { return waitFor(controls, count); }

		template <typename Messages> Messages waitFor(const Messages& messages, size_t count)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			for (;;)
			{
				{
					const std::scoped_lock lock(mutex);
					if (messages.size() >= count || std::chrono::steady_clock::now() > deadline)
						return messages;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		// Plays the first block and waits until count notes arrived; their times are relative to the first's.
		std::vector<Arrived> play(size_t count)
		{
			run(client, "audio.render", {{"frames", 64}}); // the new graph
			run(client, "transport.play");
			run(client, "audio.render", {{"frames", 4096}});
			std::vector<Arrived> result = wait(count);
			const gnubase::HostTime first = result.empty() ? 0 : result.front().time;
			for (Arrived& note : result)
				note.time -= first;
			return result;
		}

		// Renders a block; the host times before and after it.
		std::pair<gnubase::HostTime, gnubase::HostTime> render()
		{
			const gnubase::HostTime before = gnubase::hostTime();
			run(client, "audio.render", {{"frames", 4096}});
			return {before, gnubase::hostTime()};
		}

		void prefetch(const char* level)
		{
			run(client, "settings.set", {{"key", "audio.prefetch"}, {"value", level}});
			engine.waitForPrefetch(true);
		}

		// Plays on the running device until it played frames frames, then stops the transport and the device.
		void playRunning(int64_t frames)
		{
			run(client, "transport.play");
			run(client, "audio.start");
			const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
			while (run(client, "audio.get").at("position").get<int64_t>() < frames &&
				std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			run(client, "audio.stop");
			run(client, "transport.stop");
		}

		// The notes relative to the first one.
		static std::vector<Arrived> relative(std::vector<Arrived> notes)
		{
			const gnubase::HostTime first = notes.empty() ? 0 : notes.front().time;
			for (Arrived& note : notes)
				note.time -= first;
			return notes;
		}

		Json channel(ObjectId id)
		{
			const Json project = run(client, "project.get");
			for (const Json& found : project.at("channels"))
				if (found.at("id") == id)
					return found;
			return Json::object();
		}

		gnubase::midi::DummyBackend& backend;
		Engine engine;
		Client client{engine};
		std::mutex mutex;
		std::vector<Arrived> arrived;
		std::vector<Arrived> drums;
		std::vector<std::vector<int>> controls;      // the controller messages that arrived at Synth, their three bytes
		std::vector<std::vector<int>> drumsControls; // and at Drums
		std::unique_ptr<gnubase::midi::Input> input; // close before the engine's backend goes
		std::unique_ptr<gnubase::midi::Input> drumsInput;
	};

	Json toSynth()
	{
		return {{"midiPort", "dummy/out/Synth"}};
	}
}

TEST_CASE("a MIDI track routed to a MIDI output port plays its notes there at their frames' times", "[integration]")
{
	Setup setup;
	Json routing = toSynth();
	routing["midiChannel"] = 2; // the notes follow the track's MIDI channel
	// Frames 0 to 1500 and 750 to 1500: at 48 kHz 15.625 ms apart.
	setup.midiTrack({{0, g_quarter / 16, 60}, {g_quarter / 32, g_quarter / 32, 64}}, routing);
	const std::vector<Arrived> arrived = setup.play(4);
	const std::vector<Arrived> expected = {
		{{0x92, 60}, 0}, {{0x92, 64}, 15625000}, {{0x82, 60}, 31250000}, {{0x82, 64}, 31250000}};
	CHECK(arrived == expected);
}

TEST_CASE(
	"quitting during playback ends the notes and pedals held on a MIDI output port before it closes", "[integration]")
{
	// Read once the engine is gone, and the thread that sends with it.
	std::vector<std::vector<int>> arrived;
	std::vector<gnubase::HostTime> times;
	std::unique_ptr<gnubase::midi::Input> input;
	{
		Setup setup;
		Client& client = setup.client;
		setup.midiTrack({{0, 2 * g_quarter, 60}, {0, g_quarter / 16, 64}}, toSynth());
		const ObjectId part = run(client, "project.get").at("midiParts")[0].at("id").get<ObjectId>();
		run(client, "controller.add",
			{{"part", part},
				{"controllers",
					{{{"position", g_quarter / 32}, {"number", 64}, {"value", 1.0}},
						{{"position", 3 * g_quarter}, {"number", 64}, {"value", 0.0}}}}});
		input = setup.backend.openInput("Synth",
			[&arrived, &times](const gnubase::audio::MidiMessage& message, gnubase::HostTime time)
			{
				arrived.push_back({message.bytes[0], message.bytes[1], message.bytes[2]});
				times.push_back(time);
			});
		run(client, "audio.render", {{"frames", 64}}); // the new graph
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 4096}});
	}
	REQUIRE(arrived.size() == 6);
	CHECK(arrived[3] == std::vector<int>{0x80, 64, arrived[3][2]});
	CHECK(arrived[4] == std::vector<int>{0x80, 60, 64});
	CHECK(arrived[5] == std::vector<int>{0xB0, 64, 0});
	// Later than the last message by more than a timer tick, as ports that schedule by time may swap what is due at
	// the same time.
	CHECK(times[4] - times[3] >= 10000000);
	CHECK(times[5] - times[3] >= 10000000);
}

TEST_CASE("a MIDI track on a MIDI output port heard again after a move is chased there", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({}, toSynth());
	const Json project = run(setup.client, "project.get");
	ObjectId track = 0;
	for (const Json& item : project.at("tracks"))
		if (item.at("channel") == channel)
			track = item.at("id").get<ObjectId>();
	REQUIRE(track != 0);
	ObjectId part = 0;
	for (const Json& item : project.at("midiParts"))
		if (item.at("track") == track)
			part = item.at("id").get<ObjectId>();
	REQUIRE(part != 0);
	run(setup.client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", 0}, {"type", "program"}, {"number", 9}},
					{{"position", 0}, {"number", 1}, {"value", 1.0}}}}});
	run(setup.client, "audio.render", {{"frames", 64}}); // the graph with the channel's state
	run(setup.client, "track.set", {{"track", track}, {"enabled", false}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}}); // playback ran while it was disabled
	run(setup.client, "track.set", {{"track", track}, {"enabled", true}});
	run(setup.client, "audio.render", {{"frames", 4096}});
	CHECK(setup.waitForControls(1) == std::vector<std::vector<int>>{{0xB0, 1, 127}});
}

TEST_CASE("a MIDI track enabled and moved to another MIDI output port in one change is chased there", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({}, {{"midiPort", "dummy/out/Drums"}});
	const Json project = run(setup.client, "project.get");
	ObjectId track = 0;
	for (const Json& item : project.at("tracks"))
		if (item.at("channel") == channel)
			track = item.at("id").get<ObjectId>();
	REQUIRE(track != 0);
	ObjectId part = 0;
	for (const Json& item : project.at("midiParts"))
		if (item.at("track") == track)
			part = item.at("id").get<ObjectId>();
	REQUIRE(part != 0);
	run(setup.client, "controller.add",
		{{"part", part}, {"controllers", {{{"position", 0}, {"number", 1}, {"value", 1.0}}}}});
	run(setup.client, "audio.render", {{"frames", 64}}); // the graph with the channel's state
	run(setup.client, "track.set", {{"track", track}, {"enabled", false}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}}); // playback ran while it was disabled
	setup.engine.renderAcrossNextGraph(4096);
	run(setup.client, "history.transaction",
		{{"description", "Enable and move"},
			{"commands",
				{{{"command", "track.set"}, {"parameters", {{"track", track}, {"enabled", true}}}},
					{{"command", "channel.set"},
						{"parameters", {{"channel", channel}, {"midiPort", "dummy/out/Synth"}}}}}}});
	run(setup.client, "audio.render", {{"frames", 4096}});
	CHECK(setup.waitForControls(1) == std::vector<std::vector<int>>{{0xB0, 1, 127}});
	const std::scoped_lock lock(setup.mutex);
	CHECK(setup.drumsControls.empty()); // the port from before gets nothing, also from the block in flight
}

TEST_CASE("a MIDI send plays to a MIDI output port beside the track's output", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, g_quarter / 16, 60}}, {{"midiPort", "dummy/out/Drums"}});
	run(setup.client, "channel.set",
		{{"channel", channel}, {"midiChannel", 2},
			{"midiSends", {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}}}});
	const std::vector<Arrived> sent = setup.play(6);
	const std::vector<Arrived> expected = {{{0x92, 60}, 0}, {{0x92, 64}, 0}, {{0x92, 67}, 0}, {{0x82, 60}, 31250000},
		{{0x82, 64}, 31250000}, {{0x82, 67}, 31250000}};
	CHECK(sent == expected);
	const std::vector<Arrived> own = setup.waitForDrums(2);
	REQUIRE(own.size() == 2);
	CHECK(own[0].bytes == std::vector<int>{0x92, 60});
	CHECK(own[1].bytes == std::vector<int>{0x82, 60});
}

TEST_CASE("a MIDI send's port output survives undo and project files and clears with its effect", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({}, {});
	const Json send = {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}};
	run(setup.client, "channel.set", {{"channel", channel}, {"midiSends", send}});
	const Json before = run(setup.client, "project.get");
	CHECK(setup.channel(channel).at("midiSends").at("slots")[0].at("output") == "dummy/out/Synth");
	run(setup.client, "history.undo");
	CHECK(setup.channel(channel).at("midiSends").at("slots")[0].at("output") == 0);
	run(setup.client, "history.redo");
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "sends.dawproject").u8string();
	run(setup.client, "project.save", {{"path", file}});
	run(setup.client, "project.new");
	run(setup.client, "project.load", {{"path", file}});
	CHECK(run(setup.client, "project.get").at("channels") == before.at("channels"));
	run(setup.client, "channel.set", {{"channel", channel}, {"midiSends", {{"slots", {{{"effect", ""}}}}}}});
	CHECK(setup.channel(channel).at("midiSends").at("slots")[0].at("output") == 0);
	CHECK_THAT(reject(setup.client, "channel.set",
				   {{"channel", channel}, {"midiSends", {{"slots", {{{"output", "dummy/out/Synth"}}}}}}}),
		ContainsSubstring("without an effect"));
}

TEST_CASE("a MIDI send leaving a port ends its notes there and keeps another source's notes", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, 2 * g_quarter, 60}}, {});
	const Json send = {{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}};
	run(setup.client, "channel.set", {{"channel", channel}, {"midiSends", {{"slots", {send}}}}});
	SECTION("switched off")
	{
		REQUIRE(setup.play(3).size() == 3);
		run(setup.client, "channel.set", {{"channel", channel}, {"midiSends", {{"slots", {{{"on", false}}}}}}});
	}
	SECTION("rerouted")
	{
		REQUIRE(setup.play(3).size() == 3);
		run(setup.client, "channel.set",
			{{"channel", channel}, {"midiSends", {{"slots", {{{"output", "dummy/out/Drums"}}}}}}});
	}
	SECTION("bypassed while another track holds the root")
	{
		setup.midiTrack({{0, 2 * g_quarter, 60}}, toSynth());
		REQUIRE(setup.play(4).size() == 4);
		run(setup.client, "channel.set", {{"channel", channel}, {"midiSends", {{"bypass", true}}}});
		setup.render();
		const std::vector<Arrived> arrived = setup.wait(6);
		REQUIRE(arrived.size() == 6);
		CHECK(arrived[4].bytes == std::vector<int>{0x80, 64});
		CHECK(arrived[5].bytes == std::vector<int>{0x80, 67});
		return;
	}
	setup.render();
	const std::vector<Arrived> arrived = setup.wait(6);
	REQUIRE(arrived.size() == 6);
	CHECK(arrived[3].bytes == std::vector<int>{0x80, 60});
	CHECK(arrived[4].bytes == std::vector<int>{0x80, 64});
	CHECK(arrived[5].bytes == std::vector<int>{0x80, 67});
}

TEST_CASE("MIDI sends to a port follow Pre and mute and carry controllers", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({}, {});
	bool pre = false;
	SECTION("after the modifiers")
	{
	}
	SECTION("before the modifiers")
	{
		pre = true;
	}
	run(setup.client, "channel.set",
		{{"channel", channel}, {"modifiers", {{"transpose", 12}}},
			{"midiSends", {{"pre", pre}, {"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}}}});
	run(setup.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 0}, {"bytes", {0x90, 60, 100}}}, {{"position", 0}, {"bytes", {0xB0, 1, 80}}}}}});
	setup.render();
	const std::vector<Arrived> arrived = setup.wait(3);
	REQUIRE(arrived.size() == 3);
	CHECK(arrived[0].bytes == std::vector<int>{0x90, pre ? 60 : 72});
	const auto controls = setup.waitForControls(1);
	CHECK(controls == std::vector<std::vector<int>>{{0xB0, 1, 80}});
	run(setup.client, "channel.set", {{"channel", channel}, {"mute", true}});
	setup.render();
	const std::vector<Arrived> muted = setup.wait(6);
	REQUIRE(muted.size() == 6);
	CHECK(muted[3].bytes == std::vector<int>{0x80, pre ? 60 : 72});
}

TEST_CASE("a rerouted MIDI send cannot end another source's notes on its new port", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, 2 * g_quarter, 60}}, {});
	setup.midiTrack({{0, 2 * g_quarter, 60}, {g_quarter / 4, g_quarter, 99}}, {{"midiPort", "dummy/out/Drums"}});
	run(setup.client, "channel.set",
		{{"channel", channel},
			{"midiSends", {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}}}});
	REQUIRE(setup.play(3).size() == 3);
	REQUIRE(setup.waitForDrums(1).size() == 1);
	run(setup.client, "channel.set",
		{{"channel", channel}, {"midiSends", {{"slots", {{{"output", "dummy/out/Drums"}}}}}}});
	setup.render();
	// This note starts after the reroute and after any old note-offs in the sender's queue.
	const std::vector<Arrived> arrived = setup.waitForDrums(2);
	REQUIRE(arrived.size() == 2);
	CHECK(arrived[0].bytes == std::vector<int>{0x90, 60});
	CHECK(arrived[1].bytes == std::vector<int>{0x90, 99});
}

TEST_CASE("mute automation ends a MIDI port send's notes at its sample", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, g_quarter, 60}}, {});
	run(setup.client, "channel.set",
		{{"channel", channel},
			{"midiSends", {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}}}});
	const Json lane = run(setup.client, "automationLane.add",
		{{"track", setup.channel(channel).at("track")}, {"target", {{"type", "mute"}}}})
						  .at("lane")
						  .at("id");
	run(setup.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0}}, {{"position", g_quarter / 16}, {"value", 1}}}}});
	run(setup.client, "automationLane.set", {{"lane", lane}, {"read", true}});
	const std::vector<Arrived> arrived = setup.play(6);
	REQUIRE(arrived.size() == 6);
	for (size_t i = 3; i < arrived.size(); ++i)
	{
		CHECK(arrived[i].bytes[0] == 0x80);
		CHECK(arrived[i].time == 31250000);
	}
}

TEST_CASE("MIDI sends to the track's own MIDI output port send controllers once", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({}, toSynth());
	run(setup.client, "channel.set",
		{{"channel", channel},
			{"midiSends", {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}}}});
	run(setup.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 0}, {"bytes", {0x90, 60, 100}}}, {{"position", 0}, {"bytes", {0xB0, 1, 80}}},
					{{"position", 2000}, {"bytes", {0x80, 60, 0}}}}}});
	setup.render();
	REQUIRE(setup.wait(8).size() == 8); // the original note and the send's three-note chord
	CHECK(setup.waitForControls(1) == std::vector<std::vector<int>>{{0xB0, 1, 80}});
}

TEST_CASE("an instrument track sends to a MIDI output port without playing the send on its instrument", "[integration]")
{
	Setup setup;
	const Json added = run(setup.client, "track.add", {{"type", "instrument"}});
	const Json channel = added.at("channel").at("id");
	run(setup.client, "channel.set",
		{{"channel", channel}, {"instrument", "testSynth"},
			{"midiSends", {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}}}});
	run(setup.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 0}, {"bytes", {0x90, 60, 100}}}, {{"position", 2000}, {"bytes", {0x80, 60, 0}}}}}});
	setup.render();
	REQUIRE(setup.wait(6).size() == 6);
	const Json captured = run(setup.client, "midi.capture").at("captured");
	REQUIRE(captured.size() == 2);
	CHECK(captured[0].at("bytes")[1] == 60);
	CHECK(captured[1].at("bytes")[1] == 60);
}

TEST_CASE("MIDI port sends are deterministic across processing thread counts", "[integration]")
{
	const auto played = [](int threads)
	{
		Setup setup;
		run(setup.client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		for (const int pitch : {60, 72})
		{
			const ObjectId channel = setup.midiTrack({{0, g_quarter / 16, pitch}}, {});
			run(setup.client, "channel.set",
				{{"channel", channel},
					{"midiSends", {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Synth"}}}}}}});
		}
		return setup.play(12);
	};
	const std::vector<Arrived> alone = played(1);
	REQUIRE(alone.size() == 12);
	CHECK(played(4) == alone);
}

TEST_CASE("MIDI output reaches the port at the same times for any number of processing threads", "[integration]")
{
	const auto played = [](int threads)
	{
		Setup setup;
		run(setup.client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		setup.midiTrack({{0, g_quarter / 16, 60}, {g_quarter / 8, g_quarter / 32, 62}}, toSynth());
		setup.midiTrack({{g_quarter / 32, g_quarter / 32, 67}, {g_quarter / 8, g_quarter / 32, 69}}, toSynth());
		return setup.play(8);
	};
	const std::vector<Arrived> alone = played(1);
	CHECK(alone.size() == 8);
	CHECK(played(4) == alone);
}

TEST_CASE("a MIDI channel that leaves its MIDI output port ends its notes there in the next block", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, 2 * g_quarter, 60}}, toSynth());
	REQUIRE(setup.play(1).size() == 1);
	SECTION("routed to no port")
	{
		run(setup.client, "channel.set", {{"channel", channel}, {"midiPort", ""}});
	}
	SECTION("removed")
	{
		run(setup.client, "track.remove", {{"track", setup.channel(channel).at("track")}});
	}
	const auto [before, after] = setup.render();
	const std::vector<Arrived> arrived = setup.wait(2);
	REQUIRE(arrived.size() == 2);
	CHECK(arrived[1].bytes == std::vector<int>{0x80, 60});
	CHECK(arrived[1].time >= before);
	CHECK(arrived[1].time <= after);
}

TEST_CASE("a note that another channel on the MIDI output port holds sounds on when one leaves", "[integration]")
{
	Setup setup;
	const ObjectId first = setup.midiTrack({{0, 2 * g_quarter, 60}}, toSynth());
	const ObjectId second = setup.midiTrack({{0, 2 * g_quarter, 60}}, toSynth());
	REQUIRE(setup.play(2).size() == 2);
	run(setup.client, "track.remove", {{"track", setup.channel(first).at("track")}});
	setup.render();
	run(setup.client, "track.remove", {{"track", setup.channel(second).at("track")}});
	const auto [before, after] = setup.render();
	const std::vector<Arrived> arrived = setup.wait(3);
	REQUIRE(arrived.size() == 3);
	CHECK(arrived[2].bytes == std::vector<int>{0x80, 60});
	CHECK(arrived[2].time >= before); // when the second left, not the first
	CHECK(arrived[2].time <= after);
}

TEST_CASE("MIDI output goes out one output latency ahead, also after the device reports a new one", "[integration]")
{
	Setup setup;
	setup.midiTrack({{0, g_quarter / 16, 60}}, toSynth());
	run(setup.client, "audio.render", {{"frames", 64}}); // the graph
	run(setup.client, "audio.updateLatency", {{"outputLatency", 4800}});
	run(setup.client, "transport.play");
	const auto [before, after] = setup.render();
	const std::vector<Arrived> arrived = setup.wait(1);
	REQUIRE(!arrived.empty());
	constexpr gnubase::HostTime ahead = 100000000; // 4800 frames at 48 kHz
	CHECK(arrived[0].time >= before + ahead);
	CHECK(arrived[0].time <= after + ahead);
}

TEST_CASE("a MIDI output port that isn't connected keeps the routing and plays nothing", "[integration]")
{
	Setup setup;
	const ObjectId missing = setup.midiTrack({{0, g_quarter / 16, 60}}, {{"midiPort", "dummy/out/Missing"}});
	CHECK(setup.channel(missing).at("midiPort") == "dummy/out/Missing");
	setup.midiTrack({{g_quarter / 32, g_quarter / 32, 64}}, toSynth());
	const std::vector<Arrived> arrived = setup.play(1);
	REQUIRE(!arrived.empty());
	CHECK(arrived[0].bytes == std::vector<int>{0x90, 64}); // the connected port's note comes first
}

TEST_CASE("a MIDI channel's MIDI output port is undone, saved and loaded", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId channel = setup.midiTrack({}, toSynth());
	const auto synth = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"output", synth}});
	run(client, "history.undo");
	CHECK(setup.channel(channel).at("midiPort") == "dummy/out/Synth");
	CHECK(setup.channel(channel).at("output") == 0);
	run(client, "channel.set", {{"channel", channel}, {"output", synth}});
	run(client, "channel.set", {{"channel", channel}, {"midiPort", "dummy/out/Synth"}});
	run(client, "history.undo");
	CHECK(setup.channel(channel).at("midiPort") == "");
	CHECK(setup.channel(channel).at("output") == synth);
	run(client, "history.redo");

	const Json before = run(client, "project.get");
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "ports.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("channels") == before.at("channels"));
	CHECK(setup.channel(channel).at("midiPort") == "dummy/out/Synth");

	// Only MIDI channels keep one.
	Json saved = before;
	for (Json& found : saved.at("channels"))
		found["midiPort"] = "dummy/out/Synth";
	const Project loaded = projectFromJson(saved);
	for (const auto& [id, found] : loaded.channels)
		CHECK(found.midiPort ==
			(loaded.trackById.at(found.track).type == TrackType::Midi ? "dummy/out/Synth" : std::string()));
}

TEST_CASE("a MIDI channel plays to an instrument or to a MIDI output port", "[unit]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId channel = setup.midiTrack({}, toSynth());
	const auto get = [&] { return setup.channel(channel); };
	CHECK(get().at("midiPort") == "dummy/out/Synth");
	const auto synth = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"output", synth}});
	CHECK(get().at("midiPort") == ""); // an instrument replaces the port
	run(client, "channel.set", {{"channel", channel}, {"midiPort", "dummy/out/Synth"}});
	CHECK(get().at("output") == 0); // and the port the instrument
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", channel}, {"output", synth}, {"midiPort", "dummy/out/Synth"}}),
		ContainsSubstring("not both"));
	const auto audio = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"midiPort", "dummy/out/Synth"}}),
		ContainsSubstring("only MIDI channels"));
}

namespace
{
	// Gives the MIDI channel's track a new Empty Map (each sound on its own pitch) whose sounds are changed by sounds.
	ObjectId drumMap(Setup& setup, ObjectId channel, Json sounds)
	{
		return run(setup.client, "drumMap.add", {{"track", setup.channel(channel).at("track")}, {"sounds", sounds}})
			.at("map")
			.at("id")
			.get<ObjectId>();
	}

	Json toDrums(int pitch)
	{
		return Json::array({{{"pitch", pitch}, {"output", "dummy/out/Drums"}}});
	}

	// An instrument track with the note probe, which records what it plays for midi.capture; its channel.
	ObjectId instrumentTrack(Setup& setup)
	{
		const Json added = run(setup.client, "track.add", {{"type", "instrument"}});
		const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
		run(setup.client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
		return channel;
	}

	// What the instruments played, by channel: each captured message's first two bytes, oldest first. Reads the
	// capture once, as each midi.capture call empties it.
	std::map<ObjectId, std::vector<std::vector<int>>> playedByChannel(Client& client)
	{
		std::map<ObjectId, std::vector<std::vector<int>>> result;
		const Json captured = run(client, "midi.capture");
		for (const Json& event : captured.at("captured"))
			result[event.at("channel").get<ObjectId>()].push_back(
				{event.at("bytes").at(0).get<int>(), event.at("bytes").at(1).get<int>()});
		return result;
	}

	std::vector<std::vector<int>> bytesOf(const std::vector<Arrived>& arrived)
	{
		std::vector<std::vector<int>> result;
		result.reserve(arrived.size());
		for (const Arrived& each : arrived)
			result.push_back(each.bytes);
		return result;
	}

	using Messages = std::vector<std::vector<int>>;
}

TEST_CASE("a drum sound with a MIDI output of its own plays there, the others on the track's", "[integration]")
{
	Setup setup;
	Json routing = toSynth();
	routing["midiChannel"] = 9;
	const ObjectId channel = setup.midiTrack({{0, g_quarter / 16, 36}, {g_quarter / 32, g_quarter / 32, 38}}, routing);
	Json sounds = toDrums(38);
	sounds.push_back({{"pitch", 36}, {"output", "dummy/out/Synth"}}); // the track's own: plays there once
	drumMap(setup, channel, sounds);
	REQUIRE(setup.play(2).size() == 2);
	CHECK(bytesOf(setup.wait(2)) == Messages{{0x99, 36}, {0x89, 36}});
	const std::vector<Arrived> drums = setup.waitForDrums(2);
	CHECK(bytesOf(drums) == Messages{{0x99, 38}, {0x89, 38}});
}

TEST_CASE("a drum sound with a MIDI output of its own doesn't play on the track's instrument", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, g_quarter / 16, 36}, {0, g_quarter / 16, 38}}, Json::object());
	const auto synth = run(setup.client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
	run(setup.client, "channel.set", {{"channel", synth}, {"instrument", "noteProbe"}});
	run(setup.client, "channel.set", {{"channel", channel}, {"output", synth}});
	drumMap(setup, channel, toDrums(38));
	run(setup.client, "audio.render", {{"frames", 64}}); // the new graph
	run(setup.client, "midi.capture", {{"start", true}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}});
	Messages instrument;
	const Json capture = run(setup.client, "midi.capture");
	for (const Json& captured : capture.at("captured"))
		instrument.push_back({captured.at("bytes").at(0).get<int>(), captured.at("bytes").at(1).get<int>()});
	CHECK(instrument == Messages{{0x90, 36}, {0x80, 36}});
	CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90, 38}, {0x80, 38}});
}

TEST_CASE("what is played into a track and auditioned goes to its drum sound's MIDI output", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({}, toSynth());
	run(setup.client, "channel.set", {{"channel", channel}, {"monitor", true}});
	drumMap(setup, channel, toDrums(38));
	run(setup.client, "audio.render", {{"frames", 64}}); // the new graph
	run(setup.client, "midi.keyboard", {{"messages", {{{"bytes", {0x90, 38, 100}}}, {{"bytes", {0x90, 36, 100}}}}}});
	run(setup.client, "audio.render", {{"frames", 4096}});
	CHECK(bytesOf(setup.waitForDrums(1)) == Messages{{0x90, 38}});
	CHECK(bytesOf(setup.wait(1)) == Messages{{0x90, 36}});
	// The drum editor's audition of the sound.
	run(setup.client, "midi.inject",
		{{"channel", channel}, {"drumSounds", true}, {"messages", {{{"position", 0}, {"bytes", {0x80, 38, 0}}}}}});
	run(setup.client, "audio.render", {{"frames", 4096}});
	CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90, 38}, {0x80, 38}});
}

TEST_CASE("drumMap.audition plays a sound on its own output, a Default sound on the given port", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({}, toSynth());
	const ObjectId map = drumMap(setup, channel,
		{{{"pitch", 36}, {"output", ""}}, {{"pitch", 38}, {"oNote", 51}, {"channel", 4}, {"output", "dummy/out/Drums"}},
			{{"pitch", 40}, {"mute", true}, {"output", "dummy/out/Drums"}}});
	// A sound with its own output plays there, with its O-note and channel.
	const Json played = run(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 38}, {"velocity", 77}});
	CHECK(played.at("port") == "dummy/out/Drums");
	CHECK(played.at("channel") == 4);
	CHECK(played.at("note") == 51);
	run(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 38}, {"on", false}});
	CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x94, 51}, {0x84, 51}});
	// A Default sound plays on the output the Drum Map Setup's Output pop-up chose (p. 1236).
	const Json fallback =
		run(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 36}, {"output", "dummy/out/Synth"}});
	CHECK(fallback.at("port") == "dummy/out/Synth");
	CHECK(fallback.at("channel") == 0); // the sound's channel is Any
	run(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 36}, {"on", false}, {"output", "dummy/out/Synth"}});
	CHECK(bytesOf(setup.wait(2)) == Messages{{0x90, 36}, {0x80, 36}});
	// A muted sound plays nothing but succeeds.
	CHECK(run(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 40}}).at("port") == "dummy/out/Drums");
	run(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 38}});
	run(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 38}, {"on", false}});
	CHECK(bytesOf(setup.waitForDrums(4)) == Messages{{0x94, 51}, {0x84, 51}, {0x94, 51}, {0x84, 51}});
	// Refusals.
	CHECK_THAT(reject(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 36}}), ContainsSubstring("Default"));
	CHECK_THAT(reject(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 38}, {"output", "dummy/out/Synth"}}),
		ContainsSubstring("its own output"));
	CHECK_THAT(reject(setup.client, "drumMap.audition", {{"map", 999}, {"pitch", 36}, {"output", "dummy/out/Synth"}}),
		ContainsSubstring("no drum map 999"));
	CHECK_THAT(reject(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 36}, {"output", "dummy/out/Nope"}}),
		ContainsSubstring("no MIDI output port"));
	CHECK_THAT(reject(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 128}, {"output", "dummy/out/Synth"}}),
		ContainsSubstring("pitch"));
	CHECK_THAT(reject(setup.client, "drumMap.audition", Json::object()), ContainsSubstring("map and pitch"));
	// A note-off given the port, channel and note the note-on returned ends exactly that note, without reading
	// the map: change the sound's O-note, channel, output and mute, and the off still goes to the original note
	// on the original port and channel.
	run(setup.client, "drumMap.audition", {{"map", map}, {"pitch", 38}});
	run(setup.client, "drumMap.set",
		{{"map", map}, {"sounds", {{{"pitch", 38}, {"oNote", 60}, {"channel", 9}, {"mute", true}, {"output", ""}}}}});
	const Json ended = run(
		setup.client, "drumMap.audition", {{"on", false}, {"port", "dummy/out/Drums"}, {"channel", 4}, {"note", 51}});
	CHECK(ended.at("port") == "dummy/out/Drums");
	CHECK(ended.at("channel") == 4);
	CHECK(ended.at("note") == 51);
	CHECK(bytesOf(setup.waitForDrums(6)) ==
		Messages{{0x94, 51}, {0x84, 51}, {0x94, 51}, {0x84, 51}, {0x94, 51}, {0x84, 51}});
}

TEST_CASE("a drum sound's note ends at its MIDI output when the sound leaves it", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, 2 * g_quarter, 38}}, toSynth());
	const ObjectId map = drumMap(setup, channel, toDrums(38));
	REQUIRE(setup.play(0).empty());
	REQUIRE(setup.waitForDrums(1).size() == 1);
	run(setup.client, "drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 38}, {"output", ""}}}}});
	const auto [before, after] = setup.render();
	const std::vector<Arrived> drums = setup.waitForDrums(2);
	REQUIRE(drums.size() == 2);
	CHECK(drums[1].bytes == std::vector<int>{0x80, 38});
	CHECK(drums[1].time >= before);
	CHECK(drums[1].time <= after);
}

TEST_CASE(
	"a drum sound's MIDI output takes its own MIDI channel and ignores other sounds of its O-note", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack(
		{{0, g_quarter / 32, 38}, {g_quarter / 32, g_quarter / 32, 42}, {g_quarter / 16, g_quarter / 32, 46}},
		toSynth());
	drumMap(setup, channel,
		{{{"pitch", 38}, {"channel", 5}, {"output", "dummy/out/Drums"}}, // its own channel reaches its port
			{{"pitch", 40}, {"oNote", 42}, {"output", ""}}, // another sound on the same O-note has no say in its output
			{{"pitch", 42}, {"output", "dummy/out/Drums"}},
			{{"pitch", 44}, {"oNote", 46}, {"mute", true}, {"output", ""}}, // a muted sound has no say either
			{{"pitch", 46}, {"output", "dummy/out/Drums"}}});
	setup.play(0);
	CHECK(bytesOf(setup.waitForDrums(6)) ==
		Messages{{0x95, 38}, {0x85, 38}, {0x90, 42}, {0x80, 42}, {0x90, 46}, {0x80, 46}});
	CHECK(setup.wait(0).empty());
}

TEST_CASE("a MIDI output port plugged in after the routing plays at once, and one that comes back opens again",
	"[integration]")
{
	Setup setup;
	setup.backend.removeLoopback("Synth");
	run(setup.client, "midi.refresh");
	// Frames 0 and 12000, the second in the third block.
	setup.midiTrack({{0, g_quarter / 16, 60}, {g_quarter / 2, g_quarter / 16, 64}}, toSynth());
	run(setup.client, "audio.render", {{"frames", 64}}); // the graph, while the port isn't there
	setup.backend.addLoopback("Synth");
	run(setup.client, "midi.refresh");
	REQUIRE(setup.play(2).size() >= 2); // the note-on and note-off of 60, before the port goes

	// Unplugged and plugged in again: the outputs opened before stay silent, as a real device's do.
	setup.backend.removeLoopback("Synth");
	run(setup.client, "midi.refresh");
	setup.backend.addLoopback("Synth");
	run(setup.client, "midi.refresh");
	setup.render();
	setup.render();
	const std::vector<Arrived> arrived = setup.wait(3);
	REQUIRE(arrived.size() >= 3);
	CHECK(arrived[2].bytes == std::vector<int>{0x90, 64});
}

TEST_CASE("a MIDI track that names a MIDI device with an output plays to the device's port", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "midiDevice.install", {{"name", "Rack"}});
	const Json device =
		run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"output", "dummy/out/Synth"}});
	CHECK(device.at("device").at("output") == "dummy/out/Synth");
	CHECK(run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}}).at("device").at("output") ==
		"dummy/out/Synth"); // kept when left out
	// An instrument the track plays to comes first.
	const auto synth = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
	setup.midiTrack({{0, g_quarter / 16, 60}}, {{"device", "Rack"}, {"output", synth}});
	const ObjectId channel = setup.midiTrack({{g_quarter / 32, 2 * g_quarter, 64}}, {{"device", "Rack"}});
	const std::vector<Arrived> arrived = setup.play(1);
	REQUIRE(!arrived.empty());
	CHECK(arrived[0].bytes == std::vector<int>{0x90, 64});
	CHECK(setup.channel(channel).at("midiPort") == ""); // the channel's own port stays empty

	// A device that no longer has an output ends the note there, as a channel that leaves its port does.
	run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"output", ""}});
	const auto [before, after] = setup.render();
	const std::vector<Arrived> ended = setup.wait(2);
	REQUIRE(ended.size() == 2);
	CHECK(ended[1].bytes == std::vector<int>{0x80, 64});
	CHECK(ended[1].time >= before);
	CHECK(ended[1].time <= after);
}

TEST_CASE("click audition uses draft MIDI output ports and releases notes on rerouting and Stop", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	Json draft = {
		{"audio", {{"enabled", false}}}, {"midi", {{"enabled", true}, {"port", "dummy/out/Synth"}, {"channel", 10}}}};
	run(client, "metronome.audition", {{"enabled", true}, {"settings", draft}});
	run(client, "audio.render", {{"frames", 128}});
	const auto first = setup.wait(1);
	REQUIRE(first.size() == 1);
	CHECK(first[0].bytes == std::vector<int>{0x99, 76});
	draft["midi"]["port"] = "dummy/out/Drums";
	run(client, "metronome.audition", {{"enabled", true}, {"settings", draft}});
	// A click's note ends by itself after 50 ms, 2400 frames: after 256 only the new routing can have ended it.
	run(client, "audio.render", {{"frames", 128}});
	const auto released = setup.wait(2);
	REQUIRE(released.size() == 2);
	CHECK(released[1].bytes == std::vector<int>{0x89, 76});
	run(client, "audio.render", {{"frames", 23872}}); // to 128 frames after the second click
	REQUIRE(setup.waitForDrums(1).size() == 1);
	run(client, "metronome.audition", {{"enabled", false}});
	run(client, "audio.render", {{"frames", 128}});
	const auto drums = setup.waitForDrums(2);
	REQUIRE(drums.size() == 2);
	CHECK(drums[0].bytes == std::vector<int>{0x99, 77});
	CHECK(drums[1].bytes == std::vector<int>{0x89, 77}); // by Stop, 256 frames after it began
	CHECK(run(client, "metronome.get").at("midi").at("enabled") == false);
	CHECK(run(client, "transport.get").at("playing") == false);
}

TEST_CASE("the metronome's MIDI click plays to a MIDI output port", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "transport.set", {{"metronome", true}});
	const Json set = run(client, "metronome.set",
		{{"audio", {{"enabled", false}}}, {"midi", {{"enabled", true}, {"port", "dummy/out/Synth"}, {"channel", 10}}}});
	CHECK(set.at("midi").at("port") == "dummy/out/Synth");
	const std::vector<Arrived> arrived = setup.play(2);
	REQUIRE(arrived.size() == 2);
	CHECK(arrived[0].bytes == std::vector<int>{0x99, 76}); // accent 1's note, on channel 10
	CHECK(arrived[1].bytes == std::vector<int>{0x89, 76});
	CHECK(arrived[1].time == 50000000); // 50 ms

	// A port and an instrument replace each other.
	const auto synth = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
	CHECK(run(client, "metronome.set", {{"midi", {{"destination", synth}}}}).at("midi").at("port") == "");
	const Json back = run(client, "metronome.set", {{"midi", {{"port", "dummy/out/Synth"}}}});
	CHECK(back.at("midi").at("destination").is_null());
	CHECK_THAT(reject(client, "metronome.set", {{"midi", {{"destination", synth}, {"port", "dummy/out/Synth"}}}}),
		ContainsSubstring("not both"));
}

TEST_CASE(
	"the metronome's MIDI click stays in the device's block when the output bus runs ahead", "[integration][realtime]")
{
	Setup setup(1024);
	Client& client = setup.client;
	run(client, "transport.set", {{"metronome", true}});
	run(client, "metronome.set", {{"midi", {{"enabled", true}, {"port", "dummy/out/Synth"}, {"channel", 10}}}});
	const Json project = run(client, "project.get");
	ObjectId main = 0;
	for (const Json& bus : project.at("busses"))
		if (bus.at("mainMix").get<bool>())
			main = bus.at("id").get<ObjectId>();
	REQUIRE(main != 0);
	run(client, "plugin.insert", {{"channel", main}, {"plugin", "builtin:gainPan"}});
	setup.prefetch("extra");
	CHECK(run(client, "audio.get").at("prefetch").at("channels") == 0);
	setup.playRunning(60000);
	const std::vector<Arrived> arrived = Setup::relative(setup.wait(6));
	REQUIRE(arrived.size() >= 6);
	const std::vector<std::vector<int>> bytes{{0x99, 76}, {0x89, 76}, {0x99, 77}, {0x89, 77}, {0x99, 77}, {0x89, 77}};
	const std::array<int64_t, 6> frames{0, 2400, 24000, 26400, 48000, 50400};
	for (size_t i = 0; i < 6; ++i)
	{
		INFO(i);
		CHECK(arrived[i].bytes == bytes[i]);
		const gnubase::HostTime expected = frames[i] * 1000000000LL / 48000;
		const gnubase::HostTime difference = arrived[i].time - expected;
		CHECK(difference < 60000000LL);
		CHECK(difference > -60000000LL);
	}
}

TEST_CASE("an instrument track's drum sound on a MIDI port stays in the device's block", "[integration][realtime]")
{
	Setup setup(1024);
	Client& client = setup.client;
	const Json added = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
	const ObjectId part = run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
							  .at("part")
							  .at("id")
							  .get<ObjectId>();
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter / 10}, {"pitch", 38}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter / 10}, {"pitch", 38}, {"velocity", 0.5}},
					{{"position", 2 * g_quarter}, {"length", g_quarter / 10}, {"pitch", 38}, {"velocity", 0.5}}}}});
	setup.prefetch("extra");
	CHECK(run(client, "audio.get").at("prefetch").at("channels") == 1);
	drumMap(setup, channel, toDrums(38));
	CHECK(run(client, "audio.get").at("prefetch").at("channels") == 0);
	setup.playRunning(60000);
	const std::vector<Arrived> arrived = Setup::relative(setup.waitForDrums(6));
	REQUIRE(arrived.size() == 6);
	const std::vector<std::vector<int>> bytes{{0x90, 38}, {0x80, 38}, {0x90, 38}, {0x80, 38}, {0x90, 38}, {0x80, 38}};
	const std::array<int64_t, 6> frames{0, 2400, 24000, 26400, 48000, 50400};
	for (size_t i = 0; i < 6; ++i)
	{
		INFO(i);
		CHECK(arrived[i].bytes == bytes[i]);
		const gnubase::HostTime expected = frames[i] * 1000000000LL / 48000;
		const gnubase::HostTime difference = arrived[i].time - expected;
		CHECK(difference < 60000000LL);
		CHECK(difference > -60000000LL);
	}
}

TEST_CASE("midi.reset sends All Notes Off and Reset All Controllers to the MIDI output ports", "[integration]")
{
	Setup setup;
	setup.midiTrack({}, toSynth());
	run(setup.client, "audio.render", {{"frames", 64}}); // the graph opens the port
	run(setup.client, "midi.reset");
	const std::vector<std::vector<int>> controls = setup.waitForControls(32);
	std::vector<std::vector<int>> expected;
	for (int channel = 0; channel < 16; ++channel)
	{
		expected.push_back({0xB0 | channel, 123, 0});
		expected.push_back({0xB0 | channel, 121, 0});
	}
	CHECK(controls == expected);
}

TEST_CASE("MIDI resets release held port notes as well as resetting controllers", "[integration]")
{
	const bool manual = GENERATE(false, true);
	CAPTURE(manual);
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.resetOnStop"}, {"value", !manual}});
	Json routing = toSynth();
	routing["midiChannel"] = 2;
	setup.midiTrack({{0, g_quarter, 60}}, routing);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 64}});
	const std::vector<Arrived> started = setup.wait(1);
	REQUIRE(started.size() == 1);
	CHECK(started[0].bytes == std::vector<int>{0x92, 60});
	run(client, manual ? "midi.reset" : "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	const auto controls = setup.waitForControls(32);
	std::vector<std::vector<int>> expected;
	for (int channel = 0; channel < 16; ++channel)
		for (const int controller : {123, 121})
			expected.push_back({0xB0 | channel, controller, 0});
	CHECK(controls == expected);
	const std::vector<Arrived> notes = setup.wait(2);
	REQUIRE(notes.size() == 2);
	CHECK(notes[1].bytes == std::vector<int>{0x82, 60});
}

TEST_CASE("midi.reset releases instrument notes and resets every MIDI channel", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const Json channel = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
	run(client, "channel.set",
		{{"channel", channel}, {"instrument", "testSynth"},
			{"midiInserts", {{"slots", {{{"effect", "transformer"}, {"parameters", {{"value", 12}}}}}}}}});
	run(client, "midi.inject",
		{{"channel", channel}, {"direct", true},
			{"messages",
				{{{"position", 0}, {"bytes", {0x90, 60, 100}}}, {{"position", 0}, {"bytes", {0x9F, 72, 100}}}}}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.capture", {{"start", true}});
	const Json before = run(client, "project.get");
	run(client, "midi.reset");
	run(client, "audio.render", {{"frames", 64}});
	const Json captured = run(client, "midi.capture").at("captured");
	std::vector<std::vector<int>> controls;
	std::vector<std::vector<int>> offs;
	for (const Json& message : captured)
	{
		const auto bytes = message.at("bytes").get<std::vector<int>>();
		if ((bytes[0] & 0xF0) == 0xB0)
			controls.push_back(bytes);
		if ((bytes[0] & 0xF0) == 0x80)
			offs.push_back(bytes);
	}
	std::vector<std::vector<int>> expected;
	for (int midiChannel = 0; midiChannel < 16; ++midiChannel)
		for (const int controller : {123, 121})
			expected.push_back({0xB0 | midiChannel, controller, 0});
	CHECK(controls == expected);
	CHECK(offs == std::vector<std::vector<int>>{{0x80, 60, 0}, {0x8F, 72, 0}});
	CHECK(run(client, "project.get") == before);
	run(client, "audio.render", {{"frames", 64}});
	CHECK(run(client, "midi.capture").at("captured").empty());
}

TEST_CASE("midi.reset forgets held notes in MIDI inserts and pre sends", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const Json instrument = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
	const ObjectId source = setup.midiTrack({}, {{"output", instrument}});
	run(client, "channel.set", {{"channel", instrument}, {"instrument", "testSynth"}});
	run(client, "channel.set",
		{{"channel", source}, {"modifiers", {{"transpose", 12}}},
			{"midiInserts", {{"slots", {{{"effect", "arpeggiator"}}}}}},
			{"midiSends", {{"pre", true}, {"slots", {{{"effect", "arpeggiator"}}}}}}});
	run(client, "midi.inject", {{"channel", source}, {"messages", {{{"position", 0}, {"bytes", {0x90, 60, 100}}}}}});
	run(client, "audio.render", {{"frames", 512}});
	run(client, "midi.capture", {{"start", true}});
	run(client, "midi.reset");
	run(client, "audio.render", {{"frames", 24000}});
	const Json captured = run(client, "midi.capture").at("captured");
	for (const Json& message : captured)
		CHECK((message.at("bytes")[0].get<int>() & 0xF0) != 0x90);
	run(client, "midi.inject",
		{{"channel", source}, {"messages", {{{"position", 24512}, {"bytes", {0x90, 64, 100}}}}}});
	run(client, "audio.render", {{"frames", 4096}});
	const Json again = run(client, "midi.capture").at("captured");
	bool played = false;
	for (const Json& message : again)
		played = played || (message.at("bytes")[0].get<int>() & 0xF0) == 0x90;
	CHECK(played);
}

TEST_CASE("Reset on Stop resets instruments and open MIDI ports only when enabled", "[integration]")
{
	const bool enabled = GENERATE(false, true);
	Setup setup;
	Client& client = setup.client;
	CHECK(run(client, "settings.get", {{"key", "midi.resetOnStop"}}).at("value") == false);
	run(client, "settings.set", {{"key", "midi.resetOnStop"}, {"value", enabled}});
	setup.midiTrack({}, toSynth());
	const Json channel = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
	run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
	run(client, "transport.play");
	run(client, "midi.inject", {{"channel", channel}, {"messages", {{{"position", 0}, {"bytes", {0x90, 60, 100}}}}}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.capture", {{"start", true}});
	SECTION("Stop")
	{
		run(client, "transport.stop");
	}
	SECTION("Toggle")
	{
		run(client, "transport.toggle");
	}
	SECTION("Stop and restart before another block")
	{
		run(client, "transport.stop");
		run(client, "transport.play");
	}
	SECTION("Automatic punch out")
	{
		run(client, "settings.set", {{"key", "audio.stopAfterPunchOut"}, {"value", true}});
		run(client, "transport.set", {{"left", 100}, {"right", 128}, {"punchIn", true}, {"punchOut", true}});
		run(client, "audio.render", {{"frames", 64}});
		CHECK(run(client, "transport.get").at("playing") == false);
	}
	run(client, "audio.render", {{"frames", 64}});
	const Json captured = run(client, "midi.capture").at("captured");
	size_t resets = 0;
	for (const Json& message : captured)
		resets += (message.at("bytes")[0].get<int>() & 0xF0) == 0xB0 ? 1 : 0;
	CHECK(resets == (enabled ? 32 : 0));
	if (enabled)
		CHECK(setup.waitForControls(32).size() == 32);
	run(client, "audio.render", {{"frames", 64}});
	CHECK(run(client, "midi.capture").at("captured").empty());
}

TEST_CASE("a jump and a stop put the pedals that playback left on a MIDI output port back to rest", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	setup.midiTrack({}, toSynth());
	const ObjectId holding = setup.midiTrack({}, toSynth()); // the port's last track, or not
	const bool first = GENERATE(false, true);
	const Json project = run(client, "project.get");
	const Json& parts = project.at("midiParts");
	REQUIRE(parts.size() == 2);
	CAPTURE(first, holding);
	run(client, "controller.add",
		{{"part", parts[first ? 0 : 1].at("id")},
			{"controllers",
				{{{"position", g_quarter / 8}, {"number", 64}, {"value", 1.0}},
					{{"position", 2 * g_quarter}, {"number", 64}, {"value", 0.0}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 8192}});
	CHECK(setup.waitForControls(1) == std::vector<std::vector<int>>{{0xB0, 64, 127}});
	SECTION("a locate while playing")
	{
		run(client, "transport.locate", {{"position", 0}});
	}
	SECTION("a stop")
	{
		run(client, "transport.stop");
	}
	run(client, "audio.render", {{"frames", 64}});
	CHECK(setup.waitForControls(2) == std::vector<std::vector<int>>{{0xB0, 64, 127}, {0xB0, 64, 0}});
}

TEST_CASE(
	"soloing another track or disabling a MIDI track ends its notes and pedals on a MIDI output port", "[integration]")
{
	const bool solo = GENERATE(false, true);
	CAPTURE(solo);
	Setup setup;
	Client& client = setup.client;
	setup.midiTrack({{0, 2 * g_quarter, 60}}, toSynth());
	const ObjectId other = setup.midiTrack({{0, 2 * g_quarter, 67}}, toSynth());
	const Json project = run(client, "project.get");
	run(client, "controller.add",
		{{"part", project.at("midiParts")[0].at("id")},
			{"controllers", {{{"position", g_quarter / 8}, {"number", 64}, {"value", 1.0}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 8192}});
	CHECK(setup.wait(2).size() == 2);
	CHECK(setup.waitForControls(1).size() == 1);
	if (solo)
		run(client, "channel.set", {{"channel", other}, {"solo", true}});
	else
		run(client, "track.set", {{"track", project.at("midiParts")[0].at("track")}, {"enabled", false}});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(setup.waitForControls(2) == std::vector<std::vector<int>>{{0xB0, 64, 127}, {0xB0, 64, 0}});
	const std::vector<Arrived> notes = setup.wait(3);
	REQUIRE(notes.size() == 3);
	CHECK(notes[2].bytes == std::vector<int>{0x80, 60});
}

TEST_CASE("a MIDI output port that a routed MIDI track sends to gets its chase once", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const Json instrument = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
	const ObjectId channel = setup.midiTrack({},
		{{"output", instrument},
			{"midiSends", {{"slots", {{{"effect", "transformer"}, {"output", "dummy/out/Synth"}}}}}}});
	const ObjectId other = setup.midiTrack({}, {{"output", instrument}});
	const Json project = run(client, "project.get");
	run(client, "controller.add",
		{{"part", project.at("midiParts")[0].at("id")},
			{"controllers", {{{"position", g_quarter / 8}, {"number", 64}, {"value", 1.0}}}}});
	CAPTURE(channel);
	run(client, "audio.render", {{"frames", 64}});
	const std::vector<int> down = {0xB0, 64, 127};
	const std::vector<int> up = {0xB0, 64, 0};
	SECTION("a cycle jump")
	{
		run(client, "transport.set", {{"left", 8192}, {"right", 16384}, {"cycle", true}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 20480}});
		// A value after it, so that nothing else is on its way.
		run(client, "midi.inject",
			{{"channel", channel}, {"messages", {{{"position", 0}, {"bytes", {0xB0, 7, 100}}}}}});
		run(client, "audio.render", {{"frames", 64}});
		CHECK(setup.waitForControls(3) == std::vector<std::vector<int>>{down, down, {0xB0, 7, 100}});
	}
	SECTION("heard again after a solo")
	{
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 8192}});
		run(client, "channel.set", {{"channel", other}, {"solo", true}});
		run(client, "audio.render", {{"frames", 4096}});
		CHECK(setup.waitForControls(2) == std::vector<std::vector<int>>{down, up});
		run(client, "channel.set", {{"channel", other}, {"solo", false}});
		run(client, "audio.render", {{"frames", 4096}});
		CHECK(setup.waitForControls(3) == std::vector<std::vector<int>>{down, up, down});
	}
}

TEST_CASE("Reset on Stop leaves a pedal that a lane holds down up on a MIDI output port", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.resetOnStop"}, {"value", true}});
	const ObjectId channel = setup.midiTrack({}, toSynth());
	const Json lane = run(client, "automationLane.add",
		{{"track", setup.channel(channel).at("track")}, {"target", {{"type", "controller"}, {"number", 64}}}})
						  .at("lane")
						  .at("id");
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4096}});
	REQUIRE(!setup.waitForControls(1).empty());
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	// A value after them, so that nothing else is on its way.
	run(client, "midi.inject", {{"channel", channel}, {"messages", {{{"position", 0}, {"bytes", {0xB0, 7, 100}}}}}});
	run(client, "audio.render", {{"frames", 64}});
	const std::vector<int> last = {0xB0, 7, 100};
	std::vector<std::vector<int>> controls;
	for (size_t count = 34; controls.empty() || controls.back() != last; ++count)
	{
		controls = setup.waitForControls(count);
		REQUIRE(controls.size() >= count);
	}
	const auto reset = std::find(controls.begin(), controls.end(), std::vector<int>{0xB0, 121, 0});
	REQUIRE(reset != controls.end());
	CHECK(std::count(reset, controls.end(), std::vector<int>{0xB0, 64, 127}) == 0);
}

TEST_CASE("a stop leaves a pedal that MIDI input holds down on a MIDI output port", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId channel = setup.midiTrack({}, toSynth());
	run(client, "transport.play");
	run(client, "midi.inject", {{"channel", channel}, {"messages", {{{"position", 0}, {"bytes", {0xB0, 64, 127}}}}}});
	run(client, "audio.render", {{"frames", 4096}});
	CHECK(setup.waitForControls(1).size() == 1);
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.inject", {{"channel", channel}, {"messages", {{{"position", 0}, {"bytes", {0xB0, 7, 100}}}}}});
	run(client, "audio.render", {{"frames", 4096}});
	CHECK(setup.waitForControls(2) == std::vector<std::vector<int>>{{0xB0, 64, 127}, {0xB0, 7, 100}});
}

TEST_CASE("Reset on Stop resets instruments when a count-in is cancelled", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.resetOnStop"}, {"value", true}});
	const Json channel = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
	run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
	run(client, "metronome.set", {{"countIn", {{"enabled", true}}}});
	REQUIRE(run(client, "transport.record").at("countingIn") == true);
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.capture", {{"start", true}});
	SECTION("Stop")
	{
		run(client, "transport.stop");
	}
	SECTION("Cancel recording and start playback before another block")
	{
		run(client, "transport.record", {{"record", false}});
		run(client, "transport.play");
	}
	run(client, "audio.render", {{"frames", 64}});
	const Json captured = run(client, "midi.capture").at("captured");
	REQUIRE(captured.size() == 32);
	CHECK(captured[0].at("bytes") == Json::array({0xB0, 123, 0}));
	CHECK(captured[31].at("bytes") == Json::array({0xBF, 121, 0}));
}

TEST_CASE("Reset on Stop keeps controllers reset when returning to the start", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.resetOnStop"}, {"value", true}});
	const Json added = run(client, "track.add", {{"type", "instrument"}});
	run(client, "channel.set", {{"channel", added.at("channel").at("id")}, {"instrument", "testSynth"}});
	const Json part =
		run(client, "midiPart.add", {{"track", added.at("track").at("id")}, {"position", 0}, {"length", g_quarter}})
			.at("part")
			.at("id");
	run(client, "controller.add",
		{{"part", part}, {"controllers", {{{"position", 0}, {"number", 64}, {"value", 1.0}}}}});
	run(client, "transport.set", {{"returnToStart", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	const Json captured = run(client, "midi.capture").at("captured");
	REQUIRE(captured.size() == 32);
	CHECK(captured[31].at("bytes") == Json::array({0xBF, 121, 0}));
}

TEST_CASE("midi.reset clears deferred controllers on muted tracks", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const Json instrument = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
	run(client, "channel.set", {{"channel", instrument}, {"instrument", "testSynth"}});
	const ObjectId source = setup.midiTrack({}, {{"output", instrument}, {"mute", true}});
	run(client, "midi.inject", {{"channel", source}, {"messages", {{{"position", 0}, {"bytes", {0xB0, 64, 127}}}}}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.reset");
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.capture", {{"start", true}});
	run(client, "channel.set", {{"channel", source}, {"mute", false}});
	run(client, "audio.render", {{"frames", 64}});
	const Json captured = run(client, "midi.capture").at("captured");
	for (const Json& message : captured)
		CHECK(message.at("bytes") != Json::array({0xB0, 64, 127}));
}

TEST_CASE("a MIDI device's panel sends its controls to the device's output port", "[integration]")
{
	// Device panels, reference manual pp. 1115-1117: controls assigned to MIDI controllers on the panel's channel.
	Setup setup;
	Client& client = setup.client;
	run(client, "midiDevice.install", {{"name", "Rack"}});
	const Json panels = {{{"name", "Filter"}, {"channel", 3},
		{"controls",
			{{{"name", "Cutoff"}, {"controller", 74}},
				{{"name", "Resonance"}, {"kind", "fader"}, {"controller", 71}, {"min", 10}, {"max", 100},
					{"default", 50}},
				{{"name", "Hold"}, {"kind", "switch"}, {"controller", 64}}, {{"name", "Envelope"}, {"kind", "label"}},
				{{"name", "Attack"}, {"kind", "dataEntry"}, {"controller", 73}}}}}};
	const auto send = [&](const std::string& control, int value)
	{
		return client.call("midiDevice.sendControl",
			{{"device", "Rack"}, {"panel", "Filter"}, {"control", control}, {"value", value}});
	};
	// Without an output nothing goes out, but the panel keeps the value. The other controls are at their defaults.
	run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", panels}});
	const auto values = [&]
	{ return run(client, "midiDevice.panelValues", {{"device", "Rack"}}).at("panels").at("Filter"); };
	CHECK(values() == Json{{"Cutoff", 0}, {"Resonance", 50}, {"Hold", 0}, {"Attack", 0}});
	CHECK(send("Cutoff", 1).value == Json{{"sent", false}});
	CHECK(values().at("Cutoff") == 1);
	CHECK(gnubase::test::waitForEvent(client, "midiDevice.controlChanged") ==
		Json{{"device", "Rack"}, {"panel", "Filter"}, {"control", "Cutoff"}, {"value", 1}});

	const Json device =
		run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"output", "dummy/out/Synth"}});
	CHECK(device.at("device").at("panels") == panels); // kept when left out
	CHECK(send("Cutoff", 100).value == Json{{"sent", true}});
	CHECK(send("Resonance", 60).ok());
	CHECK(send("Hold", 127).ok());
	CHECK(send("Hold", 0).ok());
	CHECK(send("Attack", 9).ok());
	CHECK(setup.waitForControls(5) ==
		std::vector<std::vector<int>>{{0xB2, 74, 100}, {0xB2, 71, 60}, {0xB2, 64, 127}, {0xB2, 64, 0}, {0xB2, 73, 9}});
	CHECK(values() == Json{{"Cutoff", 100}, {"Resonance", 60}, {"Hold", 0}, {"Attack", 9}});

	// Values outside the range, a switch between its two, and names the device doesn't have are refused.
	CHECK_THAT(send("Resonance", 101).error, ContainsSubstring("range"));
	CHECK_THAT(send("Hold", 64).error, ContainsSubstring("min or its max"));
	CHECK_THAT(send("Other", 1).error, ContainsSubstring("no control Other"));
	CHECK_THAT(send("Envelope", 1).error, ContainsSubstring("label"));
	CHECK(values().at("Resonance") == 60);
	CHECK_THAT(reject(client, "midiDevice.panelValues", {{"device", "Other"}}), ContainsSubstring("no MIDI device"));
	CHECK_THAT(reject(client, "midiDevice.sendControl",
				   {{"device", "Rack"}, {"panel", "Other"}, {"control", "Cutoff"}, {"value", 1}}),
		ContainsSubstring("Rack has no panel Other"));
	CHECK_THAT(reject(client, "midiDevice.sendControl",
				   {{"device", "Other"}, {"panel", "Filter"}, {"control", "Cutoff"}, {"value", 1}}),
		ContainsSubstring("no MIDI device Other"));

	// Panels and controls need names of their own and a default within their range, a switch its min or its max;
	// an empty list removes them.
	const auto refused = [&](const Json& changed)
	{ return reject(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", changed}}); };
	CHECK_THAT(refused({panels[0], panels[0]}), ContainsSubstring("two panels Filter"));
	Json twice = panels;
	twice[0]["controls"].push_back(panels[0]["controls"][0]);
	CHECK_THAT(refused(twice), ContainsSubstring("two controls Cutoff"));
	Json outside = panels;
	outside[0]["controls"][1]["default"] = 5;
	CHECK_THAT(refused(outside), ContainsSubstring("min <= default <= max"));
	Json between = panels;
	between[0]["controls"][2]["default"] = 64;
	CHECK_THAT(refused(between), ContainsSubstring("needs its min or its max"));
	Json without = panels;
	without[0]["controls"][0].erase("controller");
	CHECK_THAT(refused(without), ContainsSubstring("needs a controller"));
	Json label = panels;
	label[0]["controls"][3]["controller"] = 1;
	CHECK_THAT(refused(label), ContainsSubstring("can't have a controller"));

	// A panel's size and its controls' places in dp, in their z-order, and a background with its color go with
	// them; what doesn't fit is refused.
	Json placed = panels;
	placed[0]["width"] = 352;
	placed[0]["height"] = 200;
	placed[0]["controls"][0]["x"] = 8;
	placed[0]["controls"][0]["y"] = 12;
	placed[0]["controls"][0]["width"] = 48;
	placed[0]["controls"][0]["height"] = 64;
	Json withBack = Json::array();
	withBack.push_back({{"name", "Back"}, {"kind", "background"}, {"x", 0}, {"y", 0}, {"width", 352}, {"height", 200},
		{"color", "#204060"}});
	for (const Json& control : placed[0]["controls"])
		withBack.push_back(control);
	placed[0]["controls"] = std::move(withBack);
	run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", placed}});
	CHECK(run(client, "settings.get", {{"key", "midi.devices"}}).at("value").at("Rack").at("panels") == placed);
	CHECK_THAT(send("Back", 1).error, ContainsSubstring("sends nothing"));
	CHECK(values() == Json{{"Cutoff", 100}, {"Resonance", 60}, {"Hold", 0}, {"Attack", 9}}); // no background
	Json wrongWidth = placed;
	wrongWidth[0]["width"] = 0;
	CHECK_THAT(refused(wrongWidth), ContainsSubstring("width"));
	Json wrongPlace = placed;
	wrongPlace[0]["controls"][1]["x"] = -1;
	CHECK_THAT(refused(wrongPlace), ContainsSubstring("x"));
	Json wrongColor = placed;
	wrongColor[0]["controls"][0]["color"] = "blue";
	CHECK_THAT(refused(wrongColor), ContainsSubstring("must match"));
	Json background = placed;
	background[0]["controls"][0]["controller"] = 7;
	CHECK_THAT(refused(background), ContainsSubstring("can't have a controller"));
	run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", panels}});

	// A control whose range no longer has the value it was sent is at its default again.
	Json narrower = panels;
	narrower[0]["controls"][0]["max"] = 90;
	run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", narrower}});
	CHECK(values() == Json{{"Cutoff", 0}, {"Resonance", 60}, {"Hold", 0}, {"Attack", 9}});
	CHECK(!run(client, "midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", Json::array()}})
			.at("device")
			.contains("panels"));
}

TEST_CASE("drum sounds sharing a played note keep independent MIDI outputs", "[integration]")
{
	for (const bool live : {false, true})
	{
		Setup setup;
		const ObjectId channel = setup.midiTrack(live
				? std::vector<std::vector<int64_t>>()
				: std::vector<std::vector<int64_t>>{{0, g_quarter / 16, 36}, {g_quarter / 32, g_quarter / 16, 38}},
			toSynth());
		drumMap(setup, channel,
			{{{"pitch", 36}, {"oNote", 60}}, {{"pitch", 38}, {"oNote", 60}, {"output", "dummy/out/Drums"}}});
		if (live)
		{
			run(setup.client, "channel.set", {{"channel", channel}, {"monitor", true}});
			run(setup.client, "audio.render", {{"frames", 64}});
			run(setup.client, "midi.keyboard",
				{{"messages",
					{{{"bytes", {0x90, 36, 100}}}, {{"bytes", {0x90, 38, 100}}}, {{"bytes", {0x80, 36, 0}}},
						{{"bytes", {0x80, 38, 0}}}}}});
			setup.render();
		}
		else
		{
			setup.play(0);
		}
		CHECK(bytesOf(setup.wait(2)) == Messages{{0x90, 60}, {0x80, 60}});
		CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90, 60}, {0x80, 60}});
	}
}

TEST_CASE("a drum note transposed after its map keeps its sound's MIDI output", "[integration]")
{
	for (const std::string change : {"modifier", "global", "slot"})
	{
		Setup setup;
		const ObjectId channel = setup.midiTrack({{0, g_quarter / 16, 38}}, toSynth());
		drumMap(setup, channel, toDrums(38));
		if (change == "modifier")
		{
			run(setup.client, "channel.set", {{"channel", channel}, {"modifiers", {{"transpose", 12}}}});
		}
		else if (change == "global")
		{
			run(setup.client, "transpose.add", {{"position", 0}, {"value", 12}});
		}
		else
		{
			const Json map = run(setup.client, "articulationMap.add",
				{{"name", "Kit"}, {"slots", {{{"name", "Shift"}, {"transpose", 12}, {"channel", 5}}}}})
								 .at("map")
								 .at("id");
			run(setup.client, "track.set", {{"track", setup.channel(channel).at("track")}, {"articulationMap", map}});
		}
		setup.play(0);
		const int midiChannel = change == "slot" ? 5 : 0;
		CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90 | midiChannel, 50}, {0x80 | midiChannel, 50}});
		CHECK(setup.wait(0).empty());
	}
}

TEST_CASE("a drum note's MIDI expression points keep its sound's output after transposition", "[integration]")
{
	Setup setup;
	Messages messages;
	const auto input = setup.backend.openInput("Drums",
		[&](const gnubase::audio::MidiMessage& message, gnubase::HostTime)
		{
			const std::scoped_lock lock(setup.mutex);
			messages.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
		});
	const ObjectId channel = setup.midiTrack({}, toSynth());
	drumMap(setup, channel,
		{{{"pitch", 36}, {"oNote", 60}, {"channel", 5}},
			{{"pitch", 38}, {"oNote", 60}, {"channel", 5}, {"output", "dummy/out/Drums"}}});
	run(setup.client, "channel.set", {{"channel", channel}, {"modifiers", {{"transpose", 12}}}});
	const Json part = run(setup.client, "project.get").at("midiParts").at(0).at("id");
	run(setup.client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter / 16}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 0}, {"length", g_quarter / 16}, {"pitch", 38}, {"velocity", 0.5},
						{"expressions",
							{{{"type", "cc74"}, {"position", g_quarter / 128}, {"value", 0.5}},
								{{"type", "pitchBend"}, {"position", g_quarter / 64}, {"value", 0.5}},
								{{"type", "aftertouch"}, {"position", g_quarter / 32}, {"value", 0.5}},
								{{"type", "polyPressure"}, {"position", 3 * g_quarter / 64}, {"value", 0.5}}}}}}}});
	CHECK(bytesOf(setup.play(2)) == Messages{{0x95, 72}, {0x85, 72}});
	CHECK(setup.waitFor(messages, 6) ==
		Messages{{0x95, 72, 64}, {0xB5, 74, 64}, {0xE5, 0, 64}, {0xD5, 64}, {0xA5, 72, 64}, {0x85, 72, 0}});
	CHECK(setup.waitForControls(0).empty());
}

TEST_CASE("a drum sound moved while sounding ends its note at the original output", "[integration]")
{
	for (const bool instrument : {false, true})
	{
		Setup setup;
		const ObjectId channel =
			setup.midiTrack({{0, g_quarter / 4, 38}, {g_quarter / 2, g_quarter / 16, 38}}, toSynth());
		if (instrument)
		{
			const Json synth = run(setup.client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
			run(setup.client, "channel.set", {{"channel", synth}, {"instrument", "noteProbe"}});
			run(setup.client, "channel.set", {{"channel", channel}, {"output", synth}});
			run(setup.client, "midi.capture", {{"start", true}});
		}
		const ObjectId map = drumMap(setup, channel, Json::array());
		setup.play(instrument ? 0 : 1);
		run(setup.client, "drumMap.set", {{"map", map}, {"sounds", toDrums(38)}});
		setup.render(); // the original note ends at frame 6000
		setup.render(); // the next note starts at frame 12000
		setup.render();
		if (instrument)
		{
			Messages notes;
			const Json captured = run(setup.client, "midi.capture");
			for (const Json& event : captured.at("captured"))
				notes.push_back({event.at("bytes")[0].get<int>(), event.at("bytes")[1].get<int>()});
			CHECK(notes == Messages{{0x90, 38}, {0x80, 38}});
		}
		else
		{
			CHECK(bytesOf(setup.wait(2)) == Messages{{0x90, 38}, {0x80, 38}});
		}
		CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90, 38}, {0x80, 38}});
	}
}

TEST_CASE("a drum sound leaving a shared port ends there while the other sound stays", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack(
		{{0, g_quarter / 4, 38}, {g_quarter / 2, g_quarter / 16, 38}, {g_quarter / 2, g_quarter / 16, 42}}, toSynth());
	Json sounds = toDrums(38);
	sounds.push_back({{"pitch", 42}, {"output", "dummy/out/Drums"}});
	const ObjectId map = drumMap(setup, channel, sounds);
	setup.play(0);
	REQUIRE(setup.waitForDrums(1).size() == 1);
	run(setup.client, "drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 38}, {"output", ""}}}}});
	setup.render();
	setup.render();
	setup.render();
	CHECK(bytesOf(setup.waitForDrums(4)) == Messages{{0x90, 38}, {0x80, 38}, {0x90, 42}, {0x80, 42}});
	CHECK(bytesOf(setup.wait(2)) == Messages{{0x90, 38}, {0x80, 38}});
}

TEST_CASE("a drum sound with an instrument output plays on that instrument, not on the track's", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, g_quarter / 16, 36}, {0, g_quarter / 16, 38}}, Json::object());
	const ObjectId own = instrumentTrack(setup);
	const ObjectId other = instrumentTrack(setup);
	run(setup.client, "channel.set", {{"channel", channel}, {"output", own}});
	// The sound's output names the other instrument by its channel, and one that names the track's own instrument
	// plays there once, as Default would.
	const Json sounds = {
		{{"pitch", 38}, {"output", std::to_string(other)}}, {{"pitch", 36}, {"output", std::to_string(own)}}};
	drumMap(setup, channel, sounds);
	run(setup.client, "audio.render", {{"frames", 64}}); // the new graph
	run(setup.client, "midi.capture", {{"start", true}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}});
	const auto played = playedByChannel(setup.client);
	CHECK(played.at(own) == Messages{{0x90, 36}, {0x80, 36}});
	CHECK(played.at(other) == Messages{{0x90, 38}, {0x80, 38}});
	CHECK(setup.wait(0).empty());
	CHECK(setup.waitForDrums(0).empty());
}

TEST_CASE("a drum sound leaving an instrument ends its note there while another sound stays", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, 2 * g_quarter, 38}, {0, 2 * g_quarter, 42}}, Json::object());
	const ObjectId own = instrumentTrack(setup);
	const ObjectId other = instrumentTrack(setup);
	run(setup.client, "channel.set", {{"channel", channel}, {"output", own}});
	Json sounds;
	for (const int pitch : {38, 42})
		sounds.push_back({{"pitch", pitch}, {"output", std::to_string(other)}});
	const ObjectId map = drumMap(setup, channel, sounds);
	run(setup.client, "audio.render", {{"frames", 64}}); // the new graph
	run(setup.client, "midi.capture", {{"start", true}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}});
	// The sound leaves the other instrument: its note ends there at the next block, the other sound's stays.
	run(setup.client, "drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 38}, {"output", ""}}}}});
	setup.render();
	setup.render();
	// At the stop the staying sound's note ends there too.
	run(setup.client, "transport.stop");
	setup.render();
	const auto played = playedByChannel(setup.client);
	CHECK(played.at(other) == Messages{{0x90, 38}, {0x90, 42}, {0x80, 38}, {0x80, 42}});
	CHECK(played.count(own) == 0);
}

TEST_CASE("an instrument track's drum sound plays on a MIDI output port of its own", "[integration]")
{
	Setup setup;
	const Json added = run(setup.client, "track.add", {{"type", "instrument"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(setup.client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
	const ObjectId part =
		run(setup.client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(setup.client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter / 16}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", g_quarter / 32}, {"length", g_quarter / 32}, {"pitch", 38}, {"velocity", 0.5}}}}});
	drumMap(setup, channel, toDrums(38));
	run(setup.client, "audio.render", {{"frames", 64}}); // the new graph
	run(setup.client, "midi.capture", {{"start", true}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}});
	CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90, 38}, {0x80, 38}});
	const auto played = playedByChannel(setup.client);
	CHECK(played.at(channel) == Messages{{0x90, 36}, {0x80, 36}});
}

TEST_CASE("an instrument track's drum sound plays on another instrument", "[integration]")
{
	Setup setup;
	const Json added = run(setup.client, "track.add", {{"type", "instrument"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(setup.client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
	const ObjectId other = instrumentTrack(setup);
	const ObjectId part =
		run(setup.client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(setup.client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter / 16}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", g_quarter / 32}, {"length", g_quarter / 32}, {"pitch", 38}, {"velocity", 0.5}}}}});
	drumMap(setup, channel, {{{"pitch", 38}, {"output", std::to_string(other)}}});
	run(setup.client, "audio.render", {{"frames", 64}}); // the new graph
	run(setup.client, "midi.capture", {{"start", true}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}});
	const auto played = playedByChannel(setup.client);
	CHECK(played.at(channel) == Messages{{0x90, 36}, {0x80, 36}});
	CHECK(played.at(other) == Messages{{0x90, 38}, {0x80, 38}});
	CHECK(setup.wait(0).empty());
	CHECK(setup.waitForDrums(0).empty());
}

namespace
{
	// Two instrument tracks, each with a part of one note, both with the note probe.
	std::pair<ObjectId, ObjectId> twoInstrumentTracks(Setup& setup, int pitchA, int pitchB)
	{
		const Json addedA = run(setup.client, "track.add", {{"type", "instrument"}});
		const ObjectId trackA = addedA.at("track").at("id").get<ObjectId>();
		const ObjectId a = addedA.at("channel").at("id").get<ObjectId>();
		run(setup.client, "channel.set", {{"channel", a}, {"instrument", "noteProbe"}});
		const Json addedB = run(setup.client, "track.add", {{"type", "instrument"}});
		const ObjectId trackB = addedB.at("track").at("id").get<ObjectId>();
		const ObjectId b = addedB.at("channel").at("id").get<ObjectId>();
		run(setup.client, "channel.set", {{"channel", b}, {"instrument", "noteProbe"}});
		for (const auto& [track, pitch] : std::vector<std::pair<ObjectId, int>>{{trackA, pitchA}, {trackB, pitchB}})
		{
			const ObjectId part =
				run(setup.client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
					.at("part")
					.at("id")
					.get<ObjectId>();
			run(setup.client, "note.add",
				{{"part", part},
					{"notes", {{{"position", 0}, {"length", g_quarter / 16}, {"pitch", pitch}, {"velocity", 0.5}}}}});
		}
		return {a, b};
	}
}

TEST_CASE(
	"two instrument tracks whose drum sounds play on each other still get a graph and play one way", "[integration]")
{
	Setup setup;
	const auto [a, b] = twoInstrumentTracks(setup, 36, 38);
	// Each track's map sends one sound to the other instrument: an event loop, of which the snapshot leaves out
	// one way, so that the graph still builds.
	drumMap(setup, a, {{{"pitch", 36}, {"output", std::to_string(b)}}});
	drumMap(setup, b, {{{"pitch", 38}, {"output", std::to_string(a)}}});
	run(setup.client, "audio.render", {{"frames", 64}}); // the new graph
	run(setup.client, "midi.capture", {{"start", true}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}});
	const auto played = playedByChannel(setup.client);
	// The first track's output is the one left out: its note stays on its own instrument, the second's plays on
	// the first.
	CHECK(played.at(a) == Messages{{0x90, 38}, {0x90, 36}, {0x80, 38}, {0x80, 36}});
	CHECK(played.count(b) == 0);
}

TEST_CASE("a MIDI send back through a drum sound's instrument output makes no cycle", "[integration]")
{
	Setup setup;
	const auto [a, b] = twoInstrumentTracks(setup, 36, 38);
	// B's MIDI send to A, before any drum output: allowed.
	const Json send = {{"effect", "transformer"}, {"output", a}};
	run(setup.client, "channel.set", {{"channel", b}, {"midiSends", {{"slots", {send}}}}});
	// A's drum sound now plays on B: the send would come back through that output, so the snapshot leaves the
	// send out, and setting it now is refused.
	drumMap(setup, a, {{{"pitch", 36}, {"output", std::to_string(b)}}});
	run(setup.client, "audio.render", {{"frames", 64}}); // the new graph: no cycle
	CHECK_THAT(reject(setup.client, "channel.set", {{"channel", b}, {"midiSends", {{"slots", {send}}}}}),
		ContainsSubstring("loop"));
	run(setup.client, "midi.capture", {{"start", true}});
	run(setup.client, "transport.play");
	run(setup.client, "audio.render", {{"frames", 4096}});
	const auto played = playedByChannel(setup.client);
	// Both the send and the drum output are left out: A's note stays on A, and B's note plays on B once as its
	// own and once more as the left-out send's effect on its own output, but reaches neither instrument twice.
	CHECK(played.at(a) == Messages{{0x90, 36}, {0x80, 36}});
	CHECK(played.at(b) == Messages{{0x90, 38}, {0x90, 38}, {0x80, 38}, {0x80, 38}});
}

TEST_CASE("a live drum sound keeps its transposed output and ends there after a map edit", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({}, toSynth());
	run(setup.client, "channel.set", {{"channel", channel}, {"monitor", true}, {"modifiers", {{"transpose", 12}}}});
	const ObjectId map = drumMap(setup, channel, toDrums(38));
	run(setup.client, "audio.render", {{"frames", 64}});
	run(setup.client, "midi.keyboard", {{"messages", {{{"bytes", {0x90, 38, 100}}}}}});
	setup.render();
	CHECK(bytesOf(setup.waitForDrums(1)) == Messages{{0x90, 50}});
	// Another sound keeps the old port attached, so its note-off must retain the original slot.
	run(setup.client, "drumMap.set",
		{{"map", map}, {"sounds", {{{"pitch", 38}, {"output", ""}}, {{"pitch", 42}, {"output", "dummy/out/Drums"}}}}});
	run(setup.client, "midi.keyboard", {{"messages", {{{"bytes", {0x80, 38, 0}}}}}});
	setup.render();
	CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90, 50}, {0x80, 50}});
	CHECK(setup.wait(0).empty());
}

TEST_CASE("a MIDI track's mute ends each drum output's notes", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, 2 * g_quarter, 36}, {0, 2 * g_quarter, 38}}, toSynth());
	drumMap(setup, channel,
		{{{"pitch", 36}, {"oNote", 60}}, {{"pitch", 38}, {"oNote", 60}, {"output", "dummy/out/Drums"}}});
	REQUIRE(setup.play(1).size() == 1);
	REQUIRE(setup.waitForDrums(1).size() == 1);
	run(setup.client, "channel.set", {{"channel", channel}, {"mute", true}});
	setup.render();
	CHECK(bytesOf(setup.wait(2)) == Messages{{0x90, 60}, {0x80, 60}});
	CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90, 60}, {0x80, 60}});
}

TEST_CASE("a drum sound's output follows the notes a MIDI insert plays for it", "[integration]")
{
	Setup setup;
	const ObjectId channel = setup.midiTrack({{0, g_quarter / 16, 38}}, toSynth());
	drumMap(setup, channel, toDrums(38));
	const Json effect = {{"effect", "chordGenerator"}, {"parameters", {{"chord", "Major"}}}};
	run(setup.client, "channel.set", {{"channel", channel}, {"midiInserts", {{"slots", {effect}}}}});
	setup.play(0);
	CHECK(bytesOf(setup.waitForDrums(6)) ==
		Messages{{0x90, 38}, {0x90, 42}, {0x90, 45}, {0x80, 38}, {0x80, 42}, {0x80, 45}});
	CHECK(setup.wait(0).empty());
}

TEST_CASE("equal drum notes on two explicit ports are chased and stopped independently", "[integration]")
{
	Setup setup;
	const ObjectId channel =
		setup.midiTrack({{0, g_quarter, 36}, {0, g_quarter, 38}}, {{"midiPort", "dummy/out/Unused"}});
	drumMap(setup, channel,
		{{{"pitch", 36}, {"oNote", 60}, {"output", "dummy/out/Synth"}},
			{{"pitch", 38}, {"oNote", 60}, {"output", "dummy/out/Drums"}}});
	run(setup.client, "settings.set", {{"key", "midi.chaseNotes"}, {"value", true}});
	run(setup.client, "transport.locate", {{"position", 3000}});
	REQUIRE(setup.play(1).size() == 1);
	REQUIRE(setup.waitForDrums(1).size() == 1);
	run(setup.client, "transport.stop");
	setup.render();
	CHECK(bytesOf(setup.wait(2)) == Messages{{0x90, 60}, {0x80, 60}});
	CHECK(bytesOf(setup.waitForDrums(2)) == Messages{{0x90, 60}, {0x80, 60}});
}

namespace
{
	// A sync message as the generator made it: its frame and bytes.
	struct Sent
	{
		uint32_t frame = 0;
		std::vector<int> bytes;
		bool operator==(const Sent& other) const { return frame == other.frame && bytes == other.bytes; }
	};

	std::vector<Sent> sentIn(const gnubase::audio::MidiBuffer& buffer)
	{
		std::vector<Sent> result;
		for (const gnubase::audio::MidiMessage& message : buffer)
		{
			result.push_back(
				{message.offset, std::vector<int>(message.bytes.begin(), message.bytes.begin() + message.size)});
		}
		return result;
	}

	// Plays segments ({offset, frames, position}) of a block of frames at 120 BPM and 48 kHz, or stands still with
	// none at position; the project starts at startTime, at rate (25 fps by default).
	struct SyncBlocks
	{
		gnubase::engine::SyncGenerator generator;
		gnubase::time::TempoMap tempo{120.0};
		SyncOptions options;
		double startTime = 0.0;
		gnubase::time::FrameRate rate = gnubase::time::g_fps25;

		void play(const std::vector<graph::TransportSegment>& segments, uint32_t frames = 4096, int64_t position = 0)
		{
			graph::TransportBlock block;
			block.playing = !segments.empty();
			block.position = position;
			block.segments = segments.data();
			block.segmentCount = segments.size();
			generator.process(block, frames, tempo, 48000.0, rate, startTime, options);
		}
		std::vector<Sent> clock() const { return sentIn(generator.clock()); }
		std::vector<Sent> mtc() const { return sentIn(generator.mtc()); }
	};

	// Keeps the system messages (clock, timecode) that arrive at a port in into, their status bytes only.
	gnubase::midi::Receiver keepSystem(Setup& setup, std::vector<Arrived>& into)
	{
		return [&setup, &into](const gnubase::audio::MidiMessage& message, gnubase::HostTime time)
		{
			const std::scoped_lock lock(setup.mutex);
			if (message.bytes[0] >= 0xF0)
				into.push_back({{message.bytes[0]}, time});
		};
	}

	// Keeps the SysEx messages that arrive at a port in into, all their bytes.
	gnubase::midi::Receiver keepSysex(Setup& setup, std::vector<std::vector<int>>& into)
	{
		return [&setup, &into](const gnubase::audio::MidiMessage& message, gnubase::HostTime)
		{
			if (message.bytes[0] != 0xF0)
				return;
			const std::scoped_lock lock(setup.mutex);
			into.emplace_back(message.bytes.begin(), message.bytes.begin() + static_cast<ptrdiff_t>(message.size));
		};
	}
}

TEST_CASE("MIDI clock starts with the song position and ticks 24 times per quarter note", "[unit]")
{
	SyncBlocks sync; // a clock every 1000 frames, a sixteenth every 6000
	SECTION("from the project start, across blocks")
	{
		sync.play({{0, 4096, 0}});
		CHECK(sync.clock() ==
			std::vector<Sent>{{0, {0xF2, 0, 0}}, {0, {0xFA}}, {0, {0xF8}}, {1000, {0xF8}}, {2000, {0xF8}},
				{3000, {0xF8}}, {4000, {0xF8}}});
		sync.play({{0, 4096, 4096}});
		CHECK(sync.clock() == std::vector<Sent>{{904, {0xF8}}, {1904, {0xF8}}, {2904, {0xF8}}, {3904, {0xF8}}});
		sync.play({});
		CHECK(sync.clock() == std::vector<Sent>{{0, {0xFC}}});
	}
	SECTION("from within a sixteenth: Continue, and the clock from the next one")
	{
		sync.play({{0, 8192, 1500}}, 8192);
		CHECK(sync.clock() ==
			std::vector<Sent>{
				{0, {0xF2, 1, 0}}, {0, {0xFB}}, {4500, {0xF8}}, {5500, {0xF8}}, {6500, {0xF8}}, {7500, {0xF8}}});
	}
	SECTION("Always Send Start Message")
	{
		sync.options.alwaysSendStart = true;
		sync.play({{0, 1000, 6000}}, 1000);
		CHECK(sync.clock() == std::vector<Sent>{{0, {0xF2, 1, 0}}, {0, {0xFA}}, {0, {0xF8}}});
	}
	SECTION("a cycle's jump stops the clock and continues at the new position")
	{
		sync.play({{0, 2000, 0}, {2000, 2000, 12000}});
		CHECK(sync.clock() ==
			std::vector<Sent>{{0, {0xF2, 0, 0}}, {0, {0xFA}}, {0, {0xF8}}, {1000, {0xF8}}, {2000, {0xFC}},
				{2000, {0xF2, 2, 0}}, {2000, {0xFB}}, {2000, {0xF8}}, {3000, {0xF8}}});
	}
	SECTION("Send MIDI Clock in Stop Mode")
	{
		sync.options.clockInStop = true;
		sync.play({}, 2500);
		CHECK(sync.clock() == std::vector<Sent>{{0, {0xF8}}, {1000, {0xF8}}, {2000, {0xF8}}});
		sync.play({}, 2500);
		CHECK(sync.clock() == std::vector<Sent>{{500, {0xF8}}, {1500, {0xF8}}});
	}
	SECTION("a faster tempo while playing continues at the new song position, without a burst of clocks")
	{
		sync.play({{0, 48000, 0}}, 48000);
		sync.tempo = gnubase::time::TempoMap{130.0}; // the next clock moves from 48000 to 44308
		sync.play({{0, 4096, 48000}});
		CHECK(sync.clock() ==
			std::vector<Sent>{
				{0, {0xFC}}, {0, {0xF2, 9, 0}}, {0, {0xFB}}, {1846, {0xF8}}, {2769, {0xF8}}, {3692, {0xF8}}});
	}
	SECTION("a slower tempo while playing continues at the new song position, without a pause")
	{
		sync.play({{0, 48000, 0}}, 48000);
		sync.tempo = gnubase::time::TempoMap{110.0}; // the next clock moves from 48000 to 52364
		sync.play({{0, 8192, 48000}}, 8192);
		CHECK(sync.clock() ==
			std::vector<Sent>{{0, {0xFC}}, {0, {0xF2, 8, 0}}, {0, {0xFB}}, {4364, {0xF8}}, {5455, {0xF8}},
				{6545, {0xF8}}, {7636, {0xF8}}});
	}
	SECTION("MIDI Clock Follows Project Position off: no song position, Start first and Continue after a stop")
	{
		sync.options.clockFollowsPosition = false;
		sync.play({{0, 8192, 1500}}, 8192);
		CHECK(sync.clock() ==
			std::vector<Sent>{{0, {0xFA}}, {4500, {0xF8}}, {5500, {0xF8}}, {6500, {0xF8}}, {7500, {0xF8}}});
		sync.play({}, 4096);
		CHECK(sync.clock() == std::vector<Sent>{{0, {0xFC}}});
		sync.play({{0, 1000, 6000}}, 1000);
		CHECK(sync.clock() == std::vector<Sent>{{0, {0xFB}}, {0, {0xF8}}});
	}
	SECTION("MIDI Clock Follows Project Position off: a locate while playing sends nothing")
	{
		sync.options.clockFollowsPosition = false;
		sync.play({{0, 2000, 0}, {2000, 2000, 12000}});
		CHECK(sync.clock() ==
			std::vector<Sent>{{0, {0xFA}}, {0, {0xF8}}, {1000, {0xF8}}, {2000, {0xF8}}, {3000, {0xF8}}});
	}
	SECTION("MIDI Clock Follows Project Position off: a locate between sixteenths goes on with the next clock")
	{
		sync.options.clockFollowsPosition = false;
		sync.play({{0, 2000, 0}, {2000, 2000, 13500}}, 4000);
		CHECK(sync.clock() ==
			std::vector<Sent>{{0, {0xFA}}, {0, {0xF8}}, {1000, {0xF8}}, {2500, {0xF8}}, {3500, {0xF8}}});
	}
}

TEST_CASE("MIDI timecode sends quarter frames from a full timecode on", "[unit]")
{
	SyncBlocks sync; // 25 fps: a quarter frame every 480 frames
	SECTION("from the project start at one hour")
	{
		sync.startTime = 3600.0;
		sync.play({{0, 4096, 0}});
		// The full-frame SysEx of 01:00:00:00, then piece 0 of frame 2.
		CHECK(sync.mtc() ==
			std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x21, 0x00, 0x00, 0x00, 0xF7}}, {0, {0xF1, 0x00}},
				{480, {0xF1, 0x10}}, {960, {0xF1, 0x20}}, {1440, {0xF1, 0x30}}, {1920, {0xF1, 0x40}},
				{2400, {0xF1, 0x50}}, {2880, {0xF1, 0x61}}, {3360, {0xF1, 0x72}}, {3840, {0xF1, 0x02}}});
		CHECK(sync.clock().size() == 7);
	}
	SECTION("from within a timecode: the next full one")
	{
		sync.play({{0, 4096, 1000}});
		CHECK(sync.mtc() ==
			std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x00, 0x00, 0xF7}}, {2840, {0xF1, 0x02}},
				{3320, {0xF1, 0x10}}, {3800, {0xF1, 0x20}}});
		sync.play({{0, 4096, 5096}}); // goes on from where the last block ended: no jump, no full frame
		CHECK(sync.mtc().front() == Sent{184, {0xF1, 0x30}});
	}
	SECTION("stopping ends it with the full frame of the cursor")
	{
		sync.play({{0, 1000, 0}}, 1000);
		sync.play({}, 1000, 48000); // 1 s on: frame 25 at 25 fps
		CHECK(sync.mtc() == std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x01, 0x00, 0xF7}}});
	}
	SECTION("a start time change while playing goes on with the next full timecode")
	{
		sync.play({{0, 4096, 0}});
		sync.startTime = 10.0;
		sync.play({{0, 4096, 4096}});
		// The full frame of 00:00:10:02 (4096 frames at 10 s), then 00:00:10:04, the first full timecode after
		// 10.085 s.
		CHECK(sync.mtc() ==
			std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x0A, 0x02, 0xF7}}, {3584, {0xF1, 0x04}},
				{4064, {0xF1, 0x10}}});
	}
	SECTION("MIDI Timecode Follows Project Time off starts at the project's time and ignores a locate while playing")
	{
		sync.options.mtcFollowsTime = false;
		sync.startTime = 3600.0;
		sync.play({{0, 4096, 1000}});
		// The full frame of 01:00:00:00 at the start's position, then the quarter frames from 01:00:00:02 on.
		CHECK(sync.mtc() ==
			std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x21, 0x00, 0x00, 0x00, 0xF7}}, {2840, {0xF1, 0x02}},
				{3320, {0xF1, 0x10}}, {3800, {0xF1, 0x20}}});
		// A locate while playing sends no full frame, and the quarter frames go on evenly.
		sync.play({{0, 4096, 96000}});
		CHECK(sync.mtc() ==
			std::vector<Sent>{{184, {0xF1, 0x30}}, {664, {0xF1, 0x40}}, {1144, {0xF1, 0x50}}, {1624, {0xF1, 0x61}},
				{2104, {0xF1, 0x72}}, {2584, {0xF1, 0x04}}, {3064, {0xF1, 0x10}}, {3544, {0xF1, 0x20}},
				{4024, {0xF1, 0x30}}});
		// The stop sends the full frame of the cursor, and the next start is at the project's time again.
		sync.play({}, 1000, 48000);
		CHECK(sync.mtc() == std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x21, 0x00, 0x01, 0x00, 0xF7}}});
		sync.play({{0, 480, 0}}, 480);
		CHECK(sync.mtc() ==
			std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x21, 0x00, 0x00, 0x00, 0xF7}}, {0, {0xF1, 0x00}}});
	}
	SECTION("MIDI Timecode Follows Project Time off: a cycle's jump sends no full frame and the quarter frames go on")
	{
		sync.options.mtcFollowsTime = false;
		sync.startTime = 3600.0;
		sync.play({{0, 2000, 0}, {2000, 2000, 48000}}, 4000);
		CHECK(sync.mtc() ==
			std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x21, 0x00, 0x00, 0x00, 0xF7}}, {0, {0xF1, 0x00}},
				{480, {0xF1, 0x10}}, {960, {0xF1, 0x20}}, {1440, {0xF1, 0x30}}, {1920, {0xF1, 0x40}},
				{2400, {0xF1, 0x50}}, {2880, {0xF1, 0x61}}, {3360, {0xF1, 0x72}}, {3840, {0xF1, 0x02}}});
	}
}

TEST_CASE("MTC's full-frame SysEx carries the frame rate in the hours byte and a jump positions it", "[unit]")
{
	SyncBlocks sync;
	SECTION("24 fps carries code 0, 30 drop code 2")
	{
		sync.rate = gnubase::time::g_fps24;
		sync.play({{0, 4096, 0}});
		CHECK(sync.mtc().front() == Sent{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0xF7}});
		sync.rate = gnubase::time::g_fps30Drop;
		sync.play({{0, 4096, 48000}});
		CHECK(sync.mtc().front() == Sent{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x40, 0x00, 0x01, 0x00, 0xF7}});
	}
	SECTION("a jump while playing positions the receiver at the new place before the quarter frames")
	{
		sync.play({{0, 4096, 0}});
		sync.play({{0, 4096, 96000}}); // 2 s on: frame 50 at 25 fps
		REQUIRE(sync.mtc().size() >= 2);
		CHECK(sync.mtc()[0] == Sent{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x02, 0x00, 0xF7}});
		CHECK(sync.mtc()[1].bytes == std::vector<int>{0xF1, 0x00}); // the next full timecode's piece 0
	}
	SECTION("a stopped generator that never ran sends nothing")
	{
		sync.play({}, 4096, 48000);
		CHECK(sync.mtc().empty());
	}
	SECTION("a locate while stopped positions the receiver at the new cursor")
	{
		sync.play({{0, 1000, 0}}, 1000);
		sync.play({}, 1000, 48000); // the stop: the full frame of 00:00:01:00
		REQUIRE(sync.mtc().size() == 1);
		sync.play({}, 1000, 96000); // a locate while stopped: 00:00:02:00
		CHECK(sync.mtc() == std::vector<Sent>{{0, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x02, 0x00, 0xF7}}});
		sync.play({}, 1000, 96000); // the same place again: nothing more
		CHECK(sync.mtc().empty());
	}
}

TEST_CASE("sync.set sends MIDI clock and timecode to MIDI output ports", "[integration]")
{
	Setup setup;
	std::vector<Arrived> clock;
	std::vector<Arrived> mtc;
	const std::unique_ptr<gnubase::midi::Input> clockInput = setup.backend.openInput("Synth", keepSystem(setup, clock));
	const std::unique_ptr<gnubase::midi::Input> mtcInput = setup.backend.openInput("Drums", keepSystem(setup, mtc));
	const Json defaults = run(setup.client, "sync.get");
	CHECK(defaults.at("midiClock").at("ports").empty());
	CHECK(defaults.at("midiClock").at("followsProjectPosition") == true);
	CHECK(defaults.at("mtc").at("followsProjectTime") == true);
	const Json set = run(setup.client, "sync.set",
		{{"midiClock", {{"ports", {"dummy/out/Synth"}}}}, {"mtc", {{"ports", {"dummy/out/Drums"}}}}});
	CHECK(gnubase::test::waitForEvent(setup.client, "sync.changed") == set);
	CHECK(set == run(setup.client, "sync.get"));
	CHECK(set.at("midiClock").at("alwaysSendStart") == false);
	CHECK_THAT(
		reject(setup.client, "sync.set", {{"midiClock", {{"port", "dummy/out/Synth"}}}}), ContainsSubstring("port"));
	CHECK_THAT(reject(setup.client, "sync.set", {{"mtc", {{"ports", {"dummy/out/Synth", "dummy/out/Synth"}}}}}),
		ContainsSubstring("dummy/out/Synth is listed twice"));
	CHECK(run(setup.client, "sync.get") == set);
	setup.play(0);
	const std::vector<Arrived> clocks = setup.waitFor(clock, 7);
	REQUIRE(clocks.size() == 7);
	CHECK(clocks[0].bytes == std::vector<int>{0xF2});
	CHECK(clocks[1].bytes == std::vector<int>{0xFA});
	CHECK(clocks[6].bytes == std::vector<int>{0xF8});
	CHECK(clocks[6].time - clocks[2].time == 83333333); // 4000 frames at 48 kHz
	const std::vector<Arrived> frames = setup.waitFor(mtc, 10);
	REQUIRE(frames.size() == 10);
	CHECK(frames[0].bytes == std::vector<int>{0xF0});   // the full-frame SysEx first
	CHECK(frames[9].time - frames[1].time == 80000000); // 8 quarter frames at 25 fps
}

TEST_CASE("the synchronization setup stays after a restart, without values that don't fit", "[integration]")
{
	const gnubase::test::TempDir dir;
	Json set;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path(), {});
		Client client(engine);
		run(client, "sync.set",
			{{"midiClock", {{"ports", {"dummy/out/Synth"}}, {"sendInStop", true}, {"followsProjectPosition", false}}},
				{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}, {"deviceId", 42}}},
				{"sources", {{"timecode", "mtc"}, {"lockFrames", 7}}}});
		set = run(client, "sync.set", {{"mtc", {{"ports", {"dummy/out/Drums"}}, {"followsProjectTime", false}}}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path(), {});
	Client client(engine);
	CHECK(run(client, "sync.get") == set);
	CHECK(run(client, "sync.get").at("midiClock").at("followsProjectPosition") == false);
	CHECK(run(client, "sync.get").at("mtc").at("followsProjectTime") == false);
	CHECK(run(client, "sync.get").at("machineControl") ==
		Json{{"active", true}, {"input", ""}, {"output", "dummy/out/Synth"}, {"deviceId", 42}, {"tracks", 4}});
	run(client, "settings.set", {{"key", "sync.setup"}, {"value", {{"sources", {{"lockFrames", "many"}}}}}});
	CHECK(run(client, "sync.get") == set);
	run(client, "settings.set",
		{{"key", "sync.setup"},
			{"value", {{"midiClock", {{"ports", {"dummy/out/Synth", "dummy/out/Drums", "dummy/out/Synth"}}}}}}});
	CHECK(run(client, "sync.get") == set);
	run(client, "settings.reset", {{"key", "sync.setup"}});
	CHECK(run(client, "sync.get").at("sources").at("lockFrames") == 2);
}

TEST_CASE("sync.set while playing stops the clock at the ports it leaves and starts it with the song position at new "
		  "ones",
	"[integration]")
{
	Setup setup;
	std::vector<Arrived> synth;
	std::vector<Arrived> drums;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSystem(setup, synth));
	const std::unique_ptr<gnubase::midi::Input> drumsInput = setup.backend.openInput("Drums", keepSystem(setup, drums));
	run(setup.client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Synth"}}}}});
	setup.play(0);
	REQUIRE(setup.waitFor(synth, 7).size() == 7); // the song position, Start and 5 clocks
	run(setup.client, "sync.set", {{"midiClock", {{"ports", {"dummy/out/Drums"}}}}});
	setup.render();
	const std::vector<Arrived> stopped = setup.waitFor(synth, 8);
	REQUIRE(stopped.size() == 8);
	CHECK(stopped.back().bytes == std::vector<int>{0xFC});
	const std::vector<Arrived> started = setup.waitFor(drums, 3);
	REQUIRE(started.size() >= 3);
	CHECK(started[0].bytes == std::vector<int>{0xF2});
	CHECK(started[1].bytes == std::vector<int>{0xFB});
	CHECK(started[2].bytes == std::vector<int>{0xF8});
}

TEST_CASE("MMC master sends the transport commands to the machine control output, and Play waits for the timecode",
	"[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	// The engine opens the Synth input too, to follow the timecode the machine sends back.
	run(setup.client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", true}});
	const Json set = run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}, {"deviceId", 127}}},
			{"sources",
				{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"},
					{"dropOutFrames", 100}}}});
	CHECK(set.at("machineControl") ==
		Json{{"active", true}, {"input", ""}, {"output", "dummy/out/Synth"}, {"deviceId", 127}, {"tracks", 4}});
	CHECK(gnubase::test::waitForEvent(setup.client, "sync.changed") == set);
	CHECK_THAT(
		reject(setup.client, "sync.set", {{"machineControl", {{"deviceId", 128}}}}), ContainsSubstring("deviceId"));
	CHECK_THAT(
		reject(setup.client, "sync.set", {{"machineControl", {{"active", "yes"}}}}), ContainsSubstring("active"));
	CHECK(run(setup.client, "sync.get") == set);
	run(setup.client, "audio.render", {{"frames", 64}}); // the settings reach the audio thread

	// The locate command: 44 06 01 hr mn sc fr sf — 6 bytes, the target point, the time with its subframes. 48000
	// samples at 48 kHz are 00:00:01:00 at 25 fps (code 1 in the hours byte).
	const std::vector<int> locateAtOneSecond = {
		0xF0, 0x7F, 0x7F, 0x06, 0x44, 0x06, 0x01, 0x20, 0x00, 0x01, 0x00, 0x00, 0xF7};
	run(setup.client, "transport.locate", {{"position", 48000}});
	std::vector<std::vector<int>> messages = setup.waitFor(mmc, 1);
	REQUIRE(messages.size() == 1);
	CHECK(messages[0] == locateAtOneSecond);

	// Play: locate at the cursor (48000, where the locate above went) and play, and playback waits for the incoming
	// timecode instead of starting.
	run(setup.client, "transport.play");
	messages = setup.waitFor(mmc, 3);
	REQUIRE(messages.size() == 3);
	CHECK(messages[1] == locateAtOneSecond);
	CHECK(messages[2] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x02, 0xF7});
	CHECK(run(setup.client, "transport.get").at("playing") == false);

	// The machine starts and sends timecode: 00:00:10:00 at 25 fps, long ago, as at a MIDI input.
	const std::unique_ptr<gnubase::midi::Output> synth = setup.backend.openOutput("Synth");
	const auto sendTimecode = [&synth]
	{
		const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
		for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72, 0x02})
		{
			gnubase::audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			synth->send(message, past);
		}
	};
	sendTimecode();
	run(setup.client, "audio.render", {{"frames", 7 * 4096}});
	CHECK(run(setup.client, "transport.get").at("playing") == true); // locked: playback started where the timecode is
	CHECK(run(setup.client, "sync.get").at("status") == Json{{"locked", true}, {"frameRate", "25"}});

	// Record and stop go to the machine as well.
	run(setup.client, "transport.record", {{"record", true}});
	run(setup.client, "transport.stop");
	messages = setup.waitFor(mmc, 5);
	REQUIRE(messages.size() == 5);
	CHECK(messages[3] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x06, 0xF7}); // Record Strobe
	CHECK(messages[4] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x01, 0xF7}); // Stop
}

TEST_CASE(
	"MMC master with the timecode source internal sends locate and play, and playback starts at once", "[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}}},
			{"sources", {{"externalSync", true}, {"timecode", "internal"}}}});
	run(setup.client, "audio.render", {{"frames", 64}});
	run(setup.client, "transport.locate", {{"position", 48000}});
	std::vector<std::vector<int>> messages = setup.waitFor(mmc, 1);
	REQUIRE(messages.size() == 1);
	CHECK(
		messages[0] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x44, 0x06, 0x01, 0x20, 0x00, 0x01, 0x00, 0x00, 0xF7});
	run(setup.client, "transport.play");
	messages = setup.waitFor(mmc, 3);
	REQUIRE(messages.size() == 3);
	CHECK(
		messages[1] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x44, 0x06, 0x01, 0x20, 0x00, 0x01, 0x00, 0x00, 0xF7});
	CHECK(messages[2] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x02, 0xF7});
	CHECK(run(setup.client, "transport.get").at("playing") == true); // the source is internal: it starts at once
}

// A record asked for while MMC master waits for the timecode: the machine gets locate, play and the record command,
// and recording starts where the timecode locks (reference manual p. 1513).
TEST_CASE("record from stop with MMC master and MTC starts recording where the timecode locks", "[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	run(setup.client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", true}});
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}}},
			{"sources",
				{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"},
					{"dropOutFrames", 100}}}});
	run(setup.client, "audio.render", {{"frames", 64}});

	run(setup.client, "transport.record", {{"record", true}});
	const std::vector<std::vector<int>> messages = setup.waitFor(mmc, 3);
	REQUIRE(messages.size() == 3);
	// The locate at the cursor (0): 00:00:00:00 at 25 fps.
	CHECK(
		messages[0] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x44, 0x06, 0x01, 0x20, 0x00, 0x00, 0x00, 0x00, 0xF7});
	CHECK(messages[1] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x02, 0xF7}); // Play
	CHECK(messages[2] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x06, 0xF7}); // Record Strobe
	Json transport = run(setup.client, "transport.get");
	CHECK(transport.at("playing") == false);
	CHECK(transport.at("recording") == false);

	// The machine starts recording and sends timecode: 00:00:10:00 at 25 fps, long ago.
	const std::unique_ptr<gnubase::midi::Output> synth = setup.backend.openOutput("Synth");
	const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
	for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72, 0x02})
	{
		gnubase::audio::MidiMessage message;
		message.size = 2;
		message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
		synth->send(message, past);
	}
	run(setup.client, "audio.render", {{"frames", 7 * 4096}});
	transport = run(setup.client, "transport.get");
	CHECK(transport.at("playing") == true);   // locked
	CHECK(transport.at("recording") == true); // and recording runs
}

TEST_CASE("Re-Record while following the timecode with MMC master records again where it locks", "[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	run(setup.client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", true}});
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}}},
			{"sources",
				{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"},
					{"dropOutFrames",
						100}}}}); // the timecode the test sends once lasts through the renders (100 frames)
	run(setup.client, "transport.set", {{"recordMode", "reRecord"}});
	run(setup.client, "audio.render", {{"frames", 64}});

	const std::unique_ptr<gnubase::midi::Output> synth = setup.backend.openOutput("Synth");
	const auto sendTimecode = [&synth]
	{
		const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
		for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72, 0x02})
		{
			gnubase::audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			synth->send(message, past);
		}
	};
	sendTimecode();
	run(setup.client, "audio.render", {{"frames", 7 * 4096}});
	REQUIRE(run(setup.client, "transport.get").at("playing") == true); // locked
	run(setup.client, "transport.record", {{"record", true}});
	setup.render();
	CHECK(run(setup.client, "transport.get").at("recording") == true); // punched in

	// Re-Record: the running recording is replaced, the machine gets locate, play and record again, and playback
	// waits for the timecode once more.
	run(setup.client, "transport.record", {{"record", true}});
	// The first punch-in sent only the record command; the Re-Record sends locate, play and record again, the
	// locate at where the recording had started (00:00:10:19 here, not the cursor).
	std::vector<std::vector<int>> messages = setup.waitFor(mmc, 4);
	REQUIRE(messages.size() == 4);
	REQUIRE(messages[1].size() == 13);
	CHECK(std::vector<int>(messages[1].begin(), messages[1].begin() + 8) ==
		std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x44, 0x06, 0x01, 0x20}); // a locate at 25 fps
	CHECK(messages[1][8] == 0x00);
	CHECK(messages[1][9] == 0x0A); // 10 s
	CHECK(messages[2] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x02, 0xF7});
	CHECK(messages[3] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x06, 0xF7});
	Json transport = run(setup.client, "transport.get");
	CHECK(transport.at("playing") == false);
	CHECK(transport.at("recording") == false);

	setup.render(); // applies the stop: the follower resets and waits for timecode afresh
	sendTimecode(); // the machine starts again from where it was recorded from
	run(setup.client, "audio.render", {{"frames", 7 * 4096}});
	transport = run(setup.client, "transport.get");
	CHECK(transport.at("playing") == true);
	CHECK(transport.at("recording") == true); // the new recording runs
}

TEST_CASE("the MMC locate goes where recording starts, with recordStart leftLocator", "[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	run(setup.client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", true}});
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}}},
			{"sources", {{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"}}}});
	run(setup.client, "transport.set", {{"recordStart", "leftLocator"}, {"left", 96000}}); // 2 s on
	run(setup.client, "transport.locate", {{"position", 24000}});                          // the cursor: 0.5 s on
	run(setup.client, "audio.render", {{"frames", 64}});
	setup.waitFor(mmc, 1); // the locate's command, at the cursor

	run(setup.client, "transport.record", {{"record", true}});
	const std::vector<std::vector<int>> messages = setup.waitFor(mmc, 4);
	REQUIRE(messages.size() == 4);
	// The record's locate is at the left locator, 00:00:02:00, not at the cursor.
	CHECK(
		messages[1] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x44, 0x06, 0x01, 0x20, 0x00, 0x02, 0x00, 0x00, 0xF7});
	CHECK(messages[2] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x02, 0xF7});
	CHECK(messages[3] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x06, 0xF7});
}

TEST_CASE("Play with MMC master and no machine control output there is refused with a reason", "[integration]")
{
	Setup setup;
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}}},
			{"sources", {{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"}}}});
	run(setup.client, "audio.render", {{"frames", 64}});
	CHECK_THAT(reject(setup.client, "transport.play", Json::object()), ContainsSubstring("machine control output"));
	CHECK(run(setup.client, "transport.get").at("playing") == false);

	// One that is gone (never connected) says so as well.
	run(setup.client, "sync.set", {{"machineControl", {{"output", "dummy/out/Unused"}}}});
	CHECK_THAT(reject(setup.client, "transport.play", Json::object()), ContainsSubstring("dummy/out/Unused"));
	CHECK(run(setup.client, "transport.get").at("playing") == false);
}

// A record that waits for the timecode to lock (p. 1513) is counted in transport.get's recordWaiting, Record cancels
// it, and it is off as soon as MMC master no longer waits, so that no later playback starts a recording.
TEST_CASE("a record waiting for the timecode is cancelled by Record, and off when MMC master no longer waits",
	"[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	run(setup.client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", true}});
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}}},
			{"sources",
				{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"},
					{"dropOutFrames", 100}}}});
	run(setup.client, "audio.render", {{"frames", 64}});

	run(setup.client, "transport.record", {{"record", true}});
	REQUIRE(setup.waitFor(mmc, 3).size() == 3); // locate, play, Record Strobe
	Json transport = run(setup.client, "transport.get");
	CHECK(transport.at("recording") == false);
	CHECK(transport.at("recordWaiting") == true); // it waits for the timecode to lock

	// Record again cancels the waiting record: the machine gets Record Exit.
	run(setup.client, "transport.toggle", {{"setting", "record"}});
	const std::vector<std::vector<int>> messages = setup.waitFor(mmc, 4);
	REQUIRE(messages.size() == 4);
	CHECK(messages[3] == std::vector<int>{0xF0, 0x7F, 0x7F, 0x06, 0x07, 0xF7}); // Record Exit
	transport = run(setup.client, "transport.get");
	CHECK(transport.at("recordWaiting") == false);
	CHECK(transport.at("recording") == false);

	// Asked for again, it waits again.
	run(setup.client, "transport.record", {{"record", true}});
	REQUIRE(setup.waitFor(mmc, 7).size() == 7);
	CHECK(run(setup.client, "transport.get").at("recordWaiting") == true);

	// MMC master off while it waits: the wait is off, and the timecode that locks then starts playback without a
	// recording.
	run(setup.client, "sync.set", {{"machineControl", {{"active", false}}}});
	CHECK(run(setup.client, "transport.get").at("recordWaiting") == false);
	const std::unique_ptr<gnubase::midi::Output> synth = setup.backend.openOutput("Synth");
	const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
	for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72, 0x02}) // 00:00:10:00 at 25 fps
	{
		gnubase::audio::MidiMessage message;
		message.size = 2;
		message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
		synth->send(message, past);
	}
	run(setup.client, "audio.render", {{"frames", 7 * 4096}});
	transport = run(setup.client, "transport.get");
	CHECK(transport.at("playing") == true);    // locked to the timecode
	CHECK(transport.at("recording") == false); // and no recording started
}

// Another project opens while a record waits for the timecode: the wait is off, and the timecode that locks then
// starts playback without a recording.
TEST_CASE("a record waiting for the timecode is off when another project opens", "[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	run(setup.client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", true}});
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}}},
			{"sources",
				{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"},
					{"dropOutFrames", 100}}}});
	run(setup.client, "audio.render", {{"frames", 64}});
	run(setup.client, "transport.record", {{"record", true}});
	REQUIRE(setup.waitFor(mmc, 3).size() == 3);
	CHECK(run(setup.client, "transport.get").at("recordWaiting") == true);

	run(setup.client, "project.new");
	run(setup.client, "audio.render", {{"frames", 64}}); // the opened project places the transport
	CHECK(run(setup.client, "transport.get").at("recordWaiting") == false);

	const std::unique_ptr<gnubase::midi::Output> synth = setup.backend.openOutput("Synth");
	const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
	for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72, 0x02}) // 00:00:10:00 at 25 fps
	{
		gnubase::audio::MidiMessage message;
		message.size = 2;
		message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
		synth->send(message, past);
	}
	run(setup.client, "audio.render", {{"frames", 7 * 4096}});
	const Json transport = run(setup.client, "transport.get");
	CHECK(transport.at("playing") == true);    // locked to the timecode
	CHECK(transport.at("recording") == false); // and no recording started
}

// A Re-Record that MMC master can't tell the machine about is refused before the running recording is thrown away.
TEST_CASE("a Re-Record with MMC master and no machine control output there is refused and keeps the recording",
	"[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	run(setup.client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", true}});
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Synth"}}},
			{"sources",
				{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"},
					{"dropOutFrames", 100}}}});
	run(setup.client, "transport.set", {{"recordMode", "reRecord"}});
	run(setup.client, "audio.render", {{"frames", 64}});

	const std::unique_ptr<gnubase::midi::Output> synth = setup.backend.openOutput("Synth");
	const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
	for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72, 0x02}) // 00:00:10:00 at 25 fps
	{
		gnubase::audio::MidiMessage message;
		message.size = 2;
		message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
		synth->send(message, past);
	}
	run(setup.client, "audio.render", {{"frames", 7 * 4096}});
	REQUIRE(run(setup.client, "transport.get").at("playing") == true); // locked
	run(setup.client, "transport.record", {{"record", true}});
	setup.render();
	REQUIRE(run(setup.client, "transport.get").at("recording") == true); // punched in

	// The machine control output is gone now: the Re-Record is refused and the running recording stays.
	run(setup.client, "sync.set", {{"machineControl", {{"output", "dummy/out/Unused"}}}});
	CHECK_THAT(reject(setup.client, "transport.record", {{"record", true}}), ContainsSubstring("dummy/out/Unused"));
	CHECK(run(setup.client, "transport.get").at("recording") == true);
}

// With the timecode source internal, a record with MMC master and no machine control output is refused as a play is.
TEST_CASE("Record with MMC master, the source internal and no machine control output there is refused with a reason",
	"[integration]")
{
	Setup setup;
	run(setup.client, "sync.set",
		{{"machineControl", {{"active", true}}}, {"sources", {{"externalSync", true}, {"timecode", "internal"}}}});
	run(setup.client, "audio.render", {{"frames", 64}});
	CHECK_THAT(
		reject(setup.client, "transport.record", {{"record", true}}), ContainsSubstring("machine control output"));
	Json transport = run(setup.client, "transport.get");
	CHECK(transport.at("recording") == false);
	CHECK(transport.at("playing") == false);

	// One that is gone (never connected) says so as well.
	run(setup.client, "sync.set", {{"machineControl", {{"output", "dummy/out/Unused"}}}});
	CHECK_THAT(reject(setup.client, "transport.record", {{"record", true}}), ContainsSubstring("dummy/out/Unused"));
	CHECK(run(setup.client, "transport.get").at("recording") == false);
}

TEST_CASE("without MMC master active the transport commands go nowhere, and Play starts on the internal clock",
	"[integration]")
{
	Setup setup;
	std::vector<std::vector<int>> mmc;
	const std::unique_ptr<gnubase::midi::Input> synthInput = setup.backend.openInput("Synth", keepSysex(setup, mmc));
	run(setup.client, "sync.set",
		{{"machineControl", {{"output", "dummy/out/Synth"}}},
			{"sources", {{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Synth"}}}});
	run(setup.client, "audio.render", {{"frames", 64}});
	run(setup.client, "transport.locate", {{"position", 48000}});
	run(setup.client, "transport.play");
	CHECK(run(setup.client, "transport.get").at("playing") == true); // no MMC master: the internal clock starts it
	setup.render();
	setup.render();
	CHECK(setup.waitFor(mmc, 0).empty()); // nothing was sent to the machine
}
