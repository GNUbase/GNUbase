// SPDX-License-Identifier: GPL-3.0-or-later
// The SysEx an input receives as raw bytes (WinMM's MIM_LONGDATA headers, JACK's events), assembled into whole
// messages by midi::SysexStream.
#include "platform/midi/sysex.h"

#include <catch2/catch_test_macros.hpp>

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

	// One that doesn't fit is dropped, and the rest of it up to its F7 with it: the next chunk starts in the middle
	// of it and isn't taken for a new message.
	g_received.clear();
	std::vector<uint8_t> tooLong{0xF0};
	for (int i = 0; i < 40; ++i)
		tooLong.push_back(0x7E);                                              // a data byte, no F7
	take(sysex, std::vector<uint8_t>(tooLong.begin(), tooLong.begin() + 20)); // F0 and 19 data bytes
	CHECK(g_received.empty());
	CHECK(sysex.open());
	take(sysex, std::vector<uint8_t>(tooLong.begin() + 20, tooLong.end())); // fills past a message: dropped
	CHECK(g_received.empty());
	CHECK(sysex.open()); // the rest of the dropped message is being skipped
	take(sysex, {0xF7}); // its end
	CHECK_FALSE(sysex.open());
	take(sysex, {0xF0, 0x7E, 0xF7}); // the next message starts at its F0
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7E, 0xF7});

	// A chunk that begins in the middle of a message (the input opened mid-stream) is dropped up to its F7 too, and
	// doesn't become a message of its own.
	g_received.clear();
	midi::SysexStream fresh;
	take(fresh, {0x7F, 0x06, 0x01}); // no F0: in the middle of one
	CHECK(g_received.empty());
	CHECK(fresh.open());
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

	// An F0 always starts a new message: after one without its F7 — short, or too long for a message — the next whole
	// one comes through instead of being added to the old one or skipped with its rest.
	g_received.clear();
	take(sysex, {0xF0, 0x7F, 0x7F, 0x06}); // unfinished: no F7
	CHECK(sysex.open());
	take(sysex, {0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7}); // a whole one: begins anew at its F0
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7});
	CHECK_FALSE(sysex.open());

	// The same after one that didn't fit a message: the next message's F0 begins a new one instead of being skipped
	// with the rest of the dropped one.
	g_received.clear();
	std::vector<uint8_t> overlong{0xF0};
	for (int i = 0; i < 40; ++i)
		overlong.push_back(0x7E);                                               // a data byte, no F7
	take(sysex, std::vector<uint8_t>(overlong.begin(), overlong.begin() + 20)); // F0 and 19 data bytes
	take(sysex, std::vector<uint8_t>(overlong.begin() + 20, overlong.end()));   // fills past a message: dropped
	CHECK(sysex.open());                                                        // the rest is being skipped
	take(sysex, {0xF0, 0x7E, 0xF7});                                            // its F0 begins a new message
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7E, 0xF7});

	// abort() ends the skipping of a dropped message too: what follows is handled as usual.
	g_received.clear();
	take(sysex, std::vector<uint8_t>(overlong.begin(), overlong.begin() + 20));
	take(sysex, std::vector<uint8_t>(overlong.begin() + 20, overlong.end()));
	REQUIRE(sysex.open());
	sysex.abort();
	CHECK_FALSE(sysex.open());
	take(sysex, {0x7F, 0x06, 0x01}); // no F0: the middle of a message, dropped up to its F7
	CHECK(g_received.empty());
	CHECK(sysex.open());
	sysex.abort();
	take(sysex, {0xF0, 0x7E, 0xF7});
	REQUIRE(g_received.size() == 1);
	CHECK(g_received[0] == std::vector<uint8_t>{0xF0, 0x7E, 0xF7});
}
