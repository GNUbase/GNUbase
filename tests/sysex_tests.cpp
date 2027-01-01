// SPDX-License-Identifier: GPL-3.0-or-later
// The SysEx an input receives as raw bytes (WinMM's MIM_LONGDATA headers, JACK's events), cut into messages by
// midi::SysexStream, a long one in pieces, which midi::SysexAssembler puts together.
#include "platform/midi/sysex.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

using namespace gnubase;

namespace
{
	std::vector<std::vector<uint8_t>> g_received;

	// Feeds one chunk of the byte stream to the assembler, as a driver would.
	void take(midi::SysexStream& sysex, const std::vector<uint8_t>& chunk)
	{
		sysex.take(chunk.data(), chunk.size(), [](const audio::MidiMessage& message)
			{ g_received.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size); });
	}
}

TEST_CASE("a SysEx the input receives as raw bytes assembles into a whole message", "[unit]")
{
	midi::SysexStream sysex;
	g_received.clear();
	// MTC's full frame, whole in one chunk.
	take(sysex, {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x0A, 0x00, 0xF7});
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x0A, 0x00, 0xF7});

	// Split over chunks, as WinMM delivers a longer one: only the F7 ends the message, a part without it waits.
	g_received.clear();
	take(sysex, {0xF0, 0x7E, 0x7F, 0x06});
	CHECK(g_received.empty());
	take(sysex, {0x01});
	CHECK(g_received.empty());
	take(sysex, {0xF7});
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7});

	// One that fits a message exactly (32 bytes, the F7 last) comes through whole.
	g_received.clear();
	std::vector<uint8_t> exact{0xF0};
	for (int i = 0; i < 30; ++i)
		exact.push_back(0x7E);
	exact.push_back(0xF7);
	REQUIRE(exact.size() == audio::MidiMessage::g_maxBytes);
	take(sysex, exact);
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == exact);

	// A chunk that begins in the middle of a message (the input opened mid-stream) is dropped up to its F7, and doesn't
	// become a message of its own.
	g_received.clear();
	midi::SysexStream fresh;
	take(fresh, {0x7F, 0x06, 0x01}); // no F0: in the middle of one
	take(fresh, {0xF7});
	CHECK(g_received.empty());
	CHECK_FALSE(fresh.open());
	take(fresh, {0xF0, 0x7F, 0xF7});
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7F, 0xF7});

	// abort(): another status byte ended the message before its F7 came — what was assembled is dropped, and the next
	// message starts at its F0.
	g_received.clear();
	take(sysex, {0xF0, 0x7F, 0x7F});
	REQUIRE(sysex.open());
	sysex.abort();
	CHECK_FALSE(sysex.open());
	take(sysex, {0xF0, 0x7E, 0xF7});
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7E, 0xF7});

	// An F0 always starts a new message: after one without its F7, the next whole one comes through instead of being
	// added to the old one.
	g_received.clear();
	take(sysex, {0xF0, 0x7F, 0x7F, 0x06}); // unfinished: no F7
	CHECK(sysex.open());
	take(sysex, {0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7}); // a whole one: begins anew at its F0
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7});
	CHECK_FALSE(sysex.open());

	// A real-time message in the stream is left out, and another status byte ends the message without its F7.
	g_received.clear();
	take(sysex, {0xF0, 0x7E, 0xF8, 0x01, 0xF7, 0xF0, 0x7E, 0x90, 0x3C, 0x40, 0xF7});
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7E, 0x01, 0xF7});
	CHECK_FALSE(sysex.open());
}

namespace
{
	// A dump of size bytes, F0 and F7 included, and the messages that the stream makes of it.
	std::vector<uint8_t> dump(size_t size, uint8_t first = 1)
	{
		std::vector<uint8_t> bytes(size);
		for (size_t i = 0; i < size; ++i)
			bytes[i] = static_cast<uint8_t>((first + i) % 128);
		bytes.front() = 0xF0;
		bytes.back() = 0xF7;
		return bytes;
	}

	std::vector<audio::MidiMessage> pieces(const std::vector<uint8_t>& bytes, size_t chunk = 512)
	{
		std::vector<audio::MidiMessage> messages;
		midi::SysexStream stream;
		for (size_t at = 0; at < bytes.size(); at += chunk)
			stream.take(bytes.data() + at, std::min(chunk, bytes.size() - at),
				[&messages](const audio::MidiMessage& message) { messages.push_back(message); });
		return messages;
	}
}

TEST_CASE("a SysEx longer than a message comes in pieces, which the assembler puts together", "[unit]")
{
	const size_t size = GENERATE(2, 32, 33, 64, 65, 5000, 65536);
	const size_t chunk = GENERATE(1, 20, 512);
	CAPTURE(size, chunk);
	const std::vector<uint8_t> bytes = dump(size);
	const std::vector<audio::MidiMessage> messages = pieces(bytes, chunk);
	REQUIRE(messages.size() == (size + 31) / 32);
	midi::SysexAssembler assembler;
	for (size_t i = 0; i < messages.size(); ++i)
	{
		REQUIRE(messages[i].piece == i);
		const midi::SysexAssembler::Bytes whole = assembler.take(0, messages[i]);
		REQUIRE((whole.data != nullptr) == (i + 1 == messages.size()));
		if (whole.data != nullptr)
			CHECK(std::vector<uint8_t>(whole.data, whole.data + whole.size) == bytes);
	}
}

TEST_CASE("the assembler keeps ports apart and drops what lost a piece or is too long", "[unit]")
{
	midi::SysexAssembler assembler;
	std::vector<std::vector<uint8_t>> whole;
	const auto take = [&](int port, const audio::MidiMessage& message)
	{
		if (const midi::SysexAssembler::Bytes bytes = assembler.take(port, message); bytes.data != nullptr)
			whole.emplace_back(bytes.data, bytes.data + bytes.size);
	};
	// Two ports at once, with a note, a clock and a short SysEx of a third port in between.
	const std::vector<uint8_t> first = dump(100, 1);
	const std::vector<uint8_t> second = dump(90, 50);
	const std::vector<audio::MidiMessage> a = pieces(first);
	const std::vector<audio::MidiMessage> b = pieces(second);
	audio::MidiMessage clock;
	clock.size = 1;
	clock.bytes[0] = 0xF8;
	take(1, a[0]);
	take(2, b[0]);
	take(1, clock);
	take(1, a[1]);
	take(3, pieces(dump(5))[0]);
	take(2, b[1]);
	take(1, a[2]);
	take(2, b[2]);
	take(1, a[3]);
	CHECK(whole == std::vector<std::vector<uint8_t>>{dump(5), second, first});

	// One without its second piece, as when the input queue was full, and one that begins before the last one ended.
	whole.clear();
	take(1, a[0]);
	take(1, a[2]);
	take(1, a[3]);
	CHECK(whole.empty());
	take(1, a[0]);
	for (const audio::MidiMessage& piece : b)
		take(1, piece);
	CHECK(whole == std::vector<std::vector<uint8_t>>{second});

	// One byte too long, and the next one comes through.
	whole.clear();
	for (const audio::MidiMessage& piece : pieces(dump(midi::SysexAssembler::g_maxBytes + 1)))
		take(1, piece);
	CHECK(whole.empty());
	for (const audio::MidiMessage& piece : a)
		take(1, piece);
	CHECK(whole == std::vector<std::vector<uint8_t>>{first});

	// More ports than it has buffers that never end theirs: the newest ones go through.
	whole.clear();
	for (int port = 0; port < 10; ++port)
		take(port, a[0]);
	for (size_t i = 1; i < a.size(); ++i)
		take(9, a[i]);
	CHECK(whole == std::vector<std::vector<uint8_t>>{first});
}
