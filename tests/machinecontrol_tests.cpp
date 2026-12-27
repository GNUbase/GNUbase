// SPDX-License-Identifier: GPL-3.0-or-later
// Receiving MIDI machine control (#197, reference manual pp. 1511-1513): the machine control input (sync.set
// machineControl input) gets the SysEx commands of the master machine, addressed to the machine control device id or
// to all (127), and the transport follows them; the record commands arm or disarm the audio tracks their track
// selectors name.
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;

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
	// frames, with the machine control input set to Deck and the device id 42.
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
			const Json set =
				run(*client, "sync.set", {{"machineControl", {{"input", "dummy/in/Deck"}, {"deviceId", 42}}}});
			CHECK(set.at("machineControl") ==
				Json{{"active", false}, {"input", "dummy/in/Deck"}, {"output", ""}, {"deviceId", 42}});
			run(*client, "audio.render", {{"frames", 64}}); // the settings reach the audio thread
		}

		// An MMC command: F0 7F <deviceId> 06 <command and data> F7.
		static std::vector<uint8_t> mmc(uint8_t device, std::vector<uint8_t> command)
		{
			std::vector<uint8_t> bytes{0xF0, 0x7F, device, 0x06};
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

TEST_CASE("the machine control input's record commands arm and disarm audio tracks", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	const Json first =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}}).at("track");
	const Json second =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}}).at("track");
	// Whether the track's channel is record-enabled.
	const auto armed = [&client](const Json& track)
	{
		const Json project = run(client, "project.get");
		const ObjectId channel = track.at("channel").get<ObjectId>();
		for (const Json& found : project.at("channels"))
			if (found.at("id").get<ObjectId>() == channel)
				return found.at("recordEnable").get<bool>();
		return false;
	};
	REQUIRE(!armed(first));
	REQUIRE(!armed(second));

	// Record Strobe with the track selector 2: the second audio track arms, the first doesn't.
	Setup::send(*deck, Setup::mmc(42, {0x06, 0x02}));
	CHECK(setup.wait([&] { return armed(second) && !armed(first); }));
	// Record Strobe with the selector 127 (all): the first arms too.
	Setup::send(*deck, Setup::mmc(42, {0x06, 0x7F}));
	CHECK(setup.wait([&] { return armed(first) && armed(second); }));
	// Record Exit with the selector 2 disarms the second only.
	Setup::send(*deck, Setup::mmc(42, {0x07, 0x02}));
	CHECK(setup.wait([&] { return armed(first) && !armed(second); }));
	// Record Strobe without any selector arms all, Record Exit without any disarms all.
	Setup::send(*deck, Setup::mmc(42, {0x06}));
	CHECK(setup.wait([&] { return armed(first) && armed(second); }));
	Setup::send(*deck, Setup::mmc(42, {0x07}));
	CHECK(setup.wait([&] { return !armed(first) && !armed(second); }));
}

TEST_CASE("without a machine control input, MMC SysEx is ignored", "[integration]")
{
	Setup setup;
	Client& client = *setup.client;
	run(client, "sync.set", {{"machineControl", {{"input", ""}}}});
	run(client, "audio.render", {{"frames", 64}});
	const std::unique_ptr<gnubase::midi::Output> deck = setup.backend->openOutput("Deck");
	Setup::send(*deck, Setup::mmc(42, {0x02}));
	Setup::send(*deck, Setup::mmc(42, {0x44, 0x06, 0x01, 0x20, 0x00, 0x0A, 0x00, 0x00}));
	run(client, "audio.render", {{"frames", 4 * 4096}});
	CHECK(!setup.playing());
	CHECK(setup.position() == 0);
}
