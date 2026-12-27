// SPDX-License-Identifier: GPL-3.0-or-later
// MIDI 2.0 on MIDI ports (#1871, docs/features/windows-midi-services.md): Universal MIDI Packets reach the engine and
// leave it at their full resolution, and the choice between two backends for the same devices.
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "platform/midi/ump.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr HostTime g_second = 1000000000;

	Json run(engine::Client& client, const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	audio::MidiMessage packet(uint32_t word0, uint32_t word1)
	{
		std::array<audio::MidiMessage, 4> messages;
		REQUIRE(midi::receiveMidi2Voice(word0, word1, messages) == 1);
		return messages[0];
	}

	std::vector<std::unique_ptr<midi::Backend>> list(std::unique_ptr<midi::Backend> backend)
	{
		std::vector<std::unique_ptr<midi::Backend>> backends;
		backends.push_back(std::move(backend));
		return backends;
	}

	// The packets that an input got, from any thread.
	class Packets
	{
	public:
		void add(const audio::MidiMessage& message)
		{
			const std::scoped_lock lock(m_mutex);
			m_packets.push_back(message.packet);
			m_bytes.push_back(message.bytes);
		}

		// False if the packet doesn't come within test::g_waitTimeout.
		bool waitFor(const std::array<uint32_t, 2>& packet) { return waitFor(m_packets, {packet}); }

		// The same for messages in a row, by their MIDI 1.0 bytes.
		bool waitForBytes(const std::vector<std::array<uint8_t, audio::MidiMessage::g_maxBytes>>& messages)
		{
			return waitFor(m_bytes, messages);
		}

	private:
		template <typename T> bool waitFor(const std::vector<T>& received, const std::vector<T>& wanted)
		{
			const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (std::chrono::steady_clock::now() < deadline)
			{
				{
					const std::scoped_lock lock(m_mutex);
					if (std::search(received.begin(), received.end(), wanted.begin(), wanted.end()) != received.end())
						return true;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			return false;
		}

		std::mutex m_mutex; // guards the others
		std::vector<std::array<uint32_t, 2>> m_packets;
		std::vector<std::array<uint8_t, audio::MidiMessage::g_maxBytes>> m_bytes;
	};

	// Stands in for a backend that has the dummy backend's devices too.
	class Replacement : public midi::DummyBackend
	{
	public:
		explicit Replacement(std::shared_ptr<std::atomic<bool>> available) : m_available(std::move(available)) {}
		std::string name() const override { return "better"; }
		std::string replaces() const override { return "dummy"; }
		std::vector<midi::PortInfo> ports() override
		{
			if (!*m_available)
				throw std::runtime_error("not on this system");
			return DummyBackend::ports();
		}

	private:
		std::shared_ptr<std::atomic<bool>> m_available;
	};
}

TEST_CASE("MIDI 2.0 packets reach an input whole, beside their MIDI 1.0 translation", "[unit]")
{
	std::vector<std::pair<int, audio::MidiMessage>> received;
	std::array<midi::SysexInput, 16> sysex;
	const auto read = [&received, &sysex](const std::vector<uint32_t>& words)
	{
		received.clear();
		midi::readPackets(words.data(), words.size(), sysex,
			[&received](uint8_t group, const audio::MidiMessage& message) { received.emplace_back(group, message); });
	};
	// On group 3: a jitter reduction clock, a note-on, SysEx in a type 3 packet, a per-note pitch bend, a MIDI 1.0
	// note-off, a timing clock, a program change with a bank, and a packet that was cut off.
	read({0x00200000, 0x42913C00, 0x12340000, 0x32160102, 0x03040506, 0x42613C00, 0x80000001, 0x22813C40, 0x12F80000,
		0x42C00001, 0x2A000507, 0x42903C00});
	REQUIRE(received.size() == 7);
	for (const auto& [group, message] : received)
		CHECK(group == 2);
	using Bytes = std::array<uint8_t, audio::MidiMessage::g_maxBytes>;
	using Packet = std::array<uint32_t, 2>;
	CHECK(received[0].second.bytes == Bytes{0x91, 60, 0x09});
	CHECK(received[0].second.packet == Packet{0x40913C00, 0x12340000}); // without its group
	CHECK(received[1].second.size == 0);                                // MIDI 1.0 has no per-note pitch bend
	CHECK(received[1].second.packet == Packet{0x40613C00, 0x80000001});
	CHECK(received[2].second.bytes == Bytes{0x81, 60, 64});
	CHECK(received[2].second.packet == Packet{});
	CHECK(received[3].second.size == 1);
	CHECK(received[3].second.bytes == Bytes{0xF8, 0, 0});
	CHECK(received[4].second.bytes == Bytes{0xB0, 0, 5}); // three messages, so none has the packet
	CHECK(received[4].second.packet == Packet{});
	CHECK(received[6].second.bytes == Bytes{0xC0, 42, 0});
}

TEST_CASE("messages become packets in the protocol of their port", "[unit]")
{
	using Packet = std::array<uint32_t, 2>;
	const auto message = [](std::array<uint8_t, audio::MidiMessage::g_maxBytes> bytes, uint8_t size = 3)
	{
		audio::MidiMessage result;
		result.size = size;
		result.bytes = bytes;
		return result;
	};
	// A MIDI 1.0 message to a MIDI 2.0 port is scaled up: the center and the maximum stay.
	CHECK(midi::midi2Packet(message({0x91, 60, 127})) == Packet{0x40913C00, 0xFFFF0000});
	CHECK(midi::midi2Packet(message({0x91, 60, 0})) == Packet{0x40813C00, 0x80000000}); // a note-off
	CHECK(midi::midi2Packet(message({0x81, 60, 64})) == Packet{0x40813C00, 0x80000000});
	CHECK(midi::midi2Packet(message({0xB2, 7, 127})) == Packet{0x40B20700, 0xFFFFFFFF});
	CHECK(midi::midi2Packet(message({0xA2, 60, 64})) == Packet{0x40A23C00, 0x80000000});
	CHECK(midi::midi2Packet(message({0xC2, 42, 0}, 2)) == Packet{0x40C20000, 0x2A000000});
	CHECK(midi::midi2Packet(message({0xD2, 64, 0}, 2)) == Packet{0x40D20000, 0x80000000});
	CHECK(midi::midi2Packet(message({0xE2, 0, 64})) == Packet{0x40E20000, 0x80000000});
	CHECK(midi::midi2Packet(message({0xF8, 0, 0}, 1)) == Packet{0x10F80000, 0});
	// One that came as MIDI 2.0 goes out as it came, or as its translation on a MIDI 1.0 port.
	const audio::MidiMessage fine = packet(0x40913C11, 0x1234A000);
	CHECK(midi::midi2Packet(fine) == Packet{0x40913C11, 0x1234A000});
	CHECK(midi::midi1Packet(fine) == Packet{0x20913C09, 0});
	CHECK(midi::midi1Packet(packet(0x40613C00, 1)) == Packet{}); // a per-note pitch bend
	CHECK(midi::midi1Packet(message({0xF8, 0, 0}, 1)) == Packet{0x10F80000, 0});
}

TEST_CASE("a MIDI 2.0 input records a note's 16-bit velocity and per-note controllers unchanged", "[integration]")
{
	auto dummy = std::make_unique<midi::DummyBackend>();
	midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys", true);
	engine::Engine engine(audio::makeBackends(), {}, list(std::move(dummy)));
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const auto channel = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<uint64_t>();
	run(client, "channel.set", {{"channel", channel}, {"recordEnable", true}});
	run(client, "midi.monitor", {{"start", true}});
	run(client, "audio.render", {{"frames", 64}}); // the new graph

	const auto keys = backend.openOutput("Keys");
	const auto play = [&](uint32_t word0, uint32_t word1)
	{
		keys->send(packet(word0, word1), hostTime() - g_second); // the next block's first frame
		run(client, "audio.render", {{"frames", 640}});
	};
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 64}});
	play(0x40903C00, 0x12340000); // velocity 0x1234, which MIDI 1.0 has as 9
	play(0x40603C00, 0xA0000000); // a per-note pitch bend, a quarter of 48 semitones up
	play(0x40003C4A, 0xC0000001); // the registered per-note controller 74, brightness
	play(0x40103C4A, 0xC0000001); // an assignable one, which no expression has
	play(0x40B00100, 0x12345678); // a controller of 32 bits
	play(0x40803C00, 0x43210000);
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(test::waitForEvent(client, "recording.added").has_value());

	const Json part = run(client, "project.get").at("midiParts").at(0);
	const Json& note = part.at("notes").at(0);
	CHECK(note.at("velocity").get<double>() == Catch::Approx(0x1234 / 65535.0).epsilon(1e-9));
	CHECK(note.at("releaseVelocity").get<double>() == Catch::Approx(0x4321 / 65535.0).epsilon(1e-9));
	const Json& expressions = note.at("expressions");
	REQUIRE(expressions.size() == 2);
	CHECK(expressions.at(0).at("type") == "tuning");
	CHECK(expressions.at(0).at("value").get<double>() == Catch::Approx(12.0));
	CHECK(expressions.at(1).at("type") == "brightness");
	CHECK(expressions.at(1).at("value").get<double>() == Catch::Approx(0xC0000001 / 4294967295.0).epsilon(1e-9));
	REQUIRE(part.at("controllers").size() == 1);
	CHECK(part.at("controllers").at(0).at("value").get<double>() ==
		Catch::Approx(0x12345678 / 4294967295.0).epsilon(1e-9));

	// The monitor has the packets as they came, the per-note ones without MIDI 1.0 bytes.
	const Json received = run(client, "midi.monitor").at("received");
	REQUIRE(received.size() == 6);
	CHECK(received.at(0).at("bytes") == Json{0x90, 60, 9});
	CHECK(received.at(0).at("packet") == Json{0x40903C00, 0x12340000});
	CHECK(received.at(3).at("bytes").empty());
	CHECK(received.at(3).at("packet") == Json{0x40103C4A, 0xC0000001});
}

TEST_CASE("a track plays to a MIDI 2.0 output port at its full resolution", "[integration]")
{
	auto dummy = std::make_unique<midi::DummyBackend>();
	midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Synth", true);
	engine::Engine engine(audio::makeBackends(), {}, list(std::move(dummy)));
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 4096}, {"inputChannels", 0}});
	run(client, "midi.setPort", {{"id", "Synth"}, {"input", true}, {"visible", false}});
	Packets received;
	const auto input = backend.openInput(
		"Synth", [&received](const audio::MidiMessage& message, HostTime /*time*/) { received.add(message); });
	const Json added = run(client, "track.add", {{"type", "midi"}});
	const Json part =
		run(client, "midiPart.add", {{"track", added.at("track").at("id")}, {"position", 0}, {"length", 960000}});
	run(client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes",
				{{{"position", 0}, {"length", 480000}, {"pitch", 60}, {"velocity", 0x1234 / 65535.0},
					{"expressions", {{{"type", "tuning"}, {"position", 0}, {"value", 12.0}}}}}}}});
	run(client, "channel.set",
		{{"channel", added.at("channel").at("id")}, {"midiPort", "dummy/out/Synth"}, {"program", 5}, {"bank", 130}});
	run(client, "audio.render", {{"frames", 64}}); // the new graph
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4096}});
	CHECK(received.waitFor({0x40903C00, 0x12340000}));
	CHECK(received.waitFor({0x40603C00, 0xA0000000})); // per note, not for the channel as MPE has it
	// The bank select control changes, and the program change's packet, which has the bank too: the port translates it
	// to bank selects of its own before the program change.
	CHECK(received.waitForBytes({{0xB0, 0, 1}, {0xB0, 32, 2}, {0xB0, 0, 1}, {0xB0, 32, 2}, {0xC0, 5, 0}}));
}

TEST_CASE("a MIDI backend that replaces another one is used where the user chose it and it works", "[integration]")
{
	const auto available = std::make_shared<std::atomic<bool>>(false);
	auto replacement = std::make_unique<Replacement>(available);
	replacement->addLoopback("Keys", true);
	auto dummy = std::make_unique<midi::DummyBackend>();
	dummy->addLoopback("Keys");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(replacement));
	backends.push_back(std::move(dummy));
	engine::Engine engine(audio::makeBackends(), {}, std::move(backends));
	engine::Client client(engine);
	// The backends whose input is open.
	const auto open = [&client]
	{
		std::vector<std::string> names;
		const Json ports = run(client, "midi.ports").at("ports");
		for (const Json& port : ports)
			if (port.at("open") == true)
				names.push_back(port.at("backend").get<std::string>());
		return names;
	};
	const auto choose = [&client](bool on)
	{ run(client, "settings.set", {{"key", "midi.windowsMidiServices"}, {"value", on}}); };
	CHECK(run(client, "midi.ports").at("windowsMidiServices") == "off");
	CHECK(open() == std::vector<std::string>{"dummy"});
	choose(true);
	CHECK(test::waitForEvent(client, "midi.changed", // though the ports stay the same
		[](const Json& data) { return data.at("windowsMidiServices") == "unavailable"; }));
	CHECK(run(client, "midi.ports").at("windowsMidiServices") == "unavailable");
	CHECK(open() == std::vector<std::string>{"dummy"});
	*available = true;
	CHECK(run(client, "midi.refresh").at("windowsMidiServices") == "used");
	CHECK(open() == std::vector<std::string>{"better"});
	choose(false);
	CHECK(run(client, "midi.ports").at("windowsMidiServices") == "off");
	CHECK(open() == std::vector<std::string>{"dummy"});
}

TEST_CASE("a SysEx message becomes data packets of type 3, in chunks of six bytes", "[unit]")
{
	const auto sysex = [](std::vector<uint8_t> bytes)
	{
		audio::MidiMessage message;
		message.size = static_cast<uint8_t>(bytes.size());
		std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
		return message;
	};
	std::array<uint32_t, 16> words{};
	// A message that isn't a SysEx makes none.
	CHECK(midi::sysex7Packets(sysex({0xF8, 0, 0}), 0, words.data(), words.size() / 2) == 0);
	CHECK(midi::sysex7Packets(sysex({0x90, 60, 100}), 0, words.data(), words.size() / 2) == 0);
	// One that doesn't end in F7 makes none.
	CHECK(midi::sysex7Packets(sysex({0xF0, 0x7E, 0x7F, 0x06, 0x01}), 0, words.data(), words.size() / 2) == 0);
	// One that fits in six data bytes is one complete packet: the device inquiry F0 7E 7F 06 01 F7, whose packets
	// carry only the bytes between the F0 and the F7 (the system adds those two).
	CHECK(midi::sysex7Packets(sysex({0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7}), 2, words.data(), words.size() / 2) == 1);
	CHECK(std::vector<uint32_t>(words.begin(), words.begin() + 2) ==
		std::vector<uint32_t>{0x32047E7F, 0x06010000}); // group 2, status 0, count 4, then 7E 7F; then 06 01
	// A longer one is a start, continues and ends: MTC's full frame, 10 bytes, 8 of them data.
	CHECK(midi::sysex7Packets(sysex({0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x00, 0x00, 0xF7}), 0, words.data(),
			  words.size() / 2) == 2);
	// The first packet: group 0, status 1 (start) and count 6 in its second byte, then 7F 7F; then 01 01 20 00.
	CHECK(words[0] == 0x30167F7F);
	CHECK(words[1] == 0x01012000);
	CHECK(words[2] == 0x30320000); // the second: status 3 (end), count 2, then 00 00
	CHECK(words[3] == 0x00000000);
	// One that doesn't fit makes none: 32 bytes are 30 data bytes, five packets.
	std::vector<uint8_t> longSysex(32, 0x7F);
	longSysex[0] = 0xF0;
	longSysex[31] = 0xF7;
	CHECK(midi::sysex7Packets(sysex(longSysex), 0, words.data(), 2) == 0);
}

TEST_CASE("the SysEx data packets of types 3 and 5 an input receives assemble into whole messages", "[unit]")
{
	const auto sysex = [](std::vector<uint8_t> bytes)
	{
		audio::MidiMessage message;
		message.size = static_cast<uint8_t>(bytes.size());
		std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
		return message;
	};
	std::array<midi::SysexInput, 16> assembler;
	std::vector<std::pair<int, audio::MidiMessage>> received;
	const auto read = [&received, &assembler](const std::vector<uint32_t>& words)
	{
		received.clear();
		midi::readPackets(words.data(), words.size(), assembler,
			[&received](uint8_t group, const audio::MidiMessage& message) { received.emplace_back(group, message); });
	};
	// The packets of a whole message: MTC's full frame F0 7F 7F 01 01 20 00 00 00 F7 as a start and an end, on group 1,
	// beside a note-on that stays a message of its own.
	std::array<uint32_t, 16> words{};
	const size_t packets = midi::sysex7Packets(
		sysex({0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x00, 0x00, 0xF7}), 1, words.data(), words.size() / 2);
	REQUIRE(packets == 2);
	read({0x20903C00, words[0], words[1], words[2], words[3]});
	REQUIRE(received.size() == 2);
	CHECK(received[0].first == 0);
	CHECK(received[0].second.bytes == std::array<uint8_t, audio::MidiMessage::g_maxBytes>{0x90, 60, 0});
	CHECK(received[1].first == 1);
	CHECK(received[1].second.size == 10);
	CHECK(std::vector<uint8_t>(received[1].second.bytes.begin(), received[1].second.bytes.begin() + 10) ==
		std::vector<uint8_t>{0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x00, 0x00, 0xF7});
	// A complete packet in one: the device inquiry, on group 2.
	REQUIRE(midi::sysex7Packets(sysex({0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7}), 2, words.data(), words.size() / 2) == 1);
	read({words[0], words[1]});
	REQUIRE(received.size() == 1);
	CHECK(received[0].first == 2);
	CHECK(received[0].second.size == 6);
	CHECK(std::vector<uint8_t>(received[0].second.bytes.begin(), received[0].second.bytes.begin() + 6) ==
		std::vector<uint8_t>{0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7});
	// A message split over three packets — start, continue, end — on group 0: type 3, status 1, 2 and 3, six data bytes
	// in the first two packets and two in the last.
	read({0x30161122, 0x33445566, 0x30267788, 0x99AABBCC, 0x3032DDEE, 0x00000000});
	REQUIRE(received.size() == 1);
	CHECK(received[0].first == 0);
	CHECK(received[0].second.size == 16);
	CHECK(std::vector<uint8_t>(received[0].second.bytes.begin(), received[0].second.bytes.begin() + 16) ==
		std::vector<uint8_t>{
			0xF0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xF7});
	// A continue without a start is dropped.
	read({0x30200000, 0x11223344});
	CHECK(received.empty());
	// One that doesn't fit is dropped: 30 data bytes fill the message, and the next packet's byte finds no room.
	for (int i = 0; i < 5; ++i) // a start, then four continues, six data bytes each
		read({(i == 0 ? 0x30160000U : 0x30260000U) | 0x1122, 0x44556677});
	read({0x30260000, 0x8899AABB}); // the sixth packet: dropped
	CHECK(received.empty());
	// A type 5 (SysEx8) packet that is complete in one, with no data bytes: just the F0 and the F7.
	read({0x50000000, 0, 0, 0});
	REQUIRE(received.size() == 1);
	CHECK(received[0].second.size == 2);
	CHECK(std::vector<uint8_t>(received[0].second.bytes.begin(), received[0].second.bytes.begin() + 2) ==
		std::vector<uint8_t>{0xF0, 0xF7});
}
