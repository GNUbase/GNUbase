// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/sequencer.h"
#include "engine/document/rendersnapshot.h"
#include "engine/graph/graph.h"
#include "engine/midi/midivalues.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using graph::ProcessEvent;
using Type = graph::ProcessEvent::Type;

namespace
{
	// An event as a test expects it: its frame counted from the first block, and what it is.
	struct Heard
	{
		int64_t frame = 0;
		Type type = Type::NoteOn;
		int channel = 0;
		int key = 0;
		uint32_t value = 0;
		std::vector<uint8_t> data; // SysEx

		bool operator==(const Heard& other) const
		{
			return frame == other.frame && type == other.type && channel == other.channel && key == other.key &&
				value == other.value && data == other.data;
		}
	};

	std::ostream& operator<<(std::ostream& out, const Heard& heard)
	{
		return out << "{frame " << heard.frame << ", type " << static_cast<int>(heard.type) << ", channel "
				   << heard.channel << ", key " << heard.key << ", value " << heard.value << "}";
	}

	Heard on(int64_t frame, int key, int channel = 0)
	{
		return {frame, Type::NoteOn, channel, key, 0, {}};
	}

	Heard off(int64_t frame, int key, int channel = 0)
	{
		return {frame, Type::NoteOff, channel, key, 0, {}};
	}

	RenderNote note(int64_t start, int64_t end, int pitch, int channel = 0)
	{
		RenderNote result;
		result.start = start;
		result.end = end;
		result.pitch = static_cast<uint8_t>(pitch);
		result.velocity = 40000;
		result.channel = static_cast<uint8_t>(channel);
		return result;
	}

	RenderController control(int64_t position, int number, uint32_t value)
	{
		RenderController result;
		result.position = position;
		result.number = static_cast<uint8_t>(number);
		result.value = value;
		return result;
	}

	// Drives a processor block by block with the transport's cycle model and collects what it sends on.
	class Player
	{
	public:
		Player(std::shared_ptr<graph::Processor> processor, uint32_t blockSize)
			: m_processor(std::move(processor)), m_blockSize(blockSize), m_in(graph::g_maxEventsPerBlock),
			  m_out(graph::g_maxEventsPerBlock)
		{
			m_processor->prepareFor(48000.0, blockSize);
			for (int c = 0; c < 2; ++c)
			{
				m_buffers[c].assign(blockSize, 0.0f);
				m_audio[c] = m_buffers[c].data();
			}
		}

		void setCycle(int64_t left, int64_t right)
		{
			m_cycleLeft = left;
			m_cycleRight = right;
		}

		void locate(int64_t position) { m_position = position; }

		// Plays frames from the current position, block by block.
		void play(int64_t frames)
		{
			while (frames > 0)
			{
				const auto block = static_cast<uint32_t>(std::min<int64_t>(m_blockSize, frames));
				std::vector<graph::TransportSegment> segments;
				uint32_t offset = 0;
				while (offset < block)
				{
					uint32_t length = block - offset;
					const bool cycles = m_cycleRight > m_cycleLeft && m_position < m_cycleRight;
					if (cycles)
						length = static_cast<uint32_t>(std::min<int64_t>(length, m_cycleRight - m_position));
					segments.push_back({offset, length, m_position});
					offset += length;
					m_position += length;
					if (cycles && m_position == m_cycleRight)
						m_position = m_cycleLeft;
				}
				process({true, segments.front().position, segments.data(), segments.size()}, block);
				frames -= block;
			}
		}

		// One stopped block.
		void stop() { process({false, m_position, nullptr, 0}, m_blockSize); }

		// Events for the processor's input in the next block.
		void send(const ProcessEvent& event) { m_in.add(event); }

		std::vector<Heard> heard;

	private:
		void process(const graph::TransportBlock& transport, uint32_t frames)
		{
			m_out.clear();
			m_processor->process({m_audio.data(), 2, frames, m_in, m_out, transport});
			m_in.clear();
			for (const ProcessEvent& event : m_out)
			{
				Heard h{m_frame + event.offset, event.type, event.channel, event.key, event.value, {}};
				if (event.type == Type::NoteOn || event.type == Type::NoteOff)
					h.value = 0;
				if (event.type == Type::SysEx)
					h.data.assign(event.data, event.data + event.size);
				heard.push_back(std::move(h));
			}
			m_frame += frames;
		}

		std::shared_ptr<graph::Processor> m_processor;
		uint32_t m_blockSize;
		graph::EventBuffer m_in;
		graph::EventBuffer m_out;
		std::array<std::vector<float>, 2> m_buffers;
		std::array<float*, 2> m_audio{};
		int64_t m_cycleLeft = 0;
		int64_t m_cycleRight = 0;
		int64_t m_position = 0;
		int64_t m_frame = 0;
	};

	std::shared_ptr<MidiSequencer> sequencer(
		std::vector<RenderNote> notes, std::vector<RenderController> controllers = {})
	{
		auto result = std::make_shared<MidiSequencer>();
		auto sequence = std::make_unique<MidiSequence>();
		sequence->notes = std::move(notes);
		sequence->controllers = std::move(controllers);
		result->setSequence(std::move(sequence));
		return result;
	}
}

TEST_CASE("MIDI 1.0 values scale to the internal resolution and back without loss", "[unit]")
{
	using namespace midi;
	for (uint32_t v = 0; v < 128; ++v)
	{
		CHECK(velocityToMidi1(velocityFromMidi1(static_cast<uint8_t>(v))) == v);
		CHECK(controllerToMidi1(controllerFromMidi1(static_cast<uint8_t>(v))) == v);
	}
	for (uint32_t v = 0; v < 16384; ++v)
		CHECK(pitchBendToMidi1(pitchBendFromMidi1(static_cast<uint16_t>(v))) == v);

	// Zero, the center and the maximum stay where they are.
	CHECK(velocityFromMidi1(0) == 0);
	CHECK(velocityFromMidi1(64) == 0x8000);
	CHECK(velocityFromMidi1(127) == 0xFFFF);
	CHECK(controllerFromMidi1(64) == 0x80000000U);
	CHECK(controllerFromMidi1(127) == 0xFFFFFFFFU);
	CHECK(pitchBendFromMidi1(8192) == g_pitchBendCenter);
	CHECK(pitchBendFromMidi1(16383) == 0xFFFFFFFFU);

	// Rising MIDI 1.0 values stay rising.
	for (uint32_t v = 1; v < 128; ++v)
		CHECK(controllerFromMidi1(static_cast<uint8_t>(v)) > controllerFromMidi1(static_cast<uint8_t>(v - 1)));

	// A soft note-on stays a note-on in MIDI 1.0, where velocity 0 means note-off.
	CHECK(noteOnVelocityToMidi1(1) == 1);
	CHECK(noteOnVelocityToMidi1(0xFFFF) == 127);
}

TEST_CASE("the sequencer sends notes and controllers at their sample offsets, for any block size", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 7U, 16U, 64U);
	INFO("block size " << blockSize);
	Player player(
		sequencer({note(10, 30, 60), note(15, 40, 64), note(30, 31, 60)}, {control(12, 7, 99), control(30, 1, 5)}),
		blockSize);
	player.play(50);

	const std::vector<Heard> expected = {on(10, 60), {12, Type::Controller, 0, 7, 99, {}}, on(15, 64),
		// At one sample: note-offs first, then controllers, then note-ons.
		off(30, 60), {30, Type::Controller, 0, 1, 5, {}}, on(30, 60), off(31, 60), off(40, 64)};
	CHECK(player.heard == expected);
}

TEST_CASE("stopping and locating end the notes that sound", "[unit]")
{
	Player player(sequencer({note(0, 100, 62), note(5, 100, 60, 3), note(200, 300, 67), note(250, 260, 69)}), 16);
	player.play(32); // both notes sound
	player.stop();   // note-offs at the stopped block's start, by channel and pitch
	player.stop();   // nothing more
	CHECK(player.heard == std::vector<Heard>{on(0, 62), on(5, 60, 3), off(32, 62), off(32, 60, 3)});

	player.heard.clear();
	player.locate(240);
	player.play(16); // frames 64 to 80; 67 started before the locate position: not played
	player.locate(10);
	player.play(16); // the locate ends 69 at the block's start
	CHECK(player.heard == std::vector<Heard>{on(74, 69), off(80, 69)});
}

TEST_CASE("cycle playback ends notes at the jump and plays the notes after the left locator again", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 16U, 64U, 100U);
	INFO("block size " << blockSize);
	// Cycle 100 to 200: a note from before the left locator, one across the right one, one at the left locator.
	Player player(sequencer({note(90, 120, 50), note(100, 110, 52), note(180, 250, 54)}), blockSize);
	player.setCycle(100, 200);
	player.locate(80);
	player.play(320); // 80 to 200, 100 to 200, 100 to 200

	const std::vector<Heard> expected = {on(10, 50), on(20, 52), off(30, 52), off(40, 50), on(100, 54),
		// The jump at frame 120 ends 54; the note at the left locator starts there.
		off(120, 54), on(120, 52), off(130, 52), on(200, 54), off(220, 54), on(220, 52), off(230, 52), on(300, 54)};
	CHECK(player.heard == expected);
}

TEST_CASE("a note that starts again while it sounds ends first, and a removed note still ends", "[unit]")
{
	auto sequence = sequencer({note(0, 50, 60), note(20, 30, 60)});
	Player player(sequence, 16);
	player.play(16);
	auto empty = std::make_unique<MidiSequence>();
	sequence->setSequence(std::move(empty)); // the note at 0 is gone from the project while it sounds
	player.play(48);
	CHECK(player.heard == std::vector<Heard>{on(0, 60), off(50, 60)});

	Player again(sequencer({note(0, 50, 60), note(20, 30, 60)}), 16);
	again.play(64);
	CHECK(again.heard == std::vector<Heard>{on(0, 60), off(20, 60), on(20, 60), off(30, 60)});
}

TEST_CASE("every kind of MIDI event reaches the instrument with its values", "[unit]")
{
	std::vector<RenderController> controllers(6);
	controllers[0] = control(1, 74, 0x12345678);
	controllers[1].position = 2;
	controllers[1].type = ControllerType::PitchBend;
	controllers[1].value = midi::g_pitchBendCenter + 5;
	controllers[1].channel = 2;
	controllers[2].position = 3;
	controllers[2].type = ControllerType::ChannelPressure;
	controllers[2].value = 77;
	controllers[3].position = 4;
	controllers[3].type = ControllerType::PolyPressure;
	controllers[3].number = 61;
	controllers[3].value = 88;
	controllers[4].position = 5;
	controllers[4].type = ControllerType::Program;
	controllers[4].number = 12;
	controllers[4].value = 300; // the bank
	controllers[5].position = 6;
	controllers[5].type = ControllerType::SysEx;
	controllers[5].data = {0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7};

	Player player(sequencer({}, controllers), 4);
	ProcessEvent incoming;
	incoming.offset = 1;
	incoming.type = Type::NoteOn;
	incoming.key = 40;
	player.send(incoming); // from a MIDI track routed here: passed on in offset order, note-ons after controllers
	player.play(8);

	const std::vector<Heard> expected = {{1, Type::Controller, 0, 74, 0x12345678, {}}, on(1, 40),
		{2, Type::PitchBend, 2, 0, midi::g_pitchBendCenter + 5, {}}, {3, Type::ChannelPressure, 0, 0, 77, {}},
		{4, Type::PolyPressure, 0, 61, 88, {}}, {5, Type::Program, 0, 12, 300, {}},
		{6, Type::SysEx, 0, 0, 0, {0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7}}};
	CHECK(player.heard == expected);
}

namespace
{
	// An instrument that hands on what it gets, so the test sees what reached it.
	class Echo : public graph::Processor
	{
	public:
		void process(const graph::ProcessContext& context) noexcept override
		{
			for (const ProcessEvent& event : context.eventsIn)
				context.eventsOut.add(event);
		}
	};
}

namespace
{
	ProcessEvent noteOnEvent(uint32_t offset, int key)
	{
		ProcessEvent event;
		event.offset = offset;
		event.type = Type::NoteOn;
		event.key = static_cast<uint8_t>(key);
		return event;
	}

	// Fills the processor's input for the next block, as many MIDI tracks with dense controller lanes would.
	void fillInput(Player& player)
	{
		ProcessEvent event;
		event.type = Type::Controller;
		for (size_t i = 0; i < graph::g_maxEventsPerBlock; ++i)
			player.send(event);
	}

	std::vector<Heard> notesIn(const std::vector<Heard>& heard)
	{
		std::vector<Heard> notes;
		std::copy_if(heard.begin(), heard.end(), std::back_inserter(notes),
			[](const Heard& h) { return h.type == Type::NoteOn || h.type == Type::NoteOff; });
		return notes;
	}
}

TEST_CASE("an instrument channel plays its own parts and its MIDI tracks", "[unit]")
{
	auto channel = std::make_shared<InstrumentChannel>(sequencer({note(4, 100, 70)}), std::make_shared<Echo>());
	Player player(channel, 8);
	player.send(noteOnEvent(2, 30)); // from a MIDI track routed here
	player.play(8);
	CHECK(player.heard == std::vector<Heard>{on(2, 30), on(4, 70)});
}

TEST_CASE("a note that starts where another source's note of the same pitch ends sounds", "[unit]")
{
	// The instrument track's own note ends at 8, where a MIDI track routed to it starts the same pitch.
	auto channel = std::make_shared<InstrumentChannel>(sequencer({note(0, 8, 60)}), std::make_shared<Echo>());
	Player player(channel, 8);
	player.play(8);
	player.send(noteOnEvent(0, 60));
	player.play(8);
	CHECK(player.heard == std::vector<Heard>{on(0, 60), off(8, 60), on(8, 60)});
}

TEST_CASE("input queued from two device blocks plays in the order it came in one processed block", "[unit]")
{
	const std::string kind = GENERATE(std::string("injected"), std::string("thru"));
	const auto [pressOffset, releaseOffset, heardRelease] =
		GENERATE(table<uint32_t, uint32_t, uint32_t>({{400, 10, 10}, {0, 0, 0}, {400, 400, 127}}));
	CAPTURE(kind, pressOffset, releaseOffset);
	auto seq = sequencer({});
	auto channel = std::make_shared<InstrumentChannel>(seq, std::make_shared<Echo>());
	Player player(channel, 128);
	ProcessEvent press = noteOnEvent(pressOffset, 60);
	ProcessEvent release = press;
	release.type = Type::NoteOff;
	release.offset = releaseOffset;
	release.velocity = 0;
	if (kind == "injected")
	{
		seq->queueInjected(press, 0, false, 0);
		seq->queueInjected(release, 0, false, 512);
	}
	else
	{
		seq->queueThru(true, 0, 0);
		seq->queueThruEvent(press, 0);
		seq->queueThru(true, 0, 512);
		seq->queueThruEvent(release, 512);
	}
	player.locate(512);
	player.play(128);
	CHECK(player.heard == std::vector<Heard>{on(0, 60), off(static_cast<int64_t>(heardRelease), 60)});
}

TEST_CASE("SysEx from the input plays through a track as it came, unless the thru filter leaves it out", "[unit]")
{
	const bool filtered = GENERATE(false, true);
	auto seq = std::make_shared<MidiSequencer>();
	auto sequence = std::make_unique<MidiSequence>();
	// On MIDI channel 4, and with channel 1 filtered: SysEx has no channel.
	sequence->inputChannel = 3;
	sequence->thruFilter = MidiFilter::fromJson({{"channels", {1}}});
	if (filtered)
		sequence->thruFilter = MidiFilter::fromJson({{"types", {"sysEx"}}});
	seq->setSequence(std::move(sequence));
	Player player(seq, 64);
	const std::vector<uint8_t> dump = {0xF0, 0x7D, 0x01, 0x02, 0xF7};
	ProcessEvent event;
	event.type = Type::SysEx;
	event.offset = 5;
	event.data = dump.data();
	event.size = static_cast<uint32_t>(dump.size());
	seq->queueThru(true, 0, 0);
	seq->queueThruEvent(event, 0);
	player.play(64);
	REQUIRE(seq->input().size() == 1); // what a recording takes
	CHECK(player.heard == (filtered ? std::vector<Heard>() : std::vector<Heard>{{5, Type::SysEx, 0, 0, 0, dump}}));
}

TEST_CASE("when a MIDI track leaves, its instrument ends the notes only that track holds", "[unit]")
{
	// Two MIDI tracks routed to the instrument track: one stays, one is removed or rerouted.
	auto staying = sequencer({note(0, 100, 31)});
	auto departed = sequencer({note(0, 100, 30), note(0, 100, 31), note(0, 100, 40)});
	Player stayingPlayer(staying, 8);
	Player departedPlayer(departed, 8);
	stayingPlayer.play(8);
	departedPlayer.play(8);

	auto channel = std::make_shared<InstrumentChannel>(sequencer({note(4, 100, 70)}), std::make_shared<Echo>());
	Player player(channel, 8);
	for (const int key : {30, 31, 31, 40})
		player.send(noteOnEvent(0, key)); // what the two tracks sent
	player.play(8);
	REQUIRE(player.heard == std::vector<Heard>{on(0, 30), on(0, 31), on(0, 31), on(0, 40), on(4, 70)});

	// The audio thread does this when it starts the program without the departed track. The staying track still
	// holds 31 and the instrument track its own 70.
	player.heard.clear();
	channel->releaseNotesOf(*departed, {staying}, {});
	player.play(8);
	CHECK(player.heard == std::vector<Heard>{off(8, 30), off(8, 40)});

	// The departed track forgot its notes: wherever it goes now, it doesn't end them again.
	departedPlayer.heard.clear();
	departedPlayer.stop();
	CHECK(departedPlayer.heard.empty());
}

TEST_CASE("an instrument channel ends every note it holds when the transport stops", "[unit]")
{
	auto channel = std::make_shared<InstrumentChannel>(sequencer({note(4, 100, 70)}), std::make_shared<Echo>());
	Player player(channel, 8);
	player.send(noteOnEvent(2, 30)); // from a MIDI track that is gone by now, so nothing else ends it
	player.play(8);
	player.stop();
	player.stop(); // nothing more
	CHECK(player.heard == std::vector<Heard>{on(2, 30), on(4, 70), off(8, 70), off(8, 30)});
}

TEST_CASE("a full event buffer delays note-offs to a later block instead of dropping them", "[unit]")
{
	SECTION("the sequencer's own controller events fill the block")
	{
		const std::vector<RenderController> dense(graph::g_maxEventsPerBlock + 100, control(2, 1, 0));
		Player player(sequencer({note(0, 10, 60), note(5, 70, 62)}, dense), 64);
		player.play(128);
		// The block holds the first note-on and controllers up to its capacity; the rest of the block is skipped,
		// and the note that ended in it ends where the next block starts.
		CHECK(player.heard.size() == graph::g_maxEventsPerBlock + 1);
		CHECK(notesIn(player.heard) == std::vector<Heard>{on(0, 60), off(64, 60)});
	}
	SECTION("a note ends in a block that incoming events fill")
	{
		Player player(sequencer({note(0, 20, 60)}), 16);
		player.play(16);
		fillInput(player);
		player.play(16); // the note ends at 20 but there is no room
		player.play(16);
		CHECK(notesIn(player.heard) == std::vector<Heard>{on(0, 60), off(32, 60)});
	}
	SECTION("the transport stops in a full block")
	{
		Player player(sequencer({note(0, 1000, 60)}), 16);
		player.play(16);
		fillInput(player);
		player.stop();
		player.stop();
		CHECK(notesIn(player.heard) == std::vector<Heard>{on(0, 60), off(32, 60)});
	}
	SECTION("playback jumps in a full block")
	{
		// Cycle 0 to 100: the note doesn't end before the jump, and after it its end is never reached.
		Player player(sequencer({note(90, 300, 60)}), 16);
		player.setCycle(0, 100);
		player.locate(80);
		player.play(16);
		fillInput(player);
		player.play(32); // jumps at frame 20, in the full block
		CHECK(notesIn(player.heard) == std::vector<Heard>{on(10, 60), off(32, 60)});
	}
}

TEST_CASE("a held live note that a second note-on for its key ends in a full block ends in the next one", "[unit]")
{
	const auto transposed = [](int semitones)
	{
		auto sequence = std::make_unique<MidiSequence>();
		sequence->modifiers.transpose = semitones;
		return sequence;
	};
	const auto block = GENERATE(as<uint32_t>(), 8, 16, 64);
	auto played = std::make_shared<MidiSequencer>();
	played->setSequence(transposed(12));
	Player player(played, block);
	// The audio engine fills the input for each block.
	played->queueInjected(noteOnEvent(2, 60), 0, false, 0);
	player.play(block);
	// The key is still held when the transpose changes: its next note-on goes elsewhere, so the first note must end,
	// but incoming events fill the block. It ends where the next block starts.
	played->setSequence(transposed(5));
	fillInput(player);
	played->queueInjected(noteOnEvent(4, 60), 0, false, block);
	player.play(block);
	player.play(block);
	CHECK(notesIn(player.heard) == std::vector<Heard>{on(2, 72), off(2 * static_cast<int64_t>(block), 72)});
}

namespace
{
	// An instrument in a graph that notes what reaches it and which keys it holds.
	class Recorder : public graph::Processor
	{
	public:
		void process(const graph::ProcessContext& context) noexcept override
		{
			for (const ProcessEvent& event : context.eventsIn)
			{
				const bool note = event.type == Type::NoteOn || event.type == Type::NoteOff;
				heard.push_back(
					{m_frame + event.offset, event.type, event.channel, event.key, note ? 0 : event.value, {}});
				if (note)
					held[((event.channel % 16) * 128) + (event.key % 128)] = event.type == Type::NoteOn;
			}
			m_frame += context.frames;
		}

		std::vector<Heard> heard;
		std::array<bool, size_t{16} * 128> held{};

	private:
		int64_t m_frame = 0;
	};

	// Plays a graph from frame 0, block by block.
	void play(const graph::CompiledGraph& compiled, uint32_t blockSize, int64_t frames)
	{
		for (int64_t position = 0; position < frames; position += blockSize)
		{
			const graph::TransportSegment segment{0, blockSize, position};
			compiled.process(blockSize, {true, position, &segment, 1});
		}
	}

	graph::NodeDesc instrumentNode(std::shared_ptr<graph::Processor> instrument)
	{
		return {graph::NodeKind::Channel, 0, ChannelFormat::Stereo,
			std::make_shared<InstrumentChannel>(sequencer({}), std::move(instrument))};
	}
}

TEST_CASE("every note ends when several MIDI tracks fill an instrument's input in one block", "[unit]")
{
	// Four MIDI tracks start 256 notes each together, and at frame 400 end them where as many new notes on other
	// channels start: twice the events an instrument's input holds.
	const uint32_t blockSize = GENERATE(1u, 64u, 333u);
	CAPTURE(blockSize);
	auto recorder = std::make_shared<Recorder>();
	graph::GraphDesc desc;
	for (int track = 0; track < 4; ++track)
	{
		std::vector<RenderNote> notes;
		for (const auto& [start, end] : {std::pair{0, 400}, std::pair{400, 800}})
			for (int n = 0; n < 256; ++n)
				notes.push_back(note(start, end, n % 128, (start / 50) + (track * 2) + (n / 128)));
		desc.nodes.push_back({graph::NodeKind::Channel, 0, ChannelFormat::None, sequencer(std::move(notes))});
		desc.events.push_back({track, 4});
	}
	desc.nodes.push_back(instrumentNode(recorder));
	const graph::CompiledGraph compiled(desc, 48000.0, blockSize);
	play(compiled, blockSize, 1200);
	CHECK(std::count_if(recorder->heard.begin(), recorder->heard.end(),
			  [](const Heard& h) { return h.type == Type::NoteOn; }) >= 1024);
	CHECK(std::count(recorder->held.begin(), recorder->held.end(), true) == 0);
}

TEST_CASE("one source's events at one offset reach the instrument in their order", "[unit]")
{
	// Live MIDI input or a plugin on one MIDI track plays a note of no length, and a note-on followed by pressure.
	// Another MIDI track's note of the same pitch ends there, and its note-off still comes before the note-ons.
	auto recorder = std::make_shared<Recorder>();
	graph::GraphDesc desc;
	desc.nodes.push_back({graph::NodeKind::Channel, 0, ChannelFormat::None, nullptr});
	desc.nodes.push_back({graph::NodeKind::Channel, 0, ChannelFormat::None, nullptr});
	desc.nodes.push_back(instrumentNode(recorder));
	desc.events = {{0, 2}, {1, 2}};
	const graph::CompiledGraph compiled(desc, 48000.0, 8);
	const auto noteOffEvent = [](uint32_t offset, int key)
	{
		ProcessEvent event = noteOnEvent(offset, key);
		event.type = Type::NoteOff;
		return event;
	};
	ProcessEvent pressure;
	pressure.offset = 3;
	pressure.type = Type::ChannelPressure;
	pressure.value = 77;
	for (const ProcessEvent& event : {noteOnEvent(3, 60), noteOffEvent(3, 60), noteOnEvent(3, 62), pressure})
		REQUIRE(compiled.events(0).add(event));
	REQUIRE(compiled.events(1).add(noteOffEvent(3, 62)));
	play(compiled, 8, 8);
	CHECK(recorder->heard ==
		std::vector<Heard>{off(3, 62), on(3, 60), off(3, 60), on(3, 62), {3, Type::ChannelPressure, 0, 0, 77, {}}});
	CHECK(recorder->held[62]);
}

namespace
{
	RenderController controller(int64_t position, ControllerType type, int number, uint32_t value, int channel = 0)
	{
		RenderController result;
		result.position = position;
		result.type = type;
		result.number = static_cast<uint16_t>(number);
		result.value = value;
		result.channel = static_cast<uint8_t>(channel);
		return result;
	}

	// A registered or assignable controller event as the document holds it: a 14-bit number and data entry.
	RenderController parameter(int64_t position, bool registered, int number, int data, int channel = 0)
	{
		return controller(position, registered ? ControllerType::Registered : ControllerType::Assignable, number,
			midi::scaleUp(static_cast<uint32_t>(data), 14, 32), channel);
	}

	// The control change a byte goes out as, at MIDI 1.0's resolution scaled up.
	Heard cc(int64_t frame, int channel, int number, int byte)
	{
		return {frame, Type::Controller, channel, number, midi::controllerFromMidi1(static_cast<uint8_t>(byte)), {}};
	}

	MidiChase chaseAll()
	{
		MidiChase chase;
		chase.notes = true;
		chase.controllers = true;
		chase.programs = true;
		chase.pitchBend = true;
		return chase;
	}

	std::shared_ptr<MidiSequencer> chasing(MidiChase chase, std::vector<RenderNote> notes,
		std::vector<RenderController> controllers = {}, std::vector<RenderPart> parts = {})
	{
		auto result = std::make_shared<MidiSequencer>();
		// Each controller event in the first part it falls into, unless the test chose one (or g_soundSlotPart).
		for (RenderController& c : controllers)
			for (size_t i = 0; c.part == -1 && i < parts.size(); ++i)
				if (parts[i].start <= c.position && c.position < parts[i].end)
					c.part = static_cast<int32_t>(i);
		auto sequence = std::make_unique<MidiSequence>();
		sequence->chase.push_back(makeChaseTrack(controllers, parts, *sequence));
		sequence->notes = std::move(notes);
		sequence->controllers = std::move(controllers);
		result->setSequence(std::move(sequence));
		result->setChase(chase);
		return result;
	}

	// Sends events of another kind for the processor's input in the next block, leaving room for count events.
	void fillInputBut(Player& player, size_t count)
	{
		ProcessEvent event;
		event.type = Type::ChannelPressure;
		for (size_t i = count; i < graph::g_maxEventsPerBlock; ++i)
			player.send(event);
	}

	std::vector<Heard> ofType(const std::vector<Heard>& heard, Type type)
	{
		std::vector<Heard> result;
		std::copy_if(
			heard.begin(), heard.end(), std::back_inserter(result), [type](const Heard& h) { return h.type == type; });
		return result;
	}

	// The types of the events heard at a frame, in their order.
	std::vector<Type> typesAt(const std::vector<Heard>& heard, int64_t frame)
	{
		std::vector<Type> types;
		for (const Heard& h : heard)
			if (h.frame == frame)
				types.push_back(h.type);
		return types;
	}
}

TEST_CASE("locating into held notes starts them there and ends them where they end, for any block size", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 7U, 16U, 64U);
	INFO("block size " << blockSize);
	// At 120: 60 and 64 sound, 67 has ended, 62 starts there, and 70 started again at 100: that one is chased.
	Player player(chasing(chaseAll(),
					  {note(0, 300, 60), note(10, 400, 70), note(50, 200, 64), note(90, 110, 67), note(100, 130, 70),
						  note(120, 150, 62)}),
		blockSize);
	player.locate(120);
	player.play(200);
	const std::vector<Heard> expected = {
		on(0, 60), on(0, 64), on(0, 70), on(0, 62), off(10, 70), off(30, 62), off(80, 64), off(180, 60)};
	CHECK(player.heard == expected);
}

TEST_CASE("a pitch that started again sounds after a jump only while the later note does", "[unit]")
{
	// As when playing through: the note at 500 ends the one at 0, and from 600 the pitch is silent.
	Player player(chasing(chaseAll(), {note(0, 1000, 60), note(500, 600, 60)}), 16);
	player.locate(550);
	player.play(64);
	player.locate(700);
	player.play(64);
	CHECK(player.heard == std::vector<Heard>{on(0, 60), off(50, 60)});
}

TEST_CASE(
	"a jump sends the last key switch of each pitch before it for a sample, in their order, then the notes", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 16U, 64U);
	INFO("block size " << blockSize);
	// Key switches (#175) C0 at 9, C#0 on channel 3 at 99 and C0 again at 199, each a sample before its note; a real
	// C#0 on channel 3 at 300.
	const auto keySwitch = [](int64_t start, int pitch, int channel)
	{
		RenderNote result = note(start, start + 1, pitch, channel);
		result.keySwitch = true;
		return result;
	};
	const std::vector<RenderNote> notes = {keySwitch(9, 24, 0), note(10, 50, 60), keySwitch(99, 25, 2),
		note(100, 150, 62, 2), note(150, 180, 63, 2), keySwitch(199, 24, 0), note(200, 250, 64), note(300, 310, 25, 2)};
	SECTION("between the notes of a slot")
	{
		// C#0 again before 63, and C0 before it, as they came; nothing of C0's slot sounds.
		Player player(chasing(chaseAll(), notes), blockSize);
		player.locate(150);
		player.play(40);
		const std::vector<Heard> expected = {
			on(0, 24), on(0, 25, 2), on(0, 63, 2), off(1, 24), off(1, 25, 2), off(30, 63, 2)};
		CHECK(player.heard == expected);
	}
	SECTION("after a real note of a key switch's pitch")
	{
		// The note at 300 isn't a key switch and has ended: only C0 is sent again.
		Player player(chasing(chaseAll(), notes), blockSize);
		player.locate(320);
		player.play(8);
		CHECK(player.heard == std::vector<Heard>{on(0, 24), off(1, 24)});
	}
	SECTION("without note chasing")
	{
		MidiChase chase = chaseAll();
		chase.notes = false;
		Player player(chasing(chase, notes), blockSize);
		player.locate(160);
		player.play(8);
		CHECK(player.heard.empty());
	}
}

TEST_CASE("a jump sends each chased controller's last value before it, in their order, then the notes", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 16U, 64U);
	INFO("block size " << blockSize);
	const std::vector<RenderController> controllers = {control(10, 7, 50),
		controller(15, ControllerType::Program, 3, 0), controller(18, ControllerType::Control, 1, 9, 1),
		controller(20, ControllerType::PitchBend, 0, 1000), control(30, 7, 80),
		controller(40, ControllerType::ChannelPressure, 0, 5), control(120, 10, 5)};
	Player player(chasing(chaseAll(), {note(100, 200, 60), note(120, 130, 62)}, controllers), blockSize);
	player.locate(120);
	player.play(64);
	player.locate(25); // while playing: 60 ends first
	player.play(16);

	const std::vector<Heard> expected = {{0, Type::Program, 0, 3, 0, {}}, {0, Type::Controller, 1, 1, 9, {}},
		{0, Type::PitchBend, 0, 0, 1000, {}}, {0, Type::Controller, 0, 7, 80, {}},
		{0, Type::Controller, 0, 10, 5, {}}, // at the position itself: played, not chased
		on(0, 60), on(0, 62), off(10, 62), off(64, 60), {64, Type::Controller, 0, 7, 50, {}},
		{64, Type::Program, 0, 3, 0, {}}, {64, Type::Controller, 1, 1, 9, {}}, {64, Type::PitchBend, 0, 0, 1000, {}},
		{69, Type::Controller, 0, 7, 80, {}}, {79, Type::ChannelPressure, 0, 0, 5, {}}};
	CHECK(player.heard == expected);
}

TEST_CASE("a jump chases each registered and assignable controller's last value by number, as its four control changes",
	"[unit]")
{
	// #2331: the render flattens an RPN or NRPN change into the parameter number's and data entry's control changes
	// (101, 100, 6, 38, or 99, 98, 6, 38), which a chase by controller number would leave out, setting whichever
	// parameter was selected before. Chased by number instead, each parameter's last value goes out as its four
	// control changes again, so playback that starts after them leaves the instrument at their value.
	const auto byte = [](int value) { return midi::controllerFromMidi1(static_cast<uint8_t>(value)); };
	const std::vector<RenderController> controllers = {control(10, 101, byte(0)), control(10, 100, byte(0)),
		control(10, 6, byte(2)), control(10, 38, byte(0)), control(12, 101, byte(1)), control(12, 100, byte(3)),
		control(12, 6, byte(64)), control(12, 38, byte(1)), control(14, 99, byte(2)), control(14, 98, byte(5)),
		control(14, 6, byte(127)), control(14, 38, byte(127)), control(16, 101, byte(0)), control(16, 100, byte(0)),
		control(16, 6, byte(100)), control(16, 38, byte(0)),
		controller(18, ControllerType::Control, 7, byte(50), 1), // a CC 7 on channel 1
		controller(5, ControllerType::Control, 6, byte(9))};     // a data entry alone: not chased
	Player player(chasing(chaseAll(), {}, controllers), 16);
	player.locate(20);
	player.play(16);
	// In time order of their last event before the position: registered 131 (at 12), assignable 261 (at 14),
	// registered 0 again (at 16), the CC 7 on channel 1 (at 18); each parameter as its four control changes.
	const std::vector<Heard> expected = {cc(0, 0, 101, 1), cc(0, 0, 100, 3), cc(0, 0, 6, 64), cc(0, 0, 38, 1),
		cc(0, 0, 99, 2), cc(0, 0, 98, 5), cc(0, 0, 6, 127), cc(0, 0, 38, 127), cc(0, 0, 101, 0), cc(0, 0, 100, 0),
		cc(0, 0, 6, 100), cc(0, 0, 38, 0), cc(0, 1, 7, 50)};
	CHECK(player.heard == expected);
}

TEST_CASE("a jump chases registered and assignable controller events by number and channel, or not at all", "[unit]")
{
	// The events as the document holds them, on two channels; with controller chasing off, none of them is chased.
	const std::vector<RenderController> controllers = {parameter(10, true, 0, 256),
		parameter(12, true, 16383, 16383, 2), parameter(14, false, 5, 8192, 2), parameter(16, true, 0, 0, 2)};
	Player player(chasing(chaseAll(), {}, controllers), 16);
	player.locate(20);
	player.play(16);
	const std::vector<Heard> expected = {cc(0, 0, 101, 0), cc(0, 0, 100, 0), cc(0, 0, 6, 2), cc(0, 0, 38, 0),
		cc(0, 2, 101, 127), cc(0, 2, 100, 127), cc(0, 2, 6, 127), cc(0, 2, 38, 127), cc(0, 2, 99, 0), cc(0, 2, 98, 5),
		cc(0, 2, 6, 64), cc(0, 2, 38, 0), cc(0, 2, 101, 0), cc(0, 2, 100, 0), cc(0, 2, 6, 0), cc(0, 2, 38, 0)};
	CHECK(player.heard == expected);

	MidiChase chase = chaseAll();
	chase.controllers = false;
	Player off(chasing(chase, {}, controllers), 16);
	off.locate(20);
	off.play(16);
	CHECK(off.heard.empty());
}

TEST_CASE("a sequencer's chase has a compact slot per parameter the sequence has, so it stays small", "[unit]")
{
	// #2331: a registered or assignable parameter's kind is a slot numbered when the chase index is built
	// (MidiSequence::parameters), not one per MIDI channel and number, so a MidiSequencer stays small enough for the
	// stack (tests construct it there).
	CHECK(sizeof(MidiSequencer) < 256 * 1024);
}

TEST_CASE("a chase covers every parameter the sequence has, sized by its slots, however many there are", "[unit]")
{
	// A sequence's chase slots aren't a fixed table: 1025 registered parameters, one more than the old table held, are
	// all chased, each as its four control changes.
	std::vector<RenderController> controllers;
	controllers.reserve(1025);
	for (int number = 0; number < 1025; ++number)
		controllers.push_back(parameter(10, true, number, number % 128));
	auto sequencer = chasing(chaseAll(), {}, controllers);
	Player player(sequencer, 16);
	player.locate(20);
	player.play(80);
	CHECK(ofType(player.heard, Type::Controller).size() == 1025 * 4);
}

TEST_CASE("a parameter on two of a sequence's chase tracks gets one slot, chased once with the latest value", "[unit]")
{
	// An instrument track's sequence holds the chase tracks of the MIDI tracks routed to it too, so the same
	// parameter on two of them keeps one slot and kind: the latest of each kind wins whichever track it is on.
	auto sequence = std::make_unique<MidiSequence>();
	sequence->chase.push_back(makeChaseTrack({parameter(10, true, 0, 256)}, {}, *sequence));
	sequence->chase.push_back(makeChaseTrack({parameter(20, true, 0, 512)}, {}, *sequence));
	REQUIRE(sequence->parameters.size() == 1);
	REQUIRE(sequence->chase[0].all.lanes.size() == 1);
	REQUIRE(sequence->chase[1].all.lanes.size() == 1);
	CHECK(sequence->chase[0].all.lanes[0].kind == sequence->chase[1].all.lanes[0].kind);
	auto instrument = std::make_shared<MidiSequencer>();
	instrument->setSequence(std::move(sequence));
	instrument->setChase(chaseAll());
	Player player(instrument, 16);
	player.locate(100);
	player.play(16);
	// Chased once, with the later track's value: data entry 512, as CC 6 = 4 and CC 38 = 0.
	CHECK(ofType(player.heard, Type::Controller) ==
		std::vector<Heard>{cc(0, 0, 101, 0), cc(0, 0, 100, 0), cc(0, 0, 6, 4), cc(0, 0, 38, 0)});
}

TEST_CASE("a chase still to send when the sequence changes goes on, holding the parameter entries back", "[unit]")
{
	// #2331: a pending chase of control changes, programs and pitch bends is chased again in the new sequence,
	// while the parameter entries are held back, as its slots could name other parameters there.
	const std::vector<RenderController> before = {parameter(10, true, 0, 256), control(12, 7, 50),
		controller(14, ControllerType::Program, 5, 0), controller(16, ControllerType::PitchBend, 0, 1000)};
	auto sequencer = chasing(chaseAll(), {}, before);
	Player player(sequencer, 16);
	fillInputBut(player, 2); // no room for the parameter's four control changes in the first block: it waits whole
	player.locate(100);
	player.play(16);
	CHECK(ofType(player.heard, Type::Controller).empty());
	player.heard.clear();
	auto sequence = std::make_unique<MidiSequence>();
	const std::vector<RenderController> after = {control(12, 7, 50), controller(14, ControllerType::Program, 5, 0),
		controller(16, ControllerType::PitchBend, 0, 1000), parameter(20, false, 7, 100, 3)};
	sequence->chase.push_back(makeChaseTrack(after, {}, *sequence));
	sequencer->setSequence(std::move(sequence));
	player.play(16);
	// The pending control change, program and pitch bend go out; neither the old parameter nor the new sequence's
	// parameter does.
	const std::vector<Heard> expected = {
		{16, Type::Controller, 0, 7, 50, {}}, {16, Type::Program, 0, 5, 0, {}}, {16, Type::PitchBend, 0, 0, 1000, {}}};
	CHECK(player.heard == expected);
}

TEST_CASE("only the chosen event types are chased", "[unit]")
{
	const std::vector<RenderController> controllers = {control(10, 7, 50),
		controller(15, ControllerType::Program, 3, 0), controller(20, ControllerType::PitchBend, 0, 1000),
		controller(25, ControllerType::ChannelPressure, 0, 5), controller(26, ControllerType::PolyPressure, 60, 5)};
	MidiChase chase;
	std::vector<Type> expected;
	SECTION("nothing")
	{
	}
	SECTION("notes")
	{
		chase.notes = true;
		expected = {Type::NoteOn};
	}
	SECTION("controllers")
	{
		chase.controllers = true;
		expected = {Type::Controller};
	}
	SECTION("program changes")
	{
		chase.programs = true;
		expected = {Type::Program};
	}
	SECTION("pitch bend")
	{
		chase.pitchBend = true;
		expected = {Type::PitchBend};
	}
	SECTION("everything: still no pressure")
	{
		chase = chaseAll();
		expected = {Type::Controller, Type::Program, Type::PitchBend, Type::NoteOn};
	}
	Player player(chasing(chase, {note(0, 100, 60)}, controllers), 16);
	player.locate(50);
	player.play(16);
	CHECK(typesAt(player.heard, 0) == expected);
}

TEST_CASE("chasing limited to parts takes only the part under the position", "[unit]")
{
	const std::vector<RenderController> controllers = {
		control(10, 7, 1), control(50, 1, 3), controller(110, ControllerType::Program, 4, 0), control(150, 7, 2)};
	const std::vector<RenderPart> parts = {{0, 100}, {100, 200}, {300, 400}};
	MidiChase chase = chaseAll();
	chase.beyondParts = false;
	Player player(chasing(chase, {}, controllers, parts), 16);
	player.locate(160);
	player.play(16);
	player.locate(250); // in no part
	player.play(16);
	player.locate(100); // at a part's start
	player.play(16);
	const std::vector<Heard> limited = {
		{0, Type::Program, 0, 4, 0, {}}, {0, Type::Controller, 0, 7, 2, {}}, {42, Type::Program, 0, 4, 0, {}}};
	CHECK(player.heard == limited);

	chase.beyondParts = true;
	Player beyond(chasing(chase, {}, controllers, parts), 16);
	beyond.locate(250);
	beyond.play(16);
	const std::vector<Heard> all = {
		{0, Type::Controller, 0, 1, 3, {}}, {0, Type::Program, 0, 4, 0, {}}, {0, Type::Controller, 0, 7, 2, {}}};
	CHECK(beyond.heard == all);
}

TEST_CASE("a locate while stopped chases the controllers but no notes", "[unit]")
{
	Player player(chasing(chaseAll(), {note(0, 500, 60)}, {control(10, 7, 1), control(100, 7, 2)}), 16);
	player.stop();
	player.locate(150);
	player.stop();   // frame 16
	player.stop();   // the same position: nothing
	player.play(16); // frame 48: starting playback chases again, with the notes
	player.stop();
	player.stop(); // where playback stopped: nothing
	const std::vector<Heard> expected = {
		{16, Type::Controller, 0, 7, 2, {}}, {48, Type::Controller, 0, 7, 2, {}}, on(48, 60), off(64, 60)};
	CHECK(player.heard == expected);
}

TEST_CASE("a locate while stopped also sends the controller events at the cursor", "[unit]")
{
	// A program change on a part's first tick: stopped, it is chased with the rest; playing from there, it plays
	// there and isn't chased as well.
	Player player(
		chasing(chaseAll(), {}, {control(10, 7, 1), controller(100, ControllerType::Program, 5, 0)}, {{100, 200}}), 16);
	player.stop();
	player.locate(100);
	player.stop(); // frame 16
	player.play(16);
	const std::vector<Heard> expected = {{16, Type::Controller, 0, 7, 1, {}}, {16, Type::Program, 0, 5, 0, {}},
		{32, Type::Controller, 0, 7, 1, {}}, {32, Type::Program, 0, 5, 0, {}}};
	CHECK(player.heard == expected);
}

TEST_CASE("chasing limited to parts ignores overlapping parts that ended before the position", "[unit]")
{
	// Part 0 from 0 to 1000 and part 1 from 100 to 200, both with CC 7; at 500 only part 0 sounds.
	std::vector<RenderController> controllers = {control(50, 7, 1), control(150, 7, 2)};
	controllers[0].part = 0;
	controllers[1].part = 1;
	MidiChase chase = chaseAll();
	chase.beyondParts = false;
	Player player(chasing(chase, {}, controllers, {{0, 1000}, {100, 200}}), 16);
	player.locate(500);
	player.play(16);
	CHECK(player.heard == std::vector<Heard>{{0, Type::Controller, 0, 7, 1, {}}});
}

TEST_CASE("chasing limited to parts takes the sound slots' output events, also between parts and after them", "[unit]")
{
	// A slot's CC 7 at 50 from part 0 (0 to 100), the track's (#1521); part 0's own CC 10 at 20 isn't chased outside
	// it. Part 1 from 300 to 400.
	std::vector<RenderController> controllers = {control(20, 10, 5), control(50, 7, 1)};
	controllers[1].part = g_soundSlotPart;
	MidiChase chase = chaseAll();
	chase.beyondParts = false;
	for (const int64_t position : {200, 500})
	{
		INFO("at " << position);
		Player player(chasing(chase, {}, controllers, {{0, 100}, {300, 400}}), 16);
		player.locate(position);
		player.play(16);
		CHECK(player.heard == std::vector<Heard>{{0, Type::Controller, 0, 7, 1, {}}});
	}
}

TEST_CASE(
	"chasing limited to parts takes a part's later event of a slot's kind, and the slot's at one position", "[unit]")
{
	MidiChase chase = chaseAll();
	chase.beyondParts = false;
	// The part's CC 7 at 100 after the slot's at 50 wins; at one position the slot's, which plays after it.
	const auto chased = [&chase](int64_t slotAt)
	{
		std::vector<RenderController> controllers = {control(slotAt, 7, 2), control(100, 7, 1)};
		controllers[0].part = g_soundSlotPart;
		Player player(chasing(chase, {}, controllers, {{0, 1000}}), 16);
		player.locate(500);
		player.play(16);
		return player.heard;
	};
	CHECK(chased(50) == std::vector<Heard>{{0, Type::Controller, 0, 7, 1, {}}});
	CHECK(chased(100) == std::vector<Heard>{{0, Type::Controller, 0, 7, 2, {}}});
}

TEST_CASE(
	"chasing limited to parts plays a slot's event at the position instead, and chases it while stopped", "[unit]")
{
	std::vector<RenderController> controllers = {control(100, 7, 1), control(500, 7, 2)};
	controllers[1].part = g_soundSlotPart;
	MidiChase chase = chaseAll();
	chase.beyondParts = false;
	SECTION("playing")
	{
		Player player(chasing(chase, {}, controllers, {{0, 1000}}), 16);
		player.locate(500);
		player.play(16);
		CHECK(player.heard == std::vector<Heard>{{0, Type::Controller, 0, 7, 2, {}}});
	}
	SECTION("stopped")
	{
		Player player(chasing(chase, {}, controllers, {{0, 1000}}), 16);
		player.stop();
		player.locate(500);
		player.stop(); // frame 16
		CHECK(player.heard == std::vector<Heard>{{16, Type::Controller, 0, 7, 2, {}}});
	}
}

TEST_CASE("cycle playback chases at every jump to the left locator", "[unit]")
{
	const uint32_t blockSize = GENERATE(1U, 16U, 100U);
	INFO("block size " << blockSize);
	Player player(chasing(chaseAll(), {note(90, 300, 50)}, {control(50, 7, 1), control(150, 7, 2)}), blockSize);
	player.setCycle(100, 200);
	player.locate(100);
	player.play(200);
	const std::vector<Heard> expected = {{0, Type::Controller, 0, 7, 1, {}}, on(0, 50),
		{50, Type::Controller, 0, 7, 2, {}}, off(100, 50), {100, Type::Controller, 0, 7, 1, {}}, on(100, 50),
		{150, Type::Controller, 0, 7, 2, {}}};
	CHECK(player.heard == expected);
}

TEST_CASE("a jump into a full block chases in the next block that has room", "[unit]")
{
	Player player(chasing(chaseAll(), {note(0, 1000, 60), note(10, 1000, 62)}, {control(5, 7, 1)}), 16);
	player.play(16);
	fillInput(player);
	player.locate(500);
	player.play(16); // no room: the notes end in the next block, and it chases there
	player.play(16);
	player.stop();
	const std::vector<Heard> expected = {on(0, 60), {5, Type::Controller, 0, 7, 1, {}}, on(10, 62), off(32, 60),
		off(32, 62), {32, Type::Controller, 0, 7, 1, {}}, on(32, 60), on(32, 62), off(48, 60), off(48, 62)};
	std::vector<Heard> heard;
	std::copy_if(player.heard.begin(), player.heard.end(), std::back_inserter(heard),
		[](const Heard& h) { return h.frame < 16 || h.frame >= 32; }); // without the input that filled the block
	CHECK(heard == expected);
}

TEST_CASE("an instrument chases its MIDI tracks' controller events with its own, the latest of each kind", "[unit]")
{
	// The instrument track's own CC 7 is older than that of the MIDI track routed to it; at one position, the later
	// track's wins. Each kind of controller event is sent once.
	auto sequence = std::make_unique<MidiSequence>();
	const std::vector<RenderController> own = {control(10, 7, 100), control(40, 1, 1)};
	const std::vector<RenderController> routed = {control(40, 1, 2), control(50, 7, 30)};
	sequence->chase.push_back(makeChaseTrack(own, {}, *sequence));
	sequence->chase.push_back(makeChaseTrack(routed, {}, *sequence));
	auto instrument = std::make_shared<MidiSequencer>();
	instrument->setSequence(std::move(sequence));
	instrument->setChase(chaseAll());
	Player player(instrument, 16);
	player.locate(100);
	player.play(16);
	CHECK(player.heard == std::vector<Heard>{{0, Type::Controller, 0, 1, 2, {}}, {0, Type::Controller, 0, 7, 30, {}}});
}

TEST_CASE(
	"an instrument leaves a MIDI track out of its chase in the blocks whose automation its mute button mutes", "[unit]")
{
	// The routed track's flag, as its strip's automation sets it in each block (AutomationPlayer::buttonMuted): the
	// same sequence leaves the track out of the chase or chases it, so a mute button change can't take effect in the
	// instrument's chase before or after the strip's mute does.
	auto buttonMuted = std::make_shared<std::atomic<bool>>(true);
	auto sequence = std::make_unique<MidiSequence>();
	sequence->chase.push_back(makeChaseTrack({control(10, 7, 100)}, {}, *sequence));
	ChaseTrack routed = makeChaseTrack({control(40, 1, 2), control(50, 7, 30)}, {}, *sequence);
	routed.buttonMuted = buttonMuted;
	sequence->chase.push_back(std::move(routed));
	auto instrument = std::make_shared<MidiSequencer>();
	instrument->setSequence(std::move(sequence));
	instrument->setChase(chaseAll());
	Player player(instrument, 16);
	player.locate(100);
	player.play(16);
	CHECK(player.heard == std::vector<Heard>{{0, Type::Controller, 0, 7, 100, {}}});

	player.heard.clear();
	buttonMuted->store(false);
	player.locate(100);
	player.play(16);
	CHECK(
		player.heard == std::vector<Heard>{{16, Type::Controller, 0, 1, 2, {}}, {16, Type::Controller, 0, 7, 30, {}}});

	SECTION("a mute lane decides instead")
	{
		// Unmuted where playback lands by the lane, which takes over from the button.
		auto withLane = std::make_unique<MidiSequence>();
		ChaseTrack laned = makeChaseTrack({control(40, 1, 2)}, {}, *withLane);
		laned.buttonMuted = buttonMuted;
		laned.muteLane = {{0, 1.0, AutomationShape::Step, 0.0, false}, {80, 0.0, AutomationShape::Step, 0.0, false}};
		withLane->chase.push_back(std::move(laned));
		instrument->setSequence(std::move(withLane));
		buttonMuted->store(true);
		player.heard.clear();
		player.locate(100);
		player.play(16);
		CHECK(player.heard == std::vector<Heard>{{32, Type::Controller, 0, 1, 2, {}}});
	}
}

TEST_CASE(
	"a track heard again after playback moved is chased where playback is, the kinds it has the latest of", "[unit]")
{
	// As an instrument chases the MIDI tracks routed to it. The track heard again has the older CC 7, the later CC 1,
	// and CC 10 alone.
	auto heardAgain = std::make_shared<std::atomic<HeardAgain>>(HeardAgain::No);
	auto sequence = std::make_unique<MidiSequence>();
	sequence->chase.push_back(makeChaseTrack({control(10, 1, 1), control(30, 7, 100)}, {}, *sequence));
	ChaseTrack track = makeChaseTrack({control(5, 7, 30), control(20, 1, 2), control(50, 10, 5)}, {}, *sequence);
	track.heardAgain = heardAgain;
	sequence->chase.push_back(std::move(track));
	auto instrument = std::make_shared<MidiSequencer>();
	instrument->setSequence(std::move(sequence));
	instrument->setChase(chaseAll());
	Player player(instrument, 16);
	const auto heardAt = [](int64_t frame)
	{ return std::vector<Heard>{{frame, Type::Controller, 0, 1, 2, {}}, {frame, Type::Controller, 0, 10, 5, {}}}; };

	SECTION("playing")
	{
		player.locate(100);
		player.play(16);
		player.heard.clear();
		heardAgain->store(HeardAgain::Quiet);
		player.play(16);
		heardAgain->store(HeardAgain::No);
		player.play(16);
		CHECK(player.heard == heardAt(16));
	}
	SECTION("stopped")
	{
		player.locate(50);
		player.stop();
		heardAgain->store(HeardAgain::Quiet);
		player.stop();
		CHECK(player.heard == heardAt(16));
	}
	SECTION("the kinds its channel sends, whichever track has the latest")
	{
		auto withKinds = std::make_unique<MidiSequence>();
		withKinds->chase.push_back(makeChaseTrack({control(10, 1, 1), control(30, 7, 100)}, {}, *withKinds));
		ChaseTrack heard = makeChaseTrack({control(5, 7, 30), control(20, 1, 2), control(50, 10, 5)}, {}, *withKinds);
		heard.heardAgain = heardAgain;
		heard.channelKinds = {7};
		withKinds->chase.push_back(std::move(heard));
		instrument->setSequence(std::move(withKinds));
		player.locate(100);
		player.play(16);
		player.heard.clear();
		heardAgain->store(HeardAgain::Quiet);
		player.play(16);
		CHECK(player.heard ==
			std::vector<Heard>{{16, Type::Controller, 0, 1, 2, {}}, {16, Type::Controller, 0, 7, 100, {}},
				{16, Type::Controller, 0, 10, 5, {}}});
	}
	SECTION("only its mute button muted it: the kinds its channel sends")
	{
		// Its strip sends its own CC 1 and CC 10, which played into the mute.
		auto withKinds = std::make_unique<MidiSequence>();
		withKinds->chase.push_back(makeChaseTrack({control(10, 1, 1), control(30, 7, 100)}, {}, *withKinds));
		ChaseTrack heard = makeChaseTrack({control(5, 7, 30), control(20, 1, 2), control(50, 10, 5)}, {}, *withKinds);
		heard.heardAgain = heardAgain;
		heard.channelKinds = {7};
		withKinds->chase.push_back(std::move(heard));
		instrument->setSequence(std::move(withKinds));
		player.locate(100);
		player.play(16);
		player.heard.clear();
		heardAgain->store(HeardAgain::Muted);
		player.play(16);
		CHECK(player.heard == std::vector<Heard>{{16, Type::Controller, 0, 7, 100, {}}});
	}
	SECTION("a cycle jump in the same block chases again at the left locator")
	{
		player.setCycle(60, 108);
		player.locate(100);
		player.play(4);
		player.heard.clear();
		heardAgain->store(HeardAgain::Quiet);
		player.play(16); // 104 to 108, then 60 to 72
		const std::vector<Heard> atTheJump = {{8, Type::Controller, 0, 1, 2, {}}, {8, Type::Controller, 0, 7, 100, {}},
			{8, Type::Controller, 0, 10, 5, {}}};
		std::vector<Heard> expected = {{4, Type::Controller, 0, 1, 2, {}}, {4, Type::Controller, 0, 10, 5, {}}};
		expected.insert(expected.end(), atTheJump.begin(), atTheJump.end());
		CHECK(player.heard == expected);
	}
	SECTION("not chasing controllers")
	{
		instrument->setChase(MidiChase());
		player.locate(100);
		player.play(16);
		heardAgain->store(HeardAgain::Quiet);
		player.play(16);
		CHECK(player.heard.empty());
	}
	SECTION("after a chase that didn't fit, everything is chased again")
	{
		fillInputBut(player, 1);
		player.locate(100);
		player.play(16); // room for CC 1 alone
		heardAgain->store(HeardAgain::Quiet);
		player.play(16);
		CHECK(ofType(player.heard, Type::Controller) ==
			std::vector<Heard>{{0, Type::Controller, 0, 1, 2, {}}, {16, Type::Controller, 0, 1, 2, {}},
				{16, Type::Controller, 0, 7, 100, {}}, {16, Type::Controller, 0, 10, 5, {}}});
	}
	SECTION("after a chase that didn't fit, a track only its mute button muted is chased in full too")
	{
		// The channel's kinds are CC 7 alone; after the incomplete chase the sequencer chases every kind again, next
		// to what the strip sends.
		auto withKinds = std::make_unique<MidiSequence>();
		withKinds->chase.push_back(makeChaseTrack({control(10, 1, 1), control(30, 7, 100)}, {}, *withKinds));
		ChaseTrack heard = makeChaseTrack({control(5, 7, 30), control(20, 1, 2), control(50, 10, 5)}, {}, *withKinds);
		heard.heardAgain = heardAgain;
		heard.channelKinds = {7};
		withKinds->chase.push_back(std::move(heard));
		instrument->setSequence(std::move(withKinds));
		fillInputBut(player, 1);
		player.locate(100);
		player.play(16); // room for CC 1 alone
		heardAgain->store(HeardAgain::Muted);
		player.play(16);
		CHECK(ofType(player.heard, Type::Controller) ==
			std::vector<Heard>{{0, Type::Controller, 0, 1, 2, {}}, {16, Type::Controller, 0, 1, 2, {}},
				{16, Type::Controller, 0, 7, 100, {}}, {16, Type::Controller, 0, 10, 5, {}}});
	}
}

TEST_CASE("a bank select chased for a track heard again brings its MIDI channel's later program after it", "[unit]")
{
	// Another track has the programs: on MIDI channel 1 alone, and on channel 0 before or after the heard track's bank
	// select at 40. A jump sends the earlier one before the bank select, which then changes nothing: it isn't sent
	// again. With a bank select's LSB (CC 32) at 60 too, a jump sends the program at 50 between the two, which changes
	// the bank to the MSB's: it is sent again between them.
	const int64_t at = GENERATE(30, 50);
	const bool lsb = GENERATE(false, true);
	CAPTURE(at, lsb);
	auto heardAgain = std::make_shared<std::atomic<HeardAgain>>(HeardAgain::No);
	auto sequence = std::make_unique<MidiSequence>();
	sequence->chase.push_back(
		makeChaseTrack({controller(5, ControllerType::Program, 2, 0, 1), controller(at, ControllerType::Program, 4, 0)},
			{}, *sequence));
	std::vector<RenderController> selects{control(40, 0, 3)};
	if (lsb)
		selects.push_back(control(60, 32, 1));
	ChaseTrack track = makeChaseTrack(selects, {}, *sequence);
	track.heardAgain = heardAgain;
	sequence->chase.push_back(std::move(track));
	auto instrument = std::make_shared<MidiSequencer>();
	instrument->setSequence(std::move(sequence));
	instrument->setChase(chaseAll());
	Player player(instrument, 16);
	player.locate(100);
	player.play(16);
	player.heard.clear();
	heardAgain->store(HeardAgain::Quiet);
	player.play(16);
	std::vector<Heard> expected{{16, Type::Controller, 0, 0, 3, {}}};
	if (at > 40)
		expected.push_back({16, Type::Program, 0, 4, 0, {}});
	if (lsb)
		expected.push_back({16, Type::Controller, 0, 32, 1, {}});
	CHECK(player.heard == expected);
}

namespace
{
	// Chases a track heard again (heard, which this sets up to be told) where another track has a program change on
	// MIDI channel 0 at program, the heard track first unless heardFirst is false, and returns what the jump into the
	// block where it is heard again chased.
	std::vector<Heard> chaseHeard(std::unique_ptr<MidiSequence> sequence, ChaseTrack heard, int64_t program,
		HeardAgain how, bool heardFirst = true)
	{
		auto heardAgain = std::make_shared<std::atomic<HeardAgain>>(HeardAgain::No);
		heard.heardAgain = heardAgain;
		ChaseTrack other = makeChaseTrack({controller(program, ControllerType::Program, 4, 0)}, {}, *sequence);
		if (heardFirst)
		{
			sequence->chase.push_back(std::move(heard));
			sequence->chase.push_back(std::move(other));
		}
		else
		{
			sequence->chase.push_back(std::move(other));
			sequence->chase.push_back(std::move(heard));
		}
		auto instrument = std::make_shared<MidiSequencer>();
		instrument->setSequence(std::move(sequence));
		instrument->setChase(chaseAll());
		Player player(instrument, 16);
		player.locate(100);
		player.play(16);
		player.heard.clear();
		heardAgain->store(how);
		player.play(16);
		return player.heard;
	}
}

TEST_CASE("a bank select's LSB chased alone for a track heard again brings a later program after it", "[unit]")
{
	const int64_t at = GENERATE(30, 50);
	CAPTURE(at);
	std::vector<Heard> expected{{16, Type::Controller, 0, 32, 1, {}}};
	if (at > 40)
		expected.push_back({16, Type::Program, 0, 4, 0, {}});
	auto sequence = std::make_unique<MidiSequence>();
	ChaseTrack heard = makeChaseTrack({control(40, 32, 1)}, {}, *sequence);
	const std::vector<Heard> chased = chaseHeard(std::move(sequence), std::move(heard), at, HeardAgain::Quiet);
	CHECK(chased == expected);
}

TEST_CASE("a program change at the position of a bank select chased for a track heard again comes after it if its "
		  "track comes after the heard one",
	"[unit]")
{
	// A jump sends the events at one position by track: a program on an earlier track before the bank select.
	const bool heardFirst = GENERATE(false, true);
	CAPTURE(heardFirst);
	std::vector<Heard> expected{{16, Type::Controller, 0, 0, 3, {}}};
	if (heardFirst)
		expected.push_back({16, Type::Program, 0, 4, 0, {}});
	auto sequence = std::make_unique<MidiSequence>();
	ChaseTrack heard = makeChaseTrack({control(40, 0, 3)}, {}, *sequence);
	const std::vector<Heard> chased =
		chaseHeard(std::move(sequence), std::move(heard), 40, HeardAgain::Quiet, heardFirst);
	CHECK(chased == expected);
}

TEST_CASE("a track that only its mute button muted, heard again, has the bank select and program of its channel's "
		  "kinds chased",
	"[unit]")
{
	// Its channel has a program in a bank: the program and both bank selects are its channel's kinds, whichever track
	// has the latest; its CC 1 isn't, which its strip sends from what its mute kept.
	const int64_t at = GENERATE(30, 50);
	CAPTURE(at);
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.program = 1;
	channel.bank = 2;
	auto sequence = std::make_unique<MidiSequence>();
	ChaseTrack heard = makeChaseTrack({control(20, 1, 5), control(40, 0, 3)}, {}, *sequence);
	heard.channelKinds = channelChaseKinds(channel);
	const std::vector<Heard> program{{16, Type::Program, 0, 4, 0, {}}};
	const std::vector<Heard> select{{16, Type::Controller, 0, 0, 3, {}}};
	std::vector<Heard> expected = at < 40 ? program : select;
	expected.push_back(at < 40 ? select.front() : program.front());
	const std::vector<Heard> chased = chaseHeard(std::move(sequence), std::move(heard), at, HeardAgain::Muted);
	CHECK(chased == expected);
}

TEST_CASE("a channel's bank select LSB is chased for a track only its mute button muted", "[unit]")
{
	// The channel has a program in a bank: both bank selects are its kinds, so the heard track's CC 32 is chased
	// whichever track has the latest.
	const int64_t at = GENERATE(30, 50);
	CAPTURE(at);
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.program = 1;
	channel.bank = 2;
	auto sequence = std::make_unique<MidiSequence>();
	ChaseTrack heard = makeChaseTrack({control(40, 32, 1)}, {}, *sequence);
	heard.channelKinds = channelChaseKinds(channel);
	std::vector<Heard> expected;
	if (at < 40)
	{
		expected.push_back({16, Type::Program, 0, 4, 0, {}});
		expected.push_back({16, Type::Controller, 0, 32, 1, {}});
	}
	else
	{
		expected.push_back({16, Type::Controller, 0, 32, 1, {}});
		expected.push_back({16, Type::Program, 0, 4, 0, {}});
	}
	const std::vector<Heard> chased = chaseHeard(std::move(sequence), std::move(heard), at, HeardAgain::Muted);
	CHECK(chased == expected);
}

TEST_CASE("a routed MIDI track heard again chases into its strip alone, in that block at its start", "[unit]")
{
	// Its own sequencer: the instrument chases it with the others, the strip learns its pedals from stripChase.
	auto heardAgain = std::make_shared<std::atomic<HeardAgain>>(HeardAgain::No);
	auto sequence = std::make_unique<MidiSequence>();
	ChaseTrack track = makeChaseTrack({control(5, 7, 30), control(20, 64, 127), control(50, 10, 5)}, {}, *sequence);
	track.heardAgain = heardAgain;
	track.channelKinds = {7};
	sequence->chase.push_back(std::move(track));
	sequence->chaseIntoStrip = true;
	auto sequencer = std::make_shared<MidiSequencer>();
	sequencer->setSequence(std::move(sequence));
	sequencer->setChase(chaseAll());
	Player player(sequencer, 16);
	const auto stripChase = [&sequencer]
	{
		std::vector<Heard> chased;
		for (const ProcessEvent& event : *sequencer->stripChase())
			chased.push_back({event.offset, event.type, event.channel, event.key, event.value, {}});
		return chased;
	};
	const std::vector<Heard> all = {{0, Type::Controller, 0, 7, 30, {}}, {0, Type::Controller, 0, 64, 127, {}},
		{0, Type::Controller, 0, 10, 5, {}}};
	const HeardAgain how = GENERATE(HeardAgain::Quiet, HeardAgain::Muted);
	CAPTURE(static_cast<int>(how));
	// Muted by its button alone, the strip sends what the mute kept: only the kinds its channel sends are chased.
	const std::vector<Heard> expected =
		how == HeardAgain::Quiet ? all : std::vector<Heard>{{0, Type::Controller, 0, 7, 30, {}}};

	SECTION("playing")
	{
		player.locate(100);
		player.play(16);
		CHECK(stripChase().size() == all.size()); // the jump's chase
		heardAgain->store(how);
		player.play(16);
		heardAgain->store(HeardAgain::No);
		CHECK(stripChase() == expected);
		player.play(16);
		CHECK(stripChase().empty());
	}
	SECTION("stopped")
	{
		player.locate(100);
		player.stop();
		player.stop();
		CHECK(stripChase().empty());
		heardAgain->store(how);
		player.stop();
		heardAgain->store(HeardAgain::No);
		CHECK(stripChase() == expected);
	}
	CHECK(ofType(player.heard, Type::Controller).empty());
}

TEST_CASE("a chase into a MIDI track's strip that doesn't fit goes on in the next block", "[unit]")
{
	// More controller kinds than a block holds: the strip's chase buffer fills in the first block, and the rest
	// follows at the start of the next one, each once.
	std::vector<RenderController> controllers;
	for (int channel = 0; channel < 16; ++channel)
		for (int number = 1; number <= 70; ++number)
		{
			if (number == 6 || number == 38)
				continue;
			RenderController event = control(10, number, 1);
			event.channel = static_cast<uint8_t>(channel);
			controllers.push_back(event);
		}
	REQUIRE(controllers.size() > graph::g_maxEventsPerBlock);
	auto sequence = std::make_unique<MidiSequence>();
	sequence->chase.push_back(makeChaseTrack(controllers, {}, *sequence));
	sequence->chaseIntoStrip = true;
	auto sequencer = std::make_shared<MidiSequencer>();
	sequencer->setSequence(std::move(sequence));
	sequencer->setChase(chaseAll());
	sequencer->prepareFor(48000.0, 16);
	graph::EventBuffer input(graph::g_maxEventsPerBlock);
	graph::EventBuffer output(graph::g_maxEventsPerBlock);
	std::array<float, 16> samples{};
	std::array<float*, 2> audio{samples.data(), samples.data()};
	int64_t position = 100;
	const auto block = [&](int64_t frames)
	{
		output.clear();
		const graph::TransportSegment segment{0, static_cast<uint32_t>(frames), position};
		graph::TransportBlock transport;
		transport.playing = true;
		transport.position = position;
		transport.segments = &segment;
		transport.segmentCount = 1;
		sequencer->process({audio.data(), 2, static_cast<uint32_t>(frames), input, output, transport});
		position += frames;
	};
	block(16);
	REQUIRE(sequencer->stripChase()->size() == graph::g_maxEventsPerBlock);
	const size_t rest = controllers.size() - graph::g_maxEventsPerBlock;
	block(16);
	REQUIRE(sequencer->stripChase()->size() == rest);
	for (const ProcessEvent& event : *sequencer->stripChase())
		CHECK(event.offset == 0);
	block(16);
	CHECK(sequencer->stripChase()->empty());
}

TEST_CASE("a chase that doesn't fit into the event buffer goes on in the next blocks, each event once", "[unit]")
{
	SECTION("room for some")
	{
		std::vector<RenderController> controllers;
		controllers.reserve(10);
		for (int number = 0; number < 10; ++number)
			controllers.push_back(control(number, number + 10, 1)); // past data entry, which isn't chased
		Player player(chasing(chaseAll(), {}, controllers), 16);
		fillInputBut(player, 4);
		player.locate(100);
		player.play(32);
		std::vector<Heard> expected;
		expected.reserve(10);
		for (int number = 0; number < 10; ++number)
			expected.push_back({number < 4 ? 0 : 16, Type::Controller, 0, number + 10, 1, {}});
		CHECK(ofType(player.heard, Type::Controller) == expected);
	}
	SECTION("more than a block holds")
	{
		// 16 channels of the 122 controllers chased (not data entry and the parameter numbers), with the input in 96
		// of the first block's events: two blocks; the note that starts at the position is chased in the third.
		std::vector<RenderController> controllers;
		for (int channel = 0; channel < 16; ++channel)
			for (int number = 0; number < 128; ++number)
			{
				if (number == 6 || number == 38 || (number >= 98 && number <= 101))
					continue;
				RenderController c = control(channel, number, 1);
				c.channel = static_cast<uint8_t>(channel);
				controllers.push_back(c);
			}
		std::sort(controllers.begin(), controllers.end(),
			[](const RenderController& a, const RenderController& b) { return a.position < b.position; });
		Player player(chasing(chaseAll(), {note(100, 1000, 60)}, controllers), 16);
		fillInputBut(player, graph::g_maxEventsPerBlock - 96);
		player.locate(100);
		player.play(48);
		CHECK(ofType(player.heard, Type::Controller).size() == controllers.size());
		CHECK(notesIn(player.heard) == std::vector<Heard>{on(32, 60)});
	}
	SECTION("while stopped")
	{
		Player player(chasing(chaseAll(), {}, {control(1, 7, 1), control(2, 10, 2)}), 16);
		player.stop();
		fillInputBut(player, 1);
		player.locate(100);
		player.stop();
		player.stop();
		CHECK(ofType(player.heard, Type::Controller) ==
			std::vector<Heard>{{16, Type::Controller, 0, 7, 1, {}}, {32, Type::Controller, 0, 10, 2, {}}});
	}
}

TEST_CASE("a routed MIDI track's controller event at the jump position wins over an older chased one", "[unit]")
{
	// As AudioEngine::attachMidi sets them up: the MIDI track's sequencer chases its controller events into its strip
	// alone (none here: MidiSequence::chaseIntoStrip isn't set), the instrument's chases the MIDI track's. The MIDI
	// track's events reach the instrument through its input.
	const uint32_t blockSize = GENERATE(1U, 64U);
	CAPTURE(blockSize);
	const std::vector<RenderController> controllers = {control(1000, 7, 100),
		controller(1000, ControllerType::Program, 1, 0), control(2000, 1, 9), control(5000, 7, 50),
		controller(5000, ControllerType::Program, 2, 0)};
	auto routedSequence = std::make_unique<MidiSequence>();
	routedSequence->controllers = controllers;
	auto routed = std::make_shared<MidiSequencer>();
	routed->setSequence(std::move(routedSequence));
	routed->setChase(chaseAll());

	auto instrumentSequence = std::make_unique<MidiSequence>();
	instrumentSequence->chase.push_back(makeChaseTrack({}, {}, *instrumentSequence));
	instrumentSequence->chase.push_back(makeChaseTrack(controllers, {}, *instrumentSequence));
	auto own = std::make_shared<MidiSequencer>();
	own->setSequence(std::move(instrumentSequence));
	own->setChase(chaseAll());
	auto recorder = std::make_shared<Recorder>();

	graph::GraphDesc desc;
	desc.nodes.push_back({graph::NodeKind::Channel, 0, ChannelFormat::None, routed});
	desc.nodes.push_back(
		{graph::NodeKind::Channel, 0, ChannelFormat::Stereo, std::make_shared<InstrumentChannel>(own, recorder)});
	desc.events.push_back({0, 1});
	const graph::CompiledGraph compiled(desc, 48000.0, blockSize);
	const graph::TransportSegment segment{0, blockSize, 5000};
	compiled.process(blockSize, {true, 5000, &segment, 1});

	std::vector<Heard> heard;
	std::copy_if(recorder->heard.begin(), recorder->heard.end(), std::back_inserter(heard),
		[](const Heard& h) { return h.frame == 0; });
	// The MIDI track's events come first, as an instrument's input does; CC 7 and the program aren't chased.
	const std::vector<Heard> expected = {
		{0, Type::Controller, 0, 7, 50, {}}, {0, Type::Program, 0, 2, 0, {}}, {0, Type::Controller, 0, 1, 9, {}}};
	CHECK(heard == expected);
}
