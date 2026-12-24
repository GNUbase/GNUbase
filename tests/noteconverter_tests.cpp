// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/midi/ump.h"
#include "pluginhost/noteconverter.h"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <utility>
#include <vector>

namespace plugin = gnubase::plugin;
namespace pluginhost = gnubase::pluginhost;
using Dialect = plugin::NotePortInfo::Dialect;
using plugin::EventType;
using plugin::NoteExpression;

namespace
{
	plugin::Event note(EventType type, int32_t id, int16_t channel, int16_t key, double value = 0.0)
	{
		plugin::Event event;
		event.offset = 7;
		event.type = type;
		event.port = 1;
		event.noteId = id;
		event.channel = channel;
		event.key = key;
		event.value = value;
		return event;
	}

	plugin::Event expression(NoteExpression kind, int32_t id, double value)
	{
		plugin::Event event = note(EventType::NoteExpression, id, -1, -1, value);
		event.expression = plugin::expressionId(kind);
		return event;
	}

	plugin::Event midi(uint32_t status, uint32_t data1, uint32_t data2)
	{
		plugin::Event event = note(EventType::Midi, -1, -1, -1);
		event.data[0] = status | (data1 << 8U) | (data2 << 16U);
		return event;
	}

	plugin::Event packet(uint32_t word0, uint32_t word1)
	{
		plugin::Event event = note(EventType::Midi2, -1, -1, -1);
		event.data[0] = word0;
		event.data[1] = word1;
		return event;
	}

	// A converter and what it made of the events of one call.
	struct Converted
	{
		pluginhost::NoteConverter converter;
		plugin::EventList out{pluginhost::NoteConverter::g_maxOutputs, 0, 0};

		explicit Converted(Dialect dialect) : converter(dialect) {}

		// The MIDI 1.0 bytes, the status first: 0x903C64 is a note-on of key 60 with velocity 100 on channel 1.
		std::vector<uint32_t> bytes(std::initializer_list<plugin::Event> events)
		{
			run(events);
			std::vector<uint32_t> result;
			for (const plugin::Event& event : out)
			{
				CHECK(event.type == EventType::Midi);
				CHECK(event.offset == 7);
				CHECK(event.port == 1);
				const uint32_t word = event.data[0];
				result.push_back(((word & 0xFFU) << 16U) | (word & 0xFF00U) | ((word >> 16U) & 0xFFU));
			}
			return result;
		}

		// The first two words of the MIDI 2.0 packets.
		std::vector<std::vector<uint32_t>> packets(std::initializer_list<plugin::Event> events)
		{
			run(events);
			std::vector<std::vector<uint32_t>> result;
			for (const plugin::Event& event : out)
			{
				CHECK(event.type == EventType::Midi2);
				result.push_back({event.data[0], event.data[1]});
			}
			return result;
		}

		void run(std::initializer_list<plugin::Event> events)
		{
			out.clear();
			for (const plugin::Event& event : events)
				converter.convert(event, out);
			CHECK(out.dropped() == 0);
		}
	};

	using Bytes = std::vector<uint32_t>;
	using Packets = std::vector<std::vector<uint32_t>>;
}

TEST_CASE("a note port gets notes if it takes them, else its preferred dialect or the richest it takes", "[unit]")
{
	CHECK(pluginhost::noteDialect(Dialect::Notes | Dialect::Midi, Dialect::Midi) == Dialect::Notes);
	CHECK(pluginhost::noteDialect(Dialect::Midi | Dialect::MidiMpe, Dialect::Midi) == Dialect::Midi);
	CHECK(pluginhost::noteDialect(Dialect::Midi | Dialect::MidiMpe, Dialect::Midi2) == Dialect::MidiMpe);
	CHECK(pluginhost::noteDialect(Dialect::Midi | Dialect::Midi2, Dialect::Notes) == Dialect::Midi2);
	CHECK(pluginhost::noteDialect(0, Dialect::Midi) == Dialect::Notes);
}

TEST_CASE("notes become MIDI 1.0 messages", "[unit]")
{
	Converted midi1(Dialect::Midi);
	CHECK(midi1.bytes({note(EventType::NoteOn, 5, 2, 60, 1.0), note(EventType::NoteOn, 6, -1, 64, 0.001)}) ==
		Bytes{0x923C7F, 0x904001}); // a soft note doesn't become a note-off

	SECTION("a note-off that names only the note id finds its channel and key")
	{
		CHECK(midi1.bytes({note(EventType::NoteOff, 5, -1, -1, 0.5)}) == Bytes{0x823C40});
		CHECK(midi1.bytes({note(EventType::NoteOff, 5, -1, -1, 0.5)}).empty());
		CHECK(midi1.bytes({note(EventType::NoteOff, -1, 0, 64)}) == Bytes{0x804000});
	}
	SECTION("a choke with wildcards ends every note")
	{
		CHECK(midi1.bytes({note(EventType::NoteChoke, -1, -1, -1)}) == Bytes{0x823C00, 0x804000});
	}
	SECTION("pressure is poly pressure, and what would change the whole channel is dropped")
	{
		CHECK(midi1.bytes({expression(NoteExpression::Pressure, 5, 1.0), expression(NoteExpression::Tuning, 5, 1.0),
				  expression(NoteExpression::Brightness, 5, 1.0), expression(NoteExpression::MidiPitchBend, 5, 1.0)}) ==
			Bytes{0xA23C7F});
	}
	SECTION("a second note on a sounding key ends the first, whose note-off then does nothing")
	{
		CHECK(midi1.bytes({note(EventType::NoteOn, 7, 2, 60, 1.0)}) == Bytes{0x823C00, 0x923C7F});
		CHECK(midi1.bytes({note(EventType::NoteOff, 5, 2, 60)}).empty());
		CHECK(midi1.bytes({note(EventType::NoteOff, 7, 2, 60)}) == Bytes{0x823C00});
	}
	SECTION("MIDI passes as it is, and MIDI 2.0 is scaled down")
	{
		CHECK(midi1.bytes({midi(0xB1, 1, 100), midi(0x91, 60, 90), midi(0x91, 60, 0)}) ==
			Bytes{0xB10164, 0x913C5A, 0x813C00});
		CHECK(
			midi1.bytes({packet(0x40E10000, 0x80000000), packet(0x40C10001, 0x05000203), packet(0x20B10164, 0),
				packet(0x40914000, 0xFFFF0000)}) == Bytes{0xE10040, 0xB10002, 0xB12003, 0xC10500, 0xB10164, 0x91407F});
	}
	SECTION("a MIDI note keeps its velocity")
	{
		for (uint32_t velocity = 1; velocity < 128; ++velocity)
			CHECK(midi1.bytes({midi(0x91, 62, velocity), midi(0x81, 62, velocity)}) ==
				Bytes{0x913E00 | velocity, 0x813E00 | velocity});
	}
	SECTION("a reset forgets the notes")
	{
		midi1.converter.reset();
		CHECK(midi1.bytes({note(EventType::NoteOff, 5, -1, -1)}).empty());
	}
}

TEST_CASE("more notes than there are voices end the oldest ones, so none hangs", "[unit]")
{
	Converted midi1(Dialect::Midi);
	for (int i = 0; i < 128; ++i)
		midi1.run({note(EventType::NoteOn, i, 0, static_cast<int16_t>(i), 1.0)});
	CHECK(midi1.bytes({note(EventType::NoteOn, 200, 1, 60, 1.0)}) == Bytes{0x800000, 0x913C7F});
	CHECK(midi1.bytes({note(EventType::NoteOff, -1, -1, -1)}).size() == 128);
}

TEST_CASE("notes and their expression become MPE", "[unit]")
{
	Converted mpe(Dialect::MidiMpe);
	// The zone's setup comes once; every note starts on a channel of its own with neutral expression.
	CHECK(mpe.bytes({note(EventType::NoteOn, 1, 0, 60, 1.0)}) ==
		Bytes{0xB06500, 0xB06406, 0xB0060F, 0xE10040, 0xD10000, 0xB14A40, 0x913C7F});
	CHECK(mpe.bytes({note(EventType::NoteOn, 2, 0, 64, 1.0)}) == Bytes{0xE20040, 0xD20000, 0xB24A40, 0x92407F});

	SECTION("tuning, pressure and brightness go to the note's channel")
	{
		CHECK(mpe.bytes({expression(NoteExpression::Tuning, 2, 24.0), expression(NoteExpression::Tuning, 1, -48.0),
				  expression(NoteExpression::Tuning, 1, 60.0), expression(NoteExpression::Pressure, 2, 1.0),
				  expression(NoteExpression::Brightness, 1, 0.5), expression(NoteExpression::Pan, 1, 0.5)}) ==
			Bytes{0xE20060, 0xE10000, 0xE17F7F, 0xD27F00, 0xB14A40});
	}
	SECTION("a channel's messages go to the whole zone, and poly pressure to its note")
	{
		CHECK(mpe.bytes({midi(0xB0, 1, 100), midi(0xE3, 0, 64), midi(0xA0, 64, 90)}) ==
			Bytes{0xB00164, 0xE00040, 0xD25A00});
	}
	SECTION("a MIDI 2.0 packet's note goes to a member channel, and a controller to the whole zone")
	{
		CHECK(mpe.bytes({packet(0x40914000, 0xFFFF0000), packet(0x40B10100, 0xFFFFFFFF), packet(0x40814000, 0)}) ==
			Bytes{0xE30040, 0xD30000, 0xB34A40, 0x93407F, 0xB0017F, 0x834000});
	}
	SECTION("a free channel is the one unused for longest, and with none free the channel with the fewest notes")
	{
		CHECK(mpe.bytes({note(EventType::NoteOff, 1, -1, -1)}) == Bytes{0x813C00});
		CHECK(mpe.bytes({note(EventType::NoteOn, 3, 0, 67, 1.0)}).back() == 0x93437F);
		for (int i = 0; i < 13; ++i)
			mpe.run({note(EventType::NoteOn, 10 + i, 0, static_cast<int16_t>(70 + i), 1.0)});
		CHECK(mpe.bytes({note(EventType::NoteOn, 40, 0, 30, 1.0)}).back() == 0x921E7F);
	}
	SECTION("a reset sets the zone up again")
	{
		mpe.converter.reset();
		CHECK(mpe.bytes({midi(0xB0, 1, 100)}) == Bytes{0xB06500, 0xB06406, 0xB0060F, 0xB00164});
	}
}

TEST_CASE("notes and their expression become MIDI 2.0 packets", "[unit]")
{
	Converted midi2(Dialect::Midi2);
	plugin::Event on = note(EventType::NoteOn, 5, 2, 60, 1.0);
	on.data[0] = plugin::packNoteAttribute(0x11, 0xA000);
	// The channel's bend range, 48 semitones, and the key's reset go first.
	CHECK(midi2.packets({on}) == Packets{{0x40220007, 0x60000000}, {0x40F23C03, 0}, {0x40923C11, 0xFFFFA000}});
	CHECK(midi2.packets({expression(NoteExpression::Tuning, 5, 0.0), expression(NoteExpression::Tuning, 5, 48.0),
			  expression(NoteExpression::Pressure, 5, 1.0), expression(NoteExpression::Volume, 5, 0.25),
			  expression(NoteExpression::Pan, 5, 0.5), expression(NoteExpression::Expression, 5, 0.0),
			  expression(NoteExpression::Brightness, 5, 1.0), expression(NoteExpression::Vibrato, 5, 1.0)}) ==
		Packets{{0x40623C00, 0x80000000}, {0x40623C00, 0xFFFFFFFF}, {0x40A23C00, 0xFFFFFFFF}, {0x40023C07, 0x80000000},
			{0x40023C0A, 0x80000000}, {0x40023C0B, 0}, {0x40023C4A, 0xFFFFFFFF}, {0x40023C4D, 0xFFFFFFFF}});
	CHECK(midi2.packets({note(EventType::NoteOff, 5, -1, -1, 1.0)}) == Packets{{0x40823C00, 0xFFFF0000}});
	// MIDI 1.0 messages are scaled up, and other packets pass as they are.
	CHECK(midi2.packets({midi(0xB1, 7, 127), midi(0xE1, 0, 64), midi(0xC1, 5, 0), midi(0xD1, 64, 0),
			  packet(0x40210102, 0x12345678)}) ==
		Packets{{0x40B10700, 0xFFFFFFFF}, {0x40E10000, 0x80000000}, {0x40C10000, 0x05000000}, {0x40D10000, 0x80000000},
			{0x40210102, 0x12345678}});
	CHECK(midi2.packets({midi(0x91, 60, 64), midi(0xA1, 60, 127), midi(0x81, 60, 64)}) ==
		Packets{{0x40210007, 0x60000000}, {0x40F13C03, 0}, {0x40913C00, 0x80000000}, {0x40A13C00, 0xFFFFFFFF},
			{0x40813C00, 0x80000000}});
}

TEST_CASE("a MIDI 2.0 note starts without the expression of the last note on its key", "[unit]")
{
	Converted midi2(Dialect::Midi2);
	midi2.run({note(EventType::NoteOn, 1, 0, 60, 1.0), expression(NoteExpression::Tuning, 1, 2.0),
		expression(NoteExpression::Volume, 1, 0.0), note(EventType::NoteOff, 1, -1, -1)});
	CHECK(
		midi2.packets({note(EventType::NoteOn, 2, 0, 60, 1.0)}) == Packets{{0x40F03C03, 0}, {0x40903C00, 0xFFFF0000}});
	// While the last one still sounds, its end comes first.
	CHECK(midi2.packets({note(EventType::NoteOn, 3, 0, 60, 1.0)}) ==
		Packets{{0x40803C00, 0}, {0x40F03C03, 0}, {0x40903C00, 0xFFFF0000}});
	// A packet's note keeps the controllers its source set ahead of it.
	CHECK(midi2.packets({packet(0x40004007, 0x80000000), packet(0x40904000, 0xFFFF0000)}) ==
		Packets{{0x40004007, 0x80000000}, {0x40904000, 0xFFFF0000}});
}

TEST_CASE("the range of MIDI 2.0's per-note pitch bend is set once for each channel and again after a reset", "[unit]")
{
	Converted midi2(Dialect::Midi2);
	const auto ranges = [&midi2](int16_t channel, int16_t key)
	{
		Packets result;
		for (const std::vector<uint32_t>& words : midi2.packets({note(EventType::NoteOn, -1, channel, key, 1.0)}))
			if ((words[0] & 0xFFF0FFFFU) == 0x40200007U)
				result.push_back(words);
		return result;
	};
	CHECK(ranges(0, 60) == Packets{{0x40200007, 0x60000000}});
	CHECK(ranges(0, 62).empty());
	CHECK(ranges(15, 60) == Packets{{0x402F0007, 0x60000000}});
	CHECK(ranges(15, 62).empty());
	midi2.converter.reset();
	CHECK(ranges(0, 60) == Packets{{0x40200007, 0x60000000}});
	CHECK(ranges(15, 60) == Packets{{0x402F0007, 0x60000000}});
}

TEST_CASE("an expression's value is kept in its range, and one that is no number is refused", "[unit]")
{
	const auto limited = [](uint32_t id, double value)
	{
		plugin::Event event = expression(NoteExpression::Volume, 1, value);
		event.expression = id;
		CHECK(pluginhost::limitExpression(event));
		return event.value;
	};
	for (uint32_t id = 0; id <= plugin::expressionId(NoteExpression::Pressure); ++id)
	{
		INFO("expression " << id);
		const bool volume = id == plugin::expressionId(NoteExpression::Volume);
		const bool tuning = id == plugin::expressionId(NoteExpression::Tuning);
		const double low = tuning ? -120.0 : 0.0;
		const double gain = volume ? 4.0 : 1.0;
		const double high = tuning ? 120.0 : gain;
		CHECK(limited(id, -1000.0) == low);
		CHECK(limited(id, low) == low);
		CHECK(limited(id, 0.75) == 0.75);
		CHECK(limited(id, high) == high);
		CHECK(limited(id, 1000.0) == high);
		for (const double value : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
		{
			plugin::Event event = expression(NoteExpression::Volume, 1, value);
			event.expression = id;
			CHECK(!pluginhost::limitExpression(event));
		}
	}
	CHECK(limited(plugin::g_firstPluginExpression + 5, 20.0) == 20.0); // only the plugin knows its range

	Converted midi2(Dialect::Midi2);
	midi2.run({note(EventType::NoteOn, 1, 0, 60, 1.0)});
	CHECK(midi2.packets({expression(NoteExpression::Tuning, 1, std::numeric_limits<double>::quiet_NaN())}).empty());
}

TEST_CASE("MIDI 2.0's per-note pitch bend and controllers are read as the expressions they are sent for", "[unit]")
{
	Converted midi2(Dialect::Midi2);
	midi2.run({note(EventType::NoteOn, 1, 3, 60, 1.0)});
	const std::vector<std::pair<NoteExpression, double>> sent{{NoteExpression::Volume, 0.25},
		{NoteExpression::Pan, 0.75}, {NoteExpression::Tuning, -12.0}, {NoteExpression::Tuning, 0.0},
		{NoteExpression::Vibrato, 0.1}, {NoteExpression::Expression, 0.0}, {NoteExpression::Brightness, 1.0}};
	for (const auto& [kind, value] : sent)
	{
		INFO("expression " << plugin::expressionId(kind) << " at " << value);
		midi2.run({expression(kind, 1, value)});
		REQUIRE(midi2.out.size() == 1);
		plugin::Event read;
		REQUIRE(pluginhost::expressionFromPacket(midi2.out[0], read));
		CHECK(read.type == EventType::NoteExpression);
		CHECK(read.expression == plugin::expressionId(kind));
		CHECK(std::abs(read.value - value) < 1e-7);
		CHECK(read.offset == 7);
		CHECK(read.port == 1);
		CHECK(read.noteId == -1);
		CHECK(read.channel == 3);
		CHECK(read.key == 60);
	}
	// Another registered controller, an assignable one, poly pressure, a channel's controller and a MIDI 1.0 packet.
	plugin::Event read;
	for (const uint32_t word : {0x40003C03U, 0x40103C07U, 0x40A03C00U, 0x40B00700U, 0x20003C07U})
		CHECK(!pluginhost::expressionFromPacket(packet(word, 1), read));
	CHECK(!pluginhost::expressionFromPacket(midi(0xB0, 7, 1), read));
}

TEST_CASE("MIDI 2.0's per-note packets reach the note's channel in MPE and nothing in MIDI 1.0", "[unit]")
{
	const plugin::Event bend = packet(0x40603C00, 0xFFFFFFFF);
	const plugin::Event brightness = packet(0x40003C4A, 0xFFFFFFFF);
	Converted mpe(Dialect::MidiMpe);
	mpe.run({note(EventType::NoteOn, 1, 0, 60, 1.0), note(EventType::NoteOn, 2, 0, 64, 1.0)});
	CHECK(mpe.bytes({bend, brightness, packet(0x40603E00, 0)}) == Bytes{0xE17F7F, 0xB14A7F});
	Converted midi1(Dialect::Midi);
	midi1.run({note(EventType::NoteOn, 1, 0, 60, 1.0)});
	CHECK(midi1.bytes({bend, brightness}).empty());
}

TEST_CASE("events that aren't for a note port are not converted", "[unit]")
{
	Converted midi1(Dialect::Midi);
	plugin::Event foreign = note(EventType::NoteOn, 1, 0, 60, 1.0);
	foreign.space = 9;
	CHECK(midi1.bytes({foreign, note(EventType::ParamValue, 1, 0, 60, 1.0), note(EventType::NoteOn, 1, 0, -1, 1.0)})
			.empty());
}
