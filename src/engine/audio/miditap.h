// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/sequencer.h"
#include "engine/document/document.h"
#include "engine/graph/events.h"
#include "platform/audio/device.h"
#include "platform/rt/spscqueue.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	struct PortInputs; // engine/audio/midiports.h

	// MIDI for tests and remote control, at frame positions on the audio device: messages injected into MIDI and
	// instrument tracks (midi.inject), which play them as if they came from their MIDI input, and what instruments
	// played (midi.capture). The command thread injects and takes; the audio thread delivers and captures.
	class MidiTap
	{
	public:
		// A MIDI 1.0 channel message for a track's channel (injected) or from an instrument's channel (captured).
		struct Message
		{
			ObjectId channel = 0;
			uint64_t position = 0;
			audio::MidiMessage message; // its offset is ignored
			bool drumSound = false;     // injected notes: the key is a drum sound's pitch (midi.inject drumSounds)
			bool direct = false;        // injected: straight to the instrument as it is (midi.inject direct)
			uint64_t mpe = 0;           // injected: the MPE setup they play through (midi::MpeSetup::pack), 0 for none
			uint8_t attributeType = 0;  // injected: a note-on's MIDI 2.0 note-on attribute (#1862), 0 for none
			uint16_t attributeData = 0; // the attribute's 16-bit data
		};

		using Sequencers = std::vector<std::pair<ObjectId, std::shared_ptr<MidiSequencer>>>;      // by channel id
		using Instruments = std::vector<std::pair<ObjectId, std::shared_ptr<InstrumentChannel>>>; // by channel id
		// What each instrument played in the block, with the buffer where those events are: its own for a track
		// that runs in the device's block, or the one its prefetched chain carries with its audio (#3209).
		using Played = std::vector<std::pair<ObjectId, const graph::EventBuffer*>>;

		// Messages that can wait for the audio thread, and captured messages kept between two takes.
		static constexpr size_t g_size = 4096;

		MidiTap();

		// Command thread: all of the messages, or none and false if they don't all fit beside those that wait for the
		// audio thread already.
		bool inject(const std::vector<Message>& messages);

		// Command thread: what instruments played since the last call, oldest first, and how many messages didn't
		// fit.
		std::vector<Message> take(size_t& dropped);

		// While no audio thread runs: drops the injected messages that wait, e.g. for a device that starts again at
		// position 0.
		void clear();

		// Audio thread, before the graph processes the block at position: gives each sequencer the injected messages
		// for it, at their offsets, in its queue; messages for positions that have passed play at the block's start,
		// those for channels that are gone are dropped, those with an MPE setup go through it
		// (MidiSequencer::injectMpe). A sequencer whose queue is full gets the rest in the next block. blockPosition
		// is the project position of the block, which the sequencer's queue carries with its input.
		void deliver(uint64_t position, uint32_t frames, int64_t blockPosition, const Sequencers& sequencers) noexcept;

		// Audio thread, after deliver: the block's channel messages from all MIDI inputs go to each sequencer that
		// thru marks (MIDI thru, docs/features/midi-recording.md), after what was injected, in its queue.
		static void thru(const audio::MidiBuffer& input, const Sequencers& sequencers, const std::vector<uint8_t>& thru,
			int64_t blockPosition) noexcept;
		// The same for input that is events already: the MIDI inputs' (MidiPorts::take), whose MPE input is per-note
		// expression. A sequencer that thru marks 2 + n plays the single port ports.events[n] instead (#641).
		static void thru(const graph::EventBuffer& input, const PortInputs& ports, const Sequencers& sequencers,
			const std::vector<uint8_t>& thru, int64_t blockPosition) noexcept;

		// A MIDI channel message with bytes as an event, a MIDI 2.0 one at its full resolution; a MIDI 1.0 note-on of
		// velocity 0 is a note-off of velocity 64.
		static graph::ProcessEvent toEvent(const audio::MidiMessage& message, uint32_t offset) noexcept;
		// A MIDI 2.0 message without bytes, a per-note controller or pitch bend, as its note's expression
		// (plugin::perNoteExpression). False for a controller that no note expression has.
		static bool toExpression(const audio::MidiMessage& message, graph::ProcessEvent& event) noexcept;
		// An event as MIDI 1.0 messages, how many there are: none for SysEx and parameter changes, three for a
		// program change with a bank (bank select MSB and LSB, then the program change), one for the others.
		static size_t toMidi1(const graph::ProcessEvent& event, std::array<audio::MidiMessage, 3>& out) noexcept;
		// An event as the MIDI 2.0 packet for the MidiMessage::packet of its last MIDI 1.0 message, a note's tuning,
		// pressure and brightness per note instead of for its channel, a program change with its bank; zeros for an
		// event without MIDI 1.0 messages.
		static std::array<uint32_t, 2> toPacket(const graph::ProcessEvent& event) noexcept;

		// Audio thread, after the graph processed the block at position: keeps what each instrument got.
		void capture(uint64_t position, const Played& instruments) noexcept;

	private:
		rt::SpscQueue<Message> m_injected{g_size};
		std::vector<Message> m_waiting; // audio thread: injected messages for later blocks, in the order they came
		size_t m_waitingCount = 0;
		rt::SpscQueue<Message> m_captured{g_size};
		std::atomic<size_t> m_dropped{0};
	};
}
