// SPDX-License-Identifier: GPL-3.0-or-later
// Per-note expression where playback jumps into a note, and through the MIDI effects that play a note elsewhere or
// again (#1516, docs/features/note-expression.md).
#include "engine/audio/sequencer.h"
#include "engine/engine.h"
#include "engine/midi/midivalues.h"
#include "engine/processors/midieffects.h"
#include "platform/rt/realtime.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;

namespace
{
	using gnubase::plugin::NoteExpression;
	using graph::EventBuffer;
	using graph::ProcessEvent;
	using Type = ProcessEvent::Type;
	using Lines = std::vector<std::string>;

	// An event as a line: its frame, what it is, its key, channel and output if it has them, and its value.
	std::string lineOf(int64_t frame, const ProcessEvent& event)
	{
		const std::string line = std::to_string(frame);
		const std::string channel = "." + std::to_string(event.channel) +
			(event.output != 0 ? ">" + std::to_string(event.output) : std::string());
		const std::string key = std::to_string(event.key) + channel;
		const std::string value = std::to_string(midi::controllerToMidi1(event.value));
		switch (event.type)
		{
		case Type::NoteOn:
			return line + " on " + key;
		case Type::NoteOff:
			return line + " off " + key;
		case Type::NoteExpression:
		{
			char text[32] = {};
			std::snprintf(text, sizeof text, " = %g", event.parameterValue);
			return line + " x" + std::to_string(event.parameter) + " " + key + text;
		}
		case Type::Controller:
			return line + " cc " + key + " = " + value;
		case Type::PitchBend:
			return line + " bend " + channel + " = " + value;
		case Type::ChannelPressure:
			return line + " pressure " + channel + " = " + value;
		case Type::PolyPressure:
			return line + " poly " + key + " = " + value;
		default:
			return line + " other";
		}
	}

	// Drives a processor over the project's time without a graph, as on the audio thread.
	struct Blocks
	{
		Blocks(std::shared_ptr<graph::Processor> played, uint32_t size) : processor(std::move(played)), blockSize(size)
		{
			processor->prepareFor(48000.0, blockSize);
		}

		// Plays frames from position on and returns the events' lines, their frames counted from position.
		Lines play(int64_t position, int64_t frames)
		{
			Lines lines;
			for (int64_t done = 0; done < frames;)
			{
				const auto block = static_cast<uint32_t>(std::min<int64_t>(blockSize, frames - done));
				const graph::TransportSegment segment{0, block, position + done, false};
				graph::TransportBlock transport;
				transport.playing = true;
				transport.position = position + done;
				transport.segments = &segment;
				transport.segmentCount = 1;
				out.clear();
				{
					const gnubase::rt::ScopedRealtimeContext audioThread;
					processor->process({nullptr, 0, block, in, out, transport});
				}
				in.clear();
				for (const ProcessEvent& event : out)
					lines.push_back(lineOf(done + event.offset, event));
				done += block;
			}
			return lines;
		}

		std::shared_ptr<graph::Processor> processor;
		uint32_t blockSize;
		EventBuffer in{graph::g_maxEventsPerBlock};
		EventBuffer out{graph::g_maxEventsPerBlock};
	};

	RenderNote note(int64_t start, int64_t end, int pitch, uint32_t output = 0)
	{
		RenderNote result;
		result.start = start;
		result.end = end;
		result.pitch = static_cast<uint8_t>(pitch);
		result.velocity = 40000;
		result.output = output;
		return result;
	}

	RenderExpression point(int64_t position, int pitch, uint32_t type, double value, uint32_t output = 0)
	{
		RenderExpression result;
		result.position = position;
		result.pitch = static_cast<uint8_t>(pitch);
		result.type = type;
		result.value = value;
		result.output = output;
		return result;
	}

	RenderExpression point(int64_t position, int pitch, NoteExpression type, double value, uint32_t output = 0)
	{
		return point(position, pitch, gnubase::plugin::expressionId(type), value, output);
	}

	NoteExpression control(int number)
	{
		// The enumeration names only the first and the last control change of its range.
		// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
		return static_cast<NoteExpression>(static_cast<int>(NoteExpression::MidiControlFirst) + number);
	}

	RenderController controller(int64_t position, ControllerType type, int number, int value)
	{
		RenderController result;
		result.position = position;
		result.type = type;
		result.number = static_cast<uint16_t>(number);
		result.value = midi::controllerFromMidi1(static_cast<uint8_t>(value));
		return result;
	}

	MidiChase chaseAll()
	{
		MidiChase chase;
		chase.notes = true;
		chase.controllers = true;
		chase.pitchBend = true;
		return chase;
	}

	std::shared_ptr<MidiSequencer> sequencer(std::vector<RenderNote> notes, std::vector<RenderExpression> expressions,
		std::vector<RenderController> controllers = {}, const MidiChase& chase = chaseAll())
	{
		auto result = std::make_shared<MidiSequencer>();
		auto sequence = std::make_unique<MidiSequence>();
		sequence->chase.push_back(makeChaseTrack(controllers, {}, *sequence));
		sequence->notes = std::move(notes);
		sequence->expressions = std::move(expressions);
		sequence->controllers = std::move(controllers);
		result->setSequence(std::move(sequence));
		result->setChase(chase);
		return result;
	}
}

TEST_CASE("a jump into notes sends each one's expression as it is there, after its note-on", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 7U, 64U, 512U);
	INFO("block size " << blockSize);
	const auto tuning = NoteExpression::Tuning;
	const auto volume = NoteExpression::Volume;
	Blocks blocks(sequencer({note(0, 1000, 60), note(100, 900, 64), note(300, 400, 67)},
					  {point(0, 60, tuning, 1.0), point(50, 60, volume, 0.5), point(100, 64, tuning, 3.0),
						  point(150, 60, tuning, 2.0), point(300, 60, volume, 0.75), point(310, 67, tuning, 5.0),
						  point(500, 64, tuning, 4.0), point(520, 60, tuning, 2.5)}),
		blockSize);
	// 67 has ended with its expression; 64's point at the position plays there, and only it.
	CHECK(blocks.play(500, 100) ==
		Lines{"0 on 60.0", "0 x0 60.0 = 0.75", "0 x2 60.0 = 2", "0 on 64.0", "0 x2 64.0 = 4", "20 x2 60.0 = 2.5"});
	// A locate back while playing: the notes end, and start with what counts there.
	CHECK(blocks.play(120, 30) ==
		Lines{
			"0 off 60.0", "0 off 64.0", "0 on 60.0", "0 x0 60.0 = 0.5", "0 x2 60.0 = 1", "0 on 64.0", "0 x2 64.0 = 3"});
	// Playing on isn't a jump: nothing again.
	CHECK(blocks.play(150, 1) == Lines{"0 x2 60.0 = 2"});
}

TEST_CASE("a plugin's own expression plays and is chased by its id, without clashing with the common ones", "[unit]")
{
	// The id's low bits look like Pan's, which must not make it an expression of the common set.
	const uint32_t own = gnubase::plugin::g_firstPluginExpression + 1;
	Blocks blocks(sequencer({note(0, 1000, 60)},
					  {point(0, 60, own, 0.25), point(100, 60, own, 1.5), point(100, 60, NoteExpression::Pan, 0.75)}),
		64);
	CHECK(blocks.play(150, 10) == Lines{"0 on 60.0", "0 x1 60.0 = 0.75", "0 x" + std::to_string(own) + " 60.0 = 1.5"});
}

TEST_CASE("a jump into a note leaves out the expression of the note before it on its pitch", "[unit]")
{
	const auto tuning = NoteExpression::Tuning;
	const auto pan = NoteExpression::Pan;
	Blocks blocks(sequencer({note(0, 100, 60), note(200, 400, 60)},
					  {point(0, 60, tuning, 1.0), point(50, 60, pan, 0.25), point(200, 60, tuning, 2.0)}),
		64);
	CHECK(blocks.play(300, 10) == Lines{"0 on 60.0", "0 x2 60.0 = 2"});
	CHECK(blocks.play(150, 10) == Lines{"0 off 60.0"}); // between the notes: nothing to express
}

TEST_CASE("without note chasing a jump into a note sends neither it nor its expression", "[unit]")
{
	MidiChase chase = chaseAll();
	chase.notes = false;
	Blocks blocks(sequencer({note(0, 400, 60)},
					  {point(0, 60, NoteExpression::Tuning, 1.0), point(0, 60, control(1), 1.0),
						  point(320, 60, NoteExpression::Tuning, 2.0)},
					  {}, chase),
		64);
	CHECK(blocks.play(300, 64).empty());
}

TEST_CASE("a jump into a note sends its MIDI expression, the latest of its channel, unless the part changed it since",
	"[unit]")
{
	const auto poly = NoteExpression::MidiPolyPressure;
	const auto bend = NoteExpression::MidiPitchBend;
	const auto aftertouch = NoteExpression::MidiAftertouch;
	const std::vector<RenderNote> notes = {note(0, 1000, 60), note(100, 200, 64)};
	const std::vector<RenderExpression> points = {point(0, 60, poly, 1.0), point(0, 60, bend, 1.0),
		point(0, 60, aftertouch, 1.0), point(0, 60, control(1), 1.0), point(0, 60, control(6), 1.0),
		point(0, 60, control(11), 1.0), point(100, 64, poly, 0.0), point(100, 64, control(1), 0.0)};
	SECTION("the last value of a channel's message, also another note's, but the note's own poly pressure")
	{
		// Data entry (CC 6) means something only in its order.
		Blocks blocks(sequencer(notes, points), 64);
		CHECK(blocks.play(500, 10) ==
			Lines{"0 on 60.0", "0 poly 60.0 = 127", "0 bend .0 = 127", "0 pressure .0 = 127", "0 cc 1.0 = 0",
				"0 cc 11.0 = 127"});
	}
	SECTION("the part's later events of the same messages count instead, those before the points don't")
	{
		Blocks blocks(
			sequencer(notes, points,
				{controller(0, ControllerType::Control, 11, 5), controller(300, ControllerType::ChannelPressure, 0, 9),
					controller(300, ControllerType::PolyPressure, 60, 9),
					controller(300, ControllerType::Control, 1, 9)}),
			64);
		CHECK(blocks.play(500, 10) ==
			Lines{"0 cc 11.0 = 5", "0 cc 1.0 = 9", "0 on 60.0", "0 bend .0 = 127", "0 cc 11.0 = 127"});
	}
	SECTION("control changes and pitch bends only where they are chased")
	{
		MidiChase chase = chaseAll();
		chase.controllers = false;
		chase.pitchBend = false;
		Blocks blocks(sequencer(notes, points, {}, chase), 64);
		CHECK(blocks.play(500, 10) == Lines{"0 on 60.0", "0 poly 60.0 = 127", "0 pressure .0 = 127"});
	}
}

TEST_CASE("a jump into two drum sounds of one key sends each one's expression to its own output", "[unit]")
{
	const auto tuning = NoteExpression::Tuning;
	Blocks blocks(
		sequencer({note(0, 1000, 60, 1), note(0, 1000, 60, 2)},
			{point(10, 60, tuning, 1.0, 1), point(20, 60, control(1), 1.0, 2), point(30, 60, tuning, 2.0, 2)}),
		64);
	CHECK(blocks.play(500, 10) ==
		Lines{"0 on 60.0>1", "0 x2 60.0>1 = 1", "0 on 60.0>2", "0 x2 60.0>2 = 2", "0 cc 1.0>2 = 127"});
}

TEST_CASE("a chased note that doesn't fit with its expression comes with it in the next block", "[unit]")
{
	Blocks blocks(sequencer({note(0, 1000, 60), note(0, 1000, 64)},
					  {point(0, 60, NoteExpression::Tuning, 1.0), point(0, 60, NoteExpression::Pan, 0.25),
						  point(0, 64, NoteExpression::Tuning, 2.0), point(0, 64, NoteExpression::Pan, 0.75)}),
		64);
	// Room for four events: the first note with its two values, not the second one with both of its.
	ProcessEvent filler;
	filler.type = Type::ChannelPressure;
	for (size_t i = 4; i < graph::g_maxEventsPerBlock; ++i)
		blocks.in.add(filler);
	Lines lines = blocks.play(500, 128);
	lines.erase(std::remove(lines.begin(), lines.end(), "0 pressure .0 = 0"), lines.end());
	CHECK(lines ==
		Lines{"0 on 60.0", "0 x1 60.0 = 0.25", "0 x2 60.0 = 1", "64 on 64.0", "64 x1 64.0 = 0.75", "64 x2 64.0 = 2"});
}

TEST_CASE("a jump into many notes sends their channel's messages once, all in one block", "[unit]")
{
	// 50 notes that all sound, then 20 control changes that count for each: a message per note would fill a block.
	std::vector<RenderNote> notes;
	std::vector<RenderExpression> points;
	notes.reserve(50);
	points.reserve(21);
	for (int i = 0; i < 50; ++i)
		notes.push_back(note(i, 1000, 30 + i));
	for (int i = 0; i < 20; ++i)
		points.push_back(point(60, 40, control(40 + i), 1.0));
	points.push_back(point(70, 40, NoteExpression::Tuning, 1.0));
	Blocks blocks(sequencer(notes, points), 64);
	const Lines lines = blocks.play(500, 128);
	REQUIRE(lines.size() == 50 + 20 + 1);
	CHECK(std::all_of(lines.begin(), lines.end(), [](const std::string& line) { return line.rfind("0 ", 0) == 0; }));
	CHECK(std::count(lines.begin(), lines.end(), "0 cc 40.0 = 127") == 1);
	CHECK(std::count(lines.begin(), lines.end(), "0 x2 40.0 = 1") == 1);
	// Each jump sends them again.
	CHECK(blocks.play(600, 64).size() == 50 + lines.size());
}

namespace
{
	ProcessEvent played(Type type, uint32_t offset, int key)
	{
		ProcessEvent event;
		event.offset = offset;
		event.type = type;
		event.key = static_cast<uint8_t>(key);
		event.velocity = type == Type::NoteOn ? uint16_t{0x8000} : uint16_t{0};
		return event;
	}

	ProcessEvent tuned(uint32_t offset, int key, double semitones)
	{
		ProcessEvent event = played(Type::NoteExpression, offset, key);
		event.parameter = gnubase::plugin::expressionId(NoteExpression::Tuning);
		event.parameterValue = semitones;
		return event;
	}

	ProcessEvent pressed(uint32_t offset, int key, int pressure)
	{
		ProcessEvent event = played(Type::PolyPressure, offset, key);
		event.value = midi::controllerFromMidi1(static_cast<uint8_t>(pressure));
		return event;
	}

	// What an effect plays of events, at 120 BPM and in blocks of a size; their offsets are frames from the start.
	Lines through(const char* effect, const std::vector<std::pair<uint32_t, double>>& parameters,
		const std::vector<ProcessEvent>& events, int64_t frames, uint32_t blockSize)
	{
		const std::shared_ptr<processors::MidiEffect> processor = processors::createMidiEffect(effect);
		Blocks blocks(processor, blockSize);
		for (const auto& [id, value] : parameters)
			processor->setParameter(id, value);
		Lines lines;
		for (int64_t at = 0; at < frames; at += blockSize)
		{
			for (ProcessEvent event : events)
				if (event.offset >= at && event.offset < at + blockSize)
				{
					event.offset -= static_cast<uint32_t>(at);
					blocks.in.add(event);
				}
			for (const std::string& line : blocks.play(at, std::min<int64_t>(blockSize, frames - at)))
			{
				const size_t space = line.find(' ');
				lines.push_back(std::to_string(at + std::stoll(line.substr(0, space))) + line.substr(space));
			}
		}
		return lines;
	}
}

TEST_CASE("the arpeggiator's notes start with the expression of the notes they come from and follow it", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 64U, 1000U, 4096U);
	INFO("block size " << blockSize);
	// Two octaves up in 1/16 steps of 6000 frames, half as long: 60, 64, 72, 76.
	const Lines lines = through("arpeggiator", {{processors::Arpeggiator::Octaves, 2.0}},
		{
			played(Type::NoteOn, 0, 60), tuned(0, 60, 1.0), played(Type::NoteOn, 0, 64), tuned(0, 64, 2.0),
			tuned(1000, 60, 1.5),                                     // 60 plays
			tuned(2000, 64, 2.5),                                     // it doesn't: from its next step on
			pressed(7000, 64, 100),                                   // 64 plays
			tuned(10000, 64, 2.75),                                   // its step has ended: while it fades
			tuned(13000, 60, -1.0),                                   // as 72
			tuned(13000, 50, 9.0),                                    // a key whose note-on didn't come
			played(Type::NoteOff, 14000, 60), tuned(14500, 60, -2.0), // released, the step goes on
			tuned(20000, 60, -3.0)                                    // nothing plays it any more
		},
		26000, blockSize);
	CHECK(lines ==
		Lines{"0 on 60.0", "0 x2 60.0 = 1", "1000 x2 60.0 = 1.5", "3000 off 60.0", "6000 on 64.0", "6000 x2 64.0 = 2.5",
			"7000 poly 64.0 = 100", "9000 off 64.0", "10000 x2 64.0 = 2.75", "12000 on 72.0", "12000 x2 72.0 = 1.5",
			"13000 x2 72.0 = -1", "13000 x2 50.0 = 9", "14500 x2 72.0 = -2", "15000 off 72.0", "18000 on 76.0",
			"18000 x2 76.0 = 2.75", "18000 poly 76.0 = 100", "21000 off 76.0", "24000 on 64.0", "24000 x2 64.0 = 2.75",
			"24000 poly 64.0 = 100"});
}

TEST_CASE("the arpeggiator forgets a note's expression when its key is pressed again", "[unit]")
{
	const Lines lines = through("arpeggiator", {},
		{played(Type::NoteOn, 0, 60), tuned(0, 60, 1.0), played(Type::NoteOff, 100, 60), played(Type::NoteOn, 200, 60),
			pressed(200, 60, 50)},
		1000, 64);
	// The new note's pressure doesn't reach the first one, and its bend isn't the new one's.
	CHECK(lines == Lines{"0 on 60.0", "0 x2 60.0 = 1", "100 off 60.0", "200 on 60.0", "200 poly 60.0 = 50"});
}

TEST_CASE("the arpeggiator leaves out a step that doesn't fit with its expression", "[unit]")
{
	const std::shared_ptr<processors::MidiEffect> effect = processors::createMidiEffect("arpeggiator");
	effect->prepareFor(48000.0, 64);
	EventBuffer in(8);
	EventBuffer out(1);
	const graph::TransportBlock transport;
	in.add(played(Type::NoteOn, 0, 60));
	in.add(tuned(0, 60, 1.0));
	effect->process({nullptr, 0, 64, in, out, transport});
	CHECK(out.empty());
}

TEST_CASE(
	"a pitch that chords share takes the expression of one key that holds it, and no new key changes it", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 64U, 1000U);
	INFO("block size " << blockSize);
	SECTION("C pressed again while E holds 64, its own root")
	{
		const Lines lines = through("chordGenerator", {},
			{played(Type::NoteOn, 0, 60), tuned(0, 60, 1.0), played(Type::NoteOn, 100, 64), tuned(100, 64, 2.0),
				played(Type::NoteOff, 400, 60), played(Type::NoteOn, 500, 60), tuned(500, 60, 0.0), tuned(600, 60, 3.0),
				tuned(700, 64, 4.0)},
			1000, blockSize);
		// E's bend stands still when C goes: 64 gets it there.
		CHECK(lines ==
			Lines{"0 on 60.0", "0 on 64.0", "0 on 67.0", "0 x2 60.0 = 1", "0 x2 64.0 = 1", "0 x2 67.0 = 1",
				"100 on 68.0", "100 on 71.0", "100 x2 68.0 = 2", "100 x2 71.0 = 2", "400 off 60.0", "400 x2 64.0 = 2",
				"400 off 67.0", "500 on 60.0", "500 on 67.0", "500 x2 60.0 = 0", "500 x2 67.0 = 0", "600 x2 60.0 = 3",
				"600 x2 67.0 = 3", "700 x2 64.0 = 4", "700 x2 68.0 = 4", "700 x2 71.0 = 4"});
	}
	SECTION("of two keys that hold it still, the nearest one below")
	{
		// C, E flat and G major share 67. What the next key never had goes back to its default.
		Lines lines = through("chordGenerator", {},
			{played(Type::NoteOn, 0, 60), tuned(0, 60, 1.0), played(Type::NoteOn, 0, 63), tuned(0, 63, 2.0),
				played(Type::NoteOn, 0, 67), pressed(0, 67, 100), played(Type::NoteOff, 400, 60),
				played(Type::NoteOff, 500, 67)},
			1000, blockSize);
		lines.erase(std::remove_if(lines.begin(), lines.end(),
						[](const std::string& line) { return line.find(" 67.0") == std::string::npos; }),
			lines.end());
		CHECK(lines ==
			Lines{"0 on 67.0", "0 x2 67.0 = 1", "400 x2 67.0 = 0", "400 poly 67.0 = 100", "500 poly 67.0 = 0",
				"500 x2 67.0 = 2"});
	}
}

TEST_CASE("a chord's notes have the expression of the note it is for, a shared one that of the first", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 64U, 1000U);
	INFO("block size " << blockSize);
	// C major is 60, 64, 67 and E major 64, 68, 71: they share 64. The expression of 50, whose note-on didn't come,
	// passes.
	const Lines lines = through("chordGenerator", {},
		{played(Type::NoteOn, 0, 60), tuned(0, 60, 1.0), played(Type::NoteOn, 100, 64), tuned(100, 64, 2.0),
			pressed(200, 60, 100), tuned(300, 50, 9.0), played(Type::NoteOff, 400, 60), tuned(500, 60, 3.0),
			tuned(600, 64, 4.0), played(Type::NoteOff, 700, 64), tuned(800, 64, 5.0)},
		1000, blockSize);
	// At 500 the first chord fades; the shared note went to the chord that holds it still, which fades at 800.
	CHECK(lines ==
		Lines{"0 on 60.0", "0 on 64.0", "0 on 67.0", "0 x2 60.0 = 1", "0 x2 64.0 = 1", "0 x2 67.0 = 1", "100 on 68.0",
			"100 on 71.0", "100 x2 68.0 = 2", "100 x2 71.0 = 2", "200 poly 60.0 = 100", "200 poly 64.0 = 100",
			"200 poly 67.0 = 100", "300 x2 50.0 = 9", "400 off 60.0", "400 poly 64.0 = 0", "400 x2 64.0 = 2",
			"400 off 67.0", "500 x2 60.0 = 3", "500 x2 67.0 = 3", "600 x2 64.0 = 4", "600 x2 68.0 = 4",
			"600 x2 71.0 = 4", "700 off 64.0", "700 off 68.0", "700 off 71.0", "800 x2 64.0 = 5", "800 x2 68.0 = 5",
			"800 x2 71.0 = 5"});
}

TEST_CASE("the transformer deletes a note's expression with the note", "[unit]")
{
	using processors::Transformer;
	const Lines lines = through("transformer",
		{{Transformer::Condition, Transformer::Pitch}, {Transformer::Minimum, 64.0},
			{Transformer::Action, Transformer::Delete}},
		{played(Type::NoteOn, 0, 60), tuned(0, 60, 1.0), played(Type::NoteOn, 0, 64), tuned(0, 64, 2.0),
			pressed(10, 64, 100), tuned(20, 64, 3.0)},
		64, 64);
	CHECK(lines == Lines{"0 on 60.0", "0 x2 60.0 = 1"});
}

namespace
{
	// 120 BPM at 48 kHz: a beat is 24000 samples.
	constexpr int64_t g_beatTicks = 1720320;

	int64_t ticksOf(int64_t samples)
	{
		return samples * g_beatTicks / 24000;
	}

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// An instrument track playing the note probe, with a note of a second on channel 3 that bends up a semitone every
	// 1000 samples, late samples after that, and gets brighter at 500.
	struct Song
	{
		explicit Song(int blockSize = 64, int threads = 1, int64_t late = 0) : engine(gnubase::audio::makeBackends())
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 1}});
			run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
			const Json added = run(client, "track.add", {{"type", "instrument"}});
			channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
			track = added.at("track").at("id").get<ObjectId>();
			part = addPart(track, 60, late);
			run(client, "midi.capture", {{"start", true}});
		}

		ObjectId addPart(ObjectId onTrack, int pitch, int64_t late = 0)
		{
			const auto added =
				run(client, "midiPart.add", {{"track", onTrack}, {"position", 0}, {"length", 4 * g_beatTicks}})
					.at("part")
					.at("id")
					.get<ObjectId>();
			Json points = Json::array();
			for (int i = 0; i < 40; ++i)
				points.push_back({{"type", "tuning"}, {"position", ticksOf((int64_t{i} * 1000) + (i > 0 ? late : 0))},
					{"value", i}});
			points.push_back({{"type", "brightness"}, {"position", ticksOf(500)}, {"value", 1.0}});
			run(client, "note.add",
				{{"part", added},
					{"notes",
						{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", pitch}, {"velocity", 0.5},
							{"channel", 3}, {"expressions", points}}}}});
			return added;
		}

		// What the instruments played since the last call, one after another, as MIDI 1.0: a line per message, its
		// frame counted from the first message and its bytes, a bend as its semitones.
		std::string captured()
		{
			std::map<ObjectId, std::string> texts;
			const Json capture = run(client, "midi.capture");
			int64_t first = -1;
			for (const Json& each : capture.at("captured"))
			{
				std::string& text = texts[each.at("channel").get<ObjectId>()];
				const auto position = each.at("position").get<int64_t>();
				first = first < 0 ? position : first;
				const auto bytes = each.at("bytes").get<std::vector<int>>();
				text += std::to_string(position - first) + ":";
				if (bytes[0] == 0xE3)
				{
					text += "bend " + std::to_string(((((bytes[2] * 128) + bytes[1] - 8192) * 48) + 4096) / 8192);
				}
				else
				{
					for (const int byte : bytes)
						text += std::to_string(byte) + " ";
				}
				text += "\n";
			}
			std::string all;
			for (const auto& [instrument, text] : texts)
				all += text;
			return all;
		}

		void render(int64_t frames) { run(client, "audio.render", {{"frames", frames}}); }

		Engine engine;
		Client client{engine};
		ObjectId channel = 0;
		ObjectId track = 0;
		ObjectId part = 0;
	};
}

TEST_CASE(
	"a start, a locate and a cycle jump into a note play it with the bend and brightness it has there", "[integration]")
{
	const int blockSize = GENERATE(17, 64, 512);
	INFO("block size " << blockSize);
	Song song(blockSize);
	run(song.client, "transport.locate", {{"position", 5500}});
	run(song.client, "transport.play");
	song.render(1000);
	// As MPE: the bend and CC 74 before the note-on.
	CHECK(song.captured() == "0:bend 5\n0:179 74 127 \n0:147 60 64 \n500:bend 6\n");
	run(song.client, "transport.locate", {{"position", 300}});
	song.render(400);
	// CC 74 at MPE's initial value, which the note starts with, then its own.
	CHECK(song.captured() == "0:131 60 0 \n0:bend 0\n0:179 74 64 \n0:147 60 64 \n200:179 74 127 \n");
	run(song.client, "transport.stop");
	song.render(blockSize);
	song.captured();

	run(song.client, "transport.set", {{"left", 2500}, {"right", 4200}, {"cycle", true}});
	run(song.client, "transport.locate", {{"position", 2500}});
	run(song.client, "transport.play");
	song.render(2000);
	CHECK(song.captured() ==
		"0:bend 2\n0:179 74 127 \n0:147 60 64 \n500:bend 3\n1500:bend 4\n1700:131 60 0 \n1700:bend 2\n"
		"1700:179 74 127 \n1700:147 60 64 \n");
}

TEST_CASE("expression chased into MIDI effects plays the same for any number of processing threads", "[integration]")
{
	const auto playedWith = [](int threads)
	{
		// The song's instrument track, and two MIDI tracks that play to another one, each with its own effects.
		Song song(64, threads);
		const Json chord = {{"effect", "chordGenerator"}};
		const Json arpeggio = {{"effect", "arpeggiator"}};
		run(song.client, "channel.set", {{"channel", song.channel}, {"midiInserts", {{"slots", {chord, arpeggio}}}}});
		const auto output = run(song.client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
		run(song.client, "channel.set", {{"channel", output}, {"instrument", "noteProbe"}});
		for (const int pitch : {48, 77})
		{
			const Json midi = run(song.client, "track.add", {{"type", "midi"}});
			song.addPart(midi.at("track").at("id").get<ObjectId>(), pitch);
			run(song.client, "channel.set",
				{{"channel", midi.at("channel").at("id")}, {"output", output},
					{"midiInserts", {{"slots", {pitch == 48 ? chord : arpeggio}}}}});
		}
		run(song.client, "transport.locate", {{"position", 5500}});
		run(song.client, "transport.play");
		song.render(8000);
		return song.captured();
	};
	const std::string one = playedWith(1);
	INFO(one);
	// The chord's root, then its third a sixteenth later, with the bend that the held note has by then.
	CHECK(one.find("0:bend 5\n0:179 74 127 \n0:147 60 64 \n") != std::string::npos);
	CHECK(one.find("6000:bend 11\n6000:179 74 127 \n6000:147 64 64 \n") != std::string::npos);
	CHECK(one.find(":147 55 64 \n") != std::string::npos);     // the first MIDI track's chord
	CHECK(one.find("6000:147 77 64 \n") != std::string::npos); // the second one's arpeggio
	CHECK(playedWith(4) == one);
}

TEST_CASE(
	"an arpeggio merged from the locators plays with the expression that playback gave its notes", "[integration]")
{
	// Each step lasts until the next one, and no bend comes where a step starts: what follows a note from its end on
	// isn't merged.
	const Json inserts = {{"slots", {{{"effect", "arpeggiator"}, {"parameters", {{"gate", 100}}}}}}};
	const auto play = [](Song& song)
	{
		run(song.client, "transport.play");
		song.render(48000);
		return song.captured();
	};
	Song played(64, 1, 100);
	run(played.client, "channel.set", {{"channel", played.channel}, {"midiInserts", inserts}});
	const std::string expected = play(played);
	INFO(expected);
	REQUIRE(expected.find("6000:131 60 0 \n6000:bend 5\n6000:179 74 127 \n6000:147 60 64 \n") != std::string::npos);

	Song merged(64, 1, 100);
	run(merged.client, "channel.set", {{"channel", merged.channel}, {"midiInserts", inserts}});
	run(merged.client, "midi.merge",
		{{"start", 0}, {"end", 48000}, {"tracks", {merged.track}}, {"includeInserts", true}});
	run(merged.client, "event.set", {{"events", {merged.part}}, {"mute", true}});
	CHECK(play(merged) == expected);
}
