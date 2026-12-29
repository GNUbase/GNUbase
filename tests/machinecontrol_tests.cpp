// SPDX-License-Identifier: GPL-3.0-or-later
// MIDI machine control (#197, reference manual pp. 1511-1513). Receiving: the machine control input (sync.set
// machineControlInput) gets the SysEx commands of the master machine, addressed to its device id or to all (127), and
// the transport follows them; Record Strobe and Record Exit punch in and out, as transport.record does, and Track
// Record Ready arms the audio tracks. Sending: the MMC Master Panel's machine (sync.machine), at machineControl's
// ports.
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// An engine with the dummy MIDI loopbacks "Deck" (the machine) and "Other", on the dummy device in blocks of 4096
	// frames, with the machine control input active at Deck and the device id 42.
	struct Setup
	{
		Setup()
		{
			auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
			backend = dummy.get();
			backend->addLoopback("Deck");
			backend->addLoopback("Other");
			std::vector<std::unique_ptr<gnubase::midi::Backend>> backends;
			backends.push_back(std::move(dummy));
			engine =
				std::make_unique<Engine>(gnubase::audio::makeBackends(), std::filesystem::path(), std::move(backends));
			client = std::make_unique<Client>(*engine);
			run(*client, "audio.setDevice", {{"blockSize", 4096}, {"inputChannels", 0}});
			const Json set = run(*client, "sync.set",
				{{"machineControlInput", {{"active", true}, {"input", "dummy/in/Deck"}, {"deviceId", 42}}}});
			CHECK(set.at("machineControlInput") ==
				Json{{"active", true}, {"input", "dummy/in/Deck"}, {"output", ""}, {"deviceId", 42}});
			run(*client, "audio.render", {{"frames", 64}}); // the settings reach the audio thread
		}

		// An MMC command: F0 7F <deviceId> 06 <command and data> F7; a response has 07.
		static std::vector<uint8_t> mmc(uint8_t device, const std::vector<uint8_t>& command, uint8_t kind = 0x06)
		{
			std::vector<uint8_t> bytes{0xF0, 0x7F, device, kind};
			bytes.insert(bytes.end(), command.begin(), command.end());
			bytes.push_back(0xF7);
			return bytes;
		}

		// Sends a SysEx to a loopback, as the machine would: long ago, so that it lands in the next block.
		static void send(gnubase::midi::Output& output, const std::vector<uint8_t>& bytes)
		{
			gnubase::audio::MidiMessage message;
			message.size = static_cast<uint8_t>(bytes.size());
			std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
			output.send(message, gnubase::hostTime() - 1000000000);
		}

		// Renders blocks until the condition holds, at most 10 s; whether it got there. The render's loop takes the
		// input and polls the machine control commands, and the posted command runs before the next one.
		template <typename Condition> bool wait(Condition&& condition)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			for (;;)
			{
				run(*client, "audio.render", {{"frames", 256}});
				if (condition())
					return true;
				if (std::chrono::steady_clock::now() > deadline)
					return false;
			}
		}

		bool playing() const { return run(*client, "transport.get").at("playing").get<bool>(); }
		int64_t position() const { return run(*client, "transport.get").at("position").get<int64_t>(); }

		gnubase::midi::DummyBackend* backend;
		std::unique_ptr<Engine> engine;
		std::unique_ptr<Client> client;
	};
}

TEST_CASE("the machine control input's MMC commands move the transport", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	const std::unique_ptr<gnubase::midi::Output> other = setup.backend->openOutput("Other");

	// Play, addressed to our device id 42.
	Setup::send(*deck, Setup::mmc(42, {0x02}));
	CHECK(setup.wait([&] { return setup.playing(); }));
	// Stop.
	Setup::send(*deck, Setup::mmc(42, {0x01}));
	CHECK(setup.wait([&] { return !setup.playing(); }));
	// Deferred play (03) plays as well, and so does a command to all devices (127).
	Setup::send(*deck, Setup::mmc(42, {0x03}));
	CHECK(setup.wait([&] { return setup.playing(); }));
	Setup::send(*deck, Setup::mmc(42, {0x01}));
	CHECK(setup.wait([&] { return !setup.playing(); }));
	Setup::send(*deck, Setup::mmc(127, {0x02}));
	CHECK(setup.wait([&] { return setup.playing(); }));
	Setup::send(*deck, Setup::mmc(42, {0x01}));
	CHECK(setup.wait([&] { return !setup.playing(); }));

	// A command for another machine, and one that comes in at another input, are ignored.
	Setup::send(*deck, Setup::mmc(43, {0x02}));
	Setup::send(*other, Setup::mmc(42, {0x02}));
	run(client, "audio.render", {{"frames", 4 * 4096}});
	CHECK(!setup.playing());

	// The locate command, while stopped: 00:00:10:00 at 25 fps (the frame count code 1 in the hours byte's bits 5-6)
	// is 480000 samples in the default project (start time 0, 48 kHz).
	Setup::send(*deck, Setup::mmc(42, {0x44, 0x06, 0x01, 0x20, 0x00, 0x0A, 0x00, 0x00}));
	CHECK(setup.wait([&] { return setup.position() == 480000; }));
	CHECK(!setup.playing());
	// A locate that isn't the target-point form (06 01) is ignored.
	Setup::send(*deck, Setup::mmc(42, {0x44, 0x06, 0x00, 0x20, 0x00, 0x0A, 0x00, 0x00}));
	run(client, "audio.render", {{"frames", 4 * 4096}});
	CHECK(setup.position() == 480000);
}

TEST_CASE("the machine control input's record commands start and end recording", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	const auto recording = [&client] { return run(client, "transport.get").at("recording").get<bool>(); };
	REQUIRE(!recording());

	// Record Strobe (06) carries no data: it punches in, as the transport's record command does — from stop, playback
	// starts as with play and recording where playback would start.
	Setup::send(*deck, Setup::mmc(42, {0x06}));
	CHECK(setup.wait([&] { return recording(); }));
	CHECK(setup.playing());
	// Record Exit (07) punches out: playback goes on.
	Setup::send(*deck, Setup::mmc(42, {0x07}));
	CHECK(setup.wait([&] { return !recording(); }));
	CHECK(setup.playing());
}

TEST_CASE("Track Record Ready arms the audio tracks, and Read gets the position", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	std::vector<uint64_t> channels;
	for (const char* type : {"audio", "midi", "audio", "audio"}) // the machine's tracks 1 to 3 are the audio tracks
		channels.push_back(run(client, "track.add", {{"type", type}}).at("channel").at("id").get<uint64_t>());
	const auto armed = [&]
	{
		std::vector<bool> on;
		const Json project = run(client, "project.get");
		for (const uint64_t id : channels)
			for (const Json& channel : project.at("channels"))
				if (channel.at("id") == id)
					on.push_back(channel.at("recordEnable").get<bool>());
		return on;
	};
	run(client, "channel.set", {{"channel", channels[1]}, {"recordEnable", true}});

	// Write: a byte of the bitmap has 7 tracks, and the first audio track is bit 5 of byte 0. Tracks 1 and 3 on; then
	// only track 2, and the byte with track 3 left out, which is off.
	Setup::send(*deck, Setup::mmc(42, {0x40, 0x04, 0x4F, 0x02, 0x20, 0x01}));
	CHECK(setup.wait([&] { return armed() == std::vector<bool>{true, true, false, true}; }));
	Setup::send(*deck, Setup::mmc(42, {0x40, 0x03, 0x4F, 0x01, 0x40}));
	CHECK(setup.wait([&] { return armed() == std::vector<bool>{false, true, true, false}; }));
	// Masked Write: byte 0, only track 1's bit, on. In the same message, play.
	Setup::send(*deck, Setup::mmc(42, {0x41, 0x04, 0x4F, 0x00, 0x20, 0x7F, 0x02}));
	CHECK(setup.wait([&] { return setup.playing(); }));
	CHECK(armed() == std::vector<bool>{true, true, true, false});
	run(client, "transport.stop");
	// Cut short, or another field: ignored, and what follows still counts.
	Setup::send(*deck, Setup::mmc(42, {0x40, 0x05, 0x4F, 0x03, 0x00}));
	Setup::send(*deck, Setup::mmc(42, {0x40, 0x03, 0x4F, 0x05, 0x00}));
	Setup::send(*deck, Setup::mmc(42, {0x40, 0x03, 0x4C, 0x01, 0x00, 0x02}));
	CHECK(setup.wait([&] { return setup.playing(); }));
	CHECK(armed() == std::vector<bool>{true, true, true, false});
	run(client, "transport.stop");

	// Read (42) of the Selected Time Code (01): the position goes to the machine control input's output.
	std::vector<std::vector<uint8_t>> sent;
	std::mutex mutex;
	const std::unique_ptr<gnubase::midi::Input> other = setup.backend->openInput("Other",
		[&](const gnubase::audio::MidiMessage& message, gnubase::HostTime)
		{
			const std::scoped_lock lock(mutex);
			sent.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
		});
	run(client, "sync.set", {{"machineControlInput", {{"output", "dummy/out/Other"}}}});
	run(client, "transport.locate", {{"position", 480000 + (3 * 1920) + 480}}); // 00:00:10:03 and a quarter at 25 fps
	Setup::send(*deck, Setup::mmc(127, {0x42, 0x02, 0x02, 0x01}));
	CHECK(setup.wait(
		[&]
		{
			const std::scoped_lock lock(mutex);
			return !sent.empty();
		}));
	const std::scoped_lock lock(mutex);
	CHECK(sent == std::vector<std::vector<uint8_t>>{Setup::mmc(42, {0x01, 0x20, 0x00, 0x0A, 0x03, 0x19}, 0x07)});
}

TEST_CASE("Read answers with GNUbase's motion state and record status", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	std::vector<std::vector<uint8_t>> sent;
	std::mutex mutex;
	const std::unique_ptr<gnubase::midi::Input> other = setup.backend->openInput("Other",
		[&](const gnubase::audio::MidiMessage& message, gnubase::HostTime)
		{
			const std::scoped_lock lock(mutex);
			sent.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
		});
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	run(client, "sync.set", {{"machineControlInput", {{"output", "dummy/out/Other"}}}});
	const auto answered = [&](size_t count)
	{
		return setup.wait(
			[&]
			{
				const std::scoped_lock lock(mutex);
				return sent.size() == count;
			});
	};
	// Stopped: Motion Control Tally (48) with state Stop (01), no process (7F) and both successes achieved (11);
	// Record Status (4D) with activity none (00); and the Selected Time Code (01) 00:00:00:00 at 25 fps.
	Setup::send(*deck, Setup::mmc(42, {0x42, 0x03, 0x48, 0x4D, 0x01}));
	REQUIRE(answered(1));
	{
		const std::scoped_lock lock(mutex);
		CHECK(sent[0] ==
			Setup::mmc(42, {0x48, 0x03, 0x01, 0x7F, 0x11, 0x4D, 0x01, 0x00, 0x01, 0x20, 0x00, 0x00, 0x00, 0x00}, 0x07));
	}
	// Playing and recording: Play (02) and activity recording (01).
	Setup::send(*deck, Setup::mmc(42, {0x02}));
	REQUIRE(setup.wait([&] { return setup.playing(); }));
	Setup::send(*deck, Setup::mmc(42, {0x06}));
	REQUIRE(setup.wait([&] { return run(client, "transport.get").at("recording").get<bool>(); }));
	Setup::send(*deck, Setup::mmc(42, {0x42, 0x02, 0x48, 0x4D}));
	REQUIRE(answered(2));
	{
		const std::scoped_lock lock(mutex);
		CHECK(sent[1] == Setup::mmc(42, {0x48, 0x03, 0x02, 0x7F, 0x11, 0x4D, 0x01, 0x01}, 0x07));
	}
}

TEST_CASE("Track Record Ready sets each track alone in a link group that links record enable", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	std::vector<uint64_t> channels;
	channels.reserve(2);
	for (int i = 0; i < 2; ++i)
		channels.push_back(run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<uint64_t>());
	run(client, "linkGroup.add", {{"channels", channels}, {"record", true}});
	const auto armed = [&]
	{
		std::vector<bool> on;
		const Json project = run(client, "project.get");
		for (const uint64_t id : channels)
			for (const Json& channel : project.at("channels"))
				if (channel.at("id") == id)
					on.push_back(channel.at("recordEnable").get<bool>());
		return on;
	};
	// Each message ends with a Play, which shows when it was applied.
	const auto apply = [&](std::vector<uint8_t> command)
	{
		command.push_back(0x02);
		Setup::send(*deck, Setup::mmc(42, command));
		REQUIRE(setup.wait([&] { return setup.playing(); }));
		run(client, "transport.stop");
	};
	apply({0x40, 0x03, 0x4F, 0x01, 0x20}); // Write: only track 1
	CHECK(armed() == std::vector<bool>{true, false});
	apply({0x41, 0x04, 0x4F, 0x00, 0x40, 0x40}); // Masked Write: track 2 on
	CHECK(armed() == std::vector<bool>{true, true});
	apply({0x40, 0x03, 0x4F, 0x01, 0x40}); // Write: only track 2
	CHECK(armed() == std::vector<bool>{false, true});
	apply({0x41, 0x04, 0x4F, 0x00, 0x20, 0x20}); // Masked Write: track 1 on
	apply({0x41, 0x04, 0x4F, 0x00, 0x40, 0x00}); // and track 2 off
	CHECK(armed() == std::vector<bool>{true, false});
}

TEST_CASE("the MMC Master Panel's machine is armed, controlled and asked for its timecode", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	std::vector<std::vector<uint8_t>> sent;
	std::mutex mutex;
	const std::unique_ptr<gnubase::midi::Input> other = setup.backend->openInput("Other",
		[&](const gnubase::audio::MidiMessage& message, gnubase::HostTime)
		{
			const std::scoped_lock lock(mutex);
			sent.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
		});
	// What the machine got since the last call, without the polls for its timecode.
	const std::vector<uint8_t> poll = Setup::mmc(7, {0x42, 0x03, 0x01, 0x48, 0x4D});
	const auto taken = [&]
	{
		const std::scoped_lock lock(mutex);
		std::vector<std::vector<uint8_t>> commands;
		for (std::vector<uint8_t>& message : std::exchange(sent, {}))
			if (message != poll)
				commands.push_back(std::move(message));
		return commands;
	};
	const Json off{{"online", false}, {"connected", false}, {"timecode", nullptr}, {"motion", nullptr},
		{"recording", nullptr}, {"armed", Json::array()}};
	CHECK(run(client, "sync.machine") == off);
	CHECK_THAT(client.call("sync.setMachine", {{"online", true}}).error, ContainsSubstring("not connected"));
	CHECK_THAT(client.call("sync.setMachine", {{"armed", {"1"}}}).error, ContainsSubstring("not connected"));
	CHECK(run(client, "sync.machine") == off);
	const Json set = run(client, "sync.set",
		{{"machineControl",
			{{"input", "dummy/in/Deck"}, {"output", "dummy/out/Other"}, {"deviceId", 7}, {"tracks", 10}}}});
	CHECK(set.at("machineControl").at("tracks") == 10);
	run(client, "audio.render", {{"frames", 64}});

	// Track Record Ready with all tracks: video is bit 0 of the first byte, timecode 2, A1 3, A2 4, track 1 bit 5; a
	// byte has 7 bits, so track 3 is the second byte's bit 0 and track 10 the third's.
	Json machine = run(client, "sync.setMachine", {{"armed", {"10", "1", "A2", "VD", "3"}}});
	CHECK(machine.at("armed") == Json{"1", "3", "10", "A2", "VD"});
	CHECK(taken() == std::vector<std::vector<uint8_t>>{Setup::mmc(7, {0x40, 0x05, 0x4F, 0x03, 0x31, 0x01, 0x01})});
	CHECK_THAT(client.call("sync.setMachine", {{"armed", {"11"}}}).error, ContainsSubstring("11 is no track"));
	run(client, "sync.setMachine", {{"armed", {"TC", "A1"}}});
	CHECK(taken() == std::vector<std::vector<uint8_t>>{Setup::mmc(7, {0x40, 0x05, 0x4F, 0x03, 0x0C, 0x00, 0x00})});

	// The transport commands only while it is online, which doesn't need MMC Master Active.
	CHECK_THAT(client.call("sync.machineCommand", {{"command", "play"}}).error, ContainsSubstring("online"));
	run(client, "sync.setMachine", {{"online", true}});
	for (const char* command : {"play", "stop", "fastForward", "rewind", "record"})
		run(client, "sync.machineCommand", {{"command", command}});
	CHECK(taken() ==
		std::vector<std::vector<uint8_t>>{Setup::mmc(7, {0x02}), Setup::mmc(7, {0x01}), Setup::mmc(7, {0x04}),
			Setup::mmc(7, {0x05}), Setup::mmc(7, {0x06})});
	CHECK(!setup.playing()); // the machine's transport, not the project's

	// It is polled, and its answers have its timecode; another machine's don't count.
	CHECK(setup.wait(
		[&]
		{
			const std::scoped_lock lock(mutex);
			return std::find(sent.begin(), sent.end(), poll) != sent.end();
		}));
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	Setup::send(*deck, Setup::mmc(8, {0x01, 0x20, 0x00, 0x01, 0x02, 0x00}, 0x07));
	Setup::send(*deck, Setup::mmc(7, {0x01, 0x21, 0x02, 0x03, 0x04, 0x00}, 0x07));
	run(client, "audio.render", {{"frames", 3 * 4096}});
	const Json answered = gnubase::test::waitForEvent(client, "sync.machineChanged",
		[](const Json& data)
		{
			return data.at("connected") == true;
		}).value_or(off);
	CHECK(answered.at("timecode") == "01:02:03:04");
	CHECK(answered.at("motion") == nullptr);
	CHECK(answered.at("recording") == nullptr);
	// With the motion tally and record status too, all of them are known.
	Setup::send(*deck,
		Setup::mmc(7, {0x01, 0x21, 0x02, 0x03, 0x04, 0x00, 0x48, 0x03, 0x02, 0x7F, 0x11, 0x4D, 0x01, 0x01}, 0x07));
	run(client, "audio.render", {{"frames", 3 * 4096}});
	const Json changed = gnubase::test::waitForEvent(client, "sync.machineChanged",
		[](const Json& data)
		{
			return data.at("motion") == "play";
		}).value_or(off);
	CHECK(changed.at("timecode") == "01:02:03:04");
	CHECK(changed.at("motion") == "play");
	CHECK(changed.at("recording") == true);
	// Rehearsing (4) and record pause (6) are not recording; recording (1) is.
	for (const auto& [status, recording] : {std::pair{0x04, false}, std::pair{0x01, true}, std::pair{0x06, false}})
	{
		INFO(static_cast<int>(status));
		Setup::send(*deck, Setup::mmc(7, {0x4D, 0x01, static_cast<uint8_t>(status)}, 0x07));
		run(client, "audio.render", {{"frames", 3 * 4096}});
		CHECK(gnubase::test::waitForEvent(
				  client, "sync.machineChanged", [&](const Json& data) { return data.at("recording") == recording; })
				  .value_or(off)
				  .at("recording") == recording);
	}
	// A later response with only the motion tally and record status changes those and keeps the timecode.
	Setup::send(*deck, Setup::mmc(7, {0x48, 0x03, 0x01, 0x7F, 0x11, 0x4D, 0x01, 0x00}, 0x07));
	run(client, "audio.render", {{"frames", 3 * 4096}});
	CHECK(run(client, "sync.machine").at("timecode") == "01:02:03:04");
	CHECK(run(client, "sync.machine").at("motion") == "stop");
	CHECK(run(client, "sync.machine").at("recording") == false);
	// Without an answer for a second it is gone.
	CHECK(setup.wait([&] { return run(client, "sync.machine").at("connected") == false; }));
	CHECK(run(client, "sync.machine").at("online") == true);
	CHECK(run(client, "sync.machine").at("motion") == nullptr);
	CHECK(run(client, "sync.machine").at("recording") == nullptr);

	// Fewer tracks disarm those beyond them, and another device ID is another machine.
	run(client, "sync.setMachine", {{"armed", {"2", "9"}}});
	taken();
	run(client, "sync.set", {{"machineControl", {{"tracks", 9}}}}); // disarms none
	CHECK(taken().empty());
	while (client.poll())
	{
	}
	run(client, "sync.set", {{"machineControl", {{"tracks", 8}}}});
	Json now = run(client, "sync.machine");
	CHECK(now.at("armed") == Json{"2"});
	CHECK(gnubase::test::waitForEvent(client, "sync.machineChanged") == now);
	// The machine is told too, over all of the tracks it had: 9 was in the second byte.
	CHECK(taken() == std::vector<std::vector<uint8_t>>{Setup::mmc(7, {0x40, 0x04, 0x4F, 0x02, 0x40, 0x00})});
	while (client.poll())
	{
	}
	run(client, "sync.set", {{"machineControl", {{"deviceId", 127}}}});
	CHECK(run(client, "sync.machine") == off);
	CHECK(gnubase::test::waitForEvent(client, "sync.machineChanged") == off);
}

TEST_CASE("the MMC Master Panel's machine is offline once its output is gone", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	run(client, "sync.set",
		{{"machineControl", {{"input", "dummy/in/Deck"}, {"output", "dummy/out/Other"}, {"deviceId", 7}}}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "sync.setMachine", {{"online", true}});
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	Setup::send(*deck, Setup::mmc(7, {0x01, 0x21, 0x02, 0x03, 0x04, 0x00}, 0x07));
	REQUIRE(setup.wait([&] { return run(client, "sync.machine").at("connected") == true; }));
	while (client.poll())
	{
	}
	setup.backend->removeLoopback("Other"); // within the second that an answer counts
	const Json off{{"online", false}, {"connected", false}, {"timecode", nullptr}, {"motion", nullptr},
		{"recording", nullptr}, {"armed", Json::array()}};
	CHECK(setup.wait([&] { return run(client, "sync.machine").at("online") == false; }));
	CHECK(run(client, "sync.machine") == off);
	CHECK(gnubase::test::waitForEvent(
			  client, "sync.machineChanged", [](const Json& data) { return data.at("online") == false; }) == off);
}

TEST_CASE("with MMC master, a play waits for linear timecode too", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	run(client, "sync.set",
		{{"machineControl", {{"active", true}, {"output", "dummy/out/Other"}}},
			{"sources", {{"externalSync", true}, {"timecode", "ltc"}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4 * 4096}});
	CHECK(!setup.playing()); // nothing comes in
	run(client, "sync.set", {{"sources", {{"timecode", "internal"}}}});
	run(client, "transport.play");
	CHECK(setup.wait([&] { return setup.playing(); }));
}

TEST_CASE("without a machine control input, MMC SysEx is ignored", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	SECTION("none is chosen")
	{
		run(client, "sync.set", {{"machineControlInput", {{"input", ""}}}});
	}
	SECTION("it is switched off")
	{
		run(client, "sync.set", {{"machineControlInput", {{"active", false}}}});
	}
	SECTION("the port only gets a machine's responses")
	{
		run(client, "sync.set",
			{{"machineControlInput", {{"input", "dummy/in/Other"}}}, {"machineControl", {{"input", "dummy/in/Deck"}}}});
	}
	run(client, "audio.render", {{"frames", 64}});
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	Setup::send(*deck, Setup::mmc(42, {0x02}));
	Setup::send(*deck, Setup::mmc(42, {0x44, 0x06, 0x01, 0x20, 0x00, 0x0A, 0x00, 0x00}));
	run(client, "audio.render", {{"frames", 4 * 4096}});
	CHECK(!setup.playing());
	CHECK(setup.position() == 0);
}
