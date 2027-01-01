// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/processor.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace gnubase::engine
{
	// Finds where playback jumps, block by block: a start, a locate or a cycle jump while playing, and a locate while
	// stopped. A stop where playback ended isn't one. The sequencer (MidiSequencer), a channel's automation
	// (AutomationPlayer) and a MIDI track's mute (ChannelStrip) each follow the transport with one, so they find the
	// same jumps. Real-time safe.
	class TransportJumps
	{
	public:
		// A block while stopped: whether the cursor moved since the last block, i.e. a locate while stopped or since
		// playback stopped. Before any block, where the cursor was isn't known: that counts as a move if unknownMoves.
		bool stopped(int64_t position, bool unknownMoves = false) noexcept
		{
			if (m_playing)
			{
				m_cursor = m_next; // where playback stopped
				m_known = true;
			}
			m_playing = false;
			const bool moved = m_known ? position != m_cursor : unknownMoves;
			m_cursor = position;
			m_known = true;
			return moved;
		}

		// A segment of a playing block, the block's in order: whether playback jumped to its start rather than going
		// on from the last one. The first segment after a stop always does.
		bool plays(const graph::TransportSegment& segment) noexcept
		{
			const bool jumped = !m_playing || segment.position != m_next;
			m_playing = true;
			m_next = segment.position + segment.frames;
			return jumped;
		}

		// Whether the last block played, so that a stopped block now is a stop.
		bool playing() const noexcept { return m_playing; }

	private:
		bool m_playing = false;
		int64_t m_next = 0;   // while playing, where playback goes on without a jump
		bool m_known = false; // whether m_cursor is known
		int64_t m_cursor = 0; // while stopped, the cursor of the last block
	};

	// The controls that a jump or a stop puts back to rest (reference manual pp. 352, 1610): the pedals that hold
	// notes (graph::holdsNotes: sustain, sostenuto, hold 2), modulation (CC 1) and pitch bend. One bit per MIDI
	// channel for each: set while the control is away from rest.
	using ControlBits = std::array<uint16_t, 5>;

	// The control's index in ControlBits, or -1 for an event of another kind.
	inline int controlIndex(const graph::ProcessEvent& event) noexcept
	{
		if (event.type == graph::ProcessEvent::Type::PitchBend)
			return 4;
		if (event.type != graph::ProcessEvent::Type::Controller || graph::isParameterController(event))
			return -1;
		switch (event.key)
		{
		case 64:
			return 0;
		case 66:
			return 1;
		case 69:
			return 2;
		case 1:
			return 3;
		default:
			return -1;
		}
	}

	// The control at rest: a pedal up, modulation 0, no pitch bend.
	inline graph::ProcessEvent controlAtRest(size_t index, uint8_t channel, uint32_t offset) noexcept
	{
		constexpr std::array<uint8_t, 4> controllers = {64, 66, 69, 1};
		graph::ProcessEvent event;
		event.offset = offset;
		event.channel = channel;
		if (index < controllers.size())
		{
			event.type = graph::ProcessEvent::Type::Controller;
			event.key = controllers.at(index);
			event.value = 0;
		}
		else
		{
			event.type = graph::ProcessEvent::Type::PitchBend;
			event.value = 0x80000000U;
		}
		return event;
	}

	// Whether an event sets every control of its MIDI channel to rest: Reset All Controllers.
	inline bool resetsControls(const graph::ProcessEvent& event) noexcept
	{
		return event.type == graph::ProcessEvent::Type::Controller && !graph::isParameterController(event) &&
			event.key == 121;
	}

	// Follows where an event leaves the controls.
	inline void followControl(ControlBits& away, const graph::ProcessEvent& event) noexcept
	{
		const auto bit = static_cast<uint16_t>(1U << (event.channel & 15U));
		if (resetsControls(event))
			for (uint16_t& bits : away)
				bits = static_cast<uint16_t>(bits & ~bit);
		const int index = controlIndex(event);
		if (index < 0)
			return;
		uint16_t& bits = away.at(static_cast<size_t>(index));
		const bool rests = event.value == controlAtRest(static_cast<size_t>(index), 0, 0).value;
		bits = static_cast<uint16_t>(rests ? bits & ~bit : bits | bit);
	}

	// The controls that a track's MIDI input holds away from rest, which its player still holds: a jump leaves them.
	// Written by the track's sequencer and strip, read where its events arrive, maybe on another audio thread.
	// Real-time safe.
	class LiveControls
	{
	public:
		void follow(const graph::ProcessEvent& event) noexcept
		{
			ControlBits bits = held();
			followControl(bits, event);
			for (size_t i = 0; i < bits.size(); ++i)
				m_bits.at(i).store(bits.at(i), std::memory_order_relaxed);
		}

		void clear() noexcept
		{
			for (std::atomic<uint16_t>& bits : m_bits)
				bits.store(0, std::memory_order_relaxed);
		}

		ControlBits held() const noexcept
		{
			ControlBits bits{};
			for (size_t i = 0; i < bits.size(); ++i)
				bits.at(i) = m_bits.at(i).load(std::memory_order_relaxed);
			return bits;
		}

		// Whether the track's strip drops what its input plays: muted, soloed out or disabled.
		void setSilent(bool silent) noexcept { m_silent.store(silent, std::memory_order_relaxed); }

		// Adds them to bits; throughStrip: where the events come through the track's strip, none while it is silent.
		void addTo(ControlBits& bits, bool throughStrip) const noexcept
		{
			if (throughStrip && m_silent.load(std::memory_order_relaxed))
				return;
			const ControlBits own = held();
			for (size_t i = 0; i < bits.size(); ++i)
				bits.at(i) = static_cast<uint16_t>(bits.at(i) | own.at(i));
		}

	private:
		std::array<std::atomic<uint16_t>, std::tuple_size_v<ControlBits>> m_bits{};
		std::atomic<bool> m_silent{false};
	};

	// Where MIDI events arrive, at an instrument or a MIDI output port: finds the controls that playback left away
	// from rest where it jumps or stops, unless an event sets them there (the jump's chase, a part's or an automation
	// lane's), so that no pedal or bend stays stuck. Real-time safe.
	class ControlReset
	{
	public:
		// One block's events, all that arrive, sorted by offset. live: the controls that MIDI input holds
		// (LiveControls), which stay. keep: Never Reset Chased Controllers. Then resets() has the events that put
		// the others back to rest, at the offsets of the jumps.
		void follow(const graph::EventBuffer& events, const graph::TransportBlock& transport, const ControlBits& live,
			bool keep) noexcept
		{
			m_resets.clear();
			size_t next = 0;
			const auto reset = [this, &events, &live, &next](uint32_t offset, const ControlBits& wanted) noexcept
			{
				for (; next < events.size() && events[next].offset < offset; ++next)
					followControl(m_away, events[next]);
				ControlBits set{}; // by an event at the offset
				for (size_t i = next; i < events.size() && events[i].offset == offset; ++i)
				{
					const auto bit = static_cast<uint16_t>(1U << (events[i].channel & 15U));
					const int index = controlIndex(events[i]);
					for (size_t control = 0; control < set.size(); ++control)
						if (static_cast<int>(control) == index || resetsControls(events[i]))
							set.at(control) = static_cast<uint16_t>(set.at(control) | bit);
				}
				for (size_t control = 0; control < m_away.size(); ++control)
				{
					const auto due = static_cast<uint16_t>(
						m_away.at(control) & wanted.at(control) & ~set.at(control) & ~live.at(control));
					for (uint8_t channel = 0; channel < 16; ++channel)
						if ((due & (1U << channel)) != 0)
							add(controlAtRest(control, channel, offset));
				}
			};
			// What didn't fit in the block before.
			reset(0, std::exchange(m_late, {}));
			ControlBits all;
			all.fill(0xFFFF);
			if (!transport.playing)
			{
				const bool stops = m_jumps.playing();
				const bool located = m_jumps.stopped(transport.position);
				if ((stops || located) && !keep)
					reset(0, all);
			}
			else
			{
				for (size_t s = 0; s < transport.segmentCount; ++s)
					if (m_jumps.plays(transport.segments[s]) && !keep)
						reset(transport.segments[s].offset, all);
			}
			for (; next < events.size(); ++next)
				followControl(m_away, events[next]);
		}

		const graph::EventBuffer& resets() const noexcept { return m_resets; }

		// Adds the resets to the block's events, each for the output index the events are routed by; those that don't
		// fit come in the next block.
		void addTo(graph::EventBuffer& events, uint32_t output = 0) noexcept
		{
			events.nextSource();
			for (graph::ProcessEvent event : m_resets)
			{
				event.output = output;
				if (!(graph::endsNotes(event) ? events.addEnd(event) : events.add(event)))
					comesLate(event);
			}
		}

		// What plays here goes to other channels from now on: resets() has the events that put all of them to rest at
		// the block's start.
		void rest() noexcept
		{
			m_resets.clear();
			for (size_t control = 0; control < m_away.size(); ++control)
				for (uint8_t channel = 0; channel < 16; ++channel)
					if ((m_away.at(control) & (1U << channel)) != 0)
						m_resets.add(controlAtRest(control, channel, 0)); // has room for every control
			clear();
		}

		// After a MIDI reset, which put them all to rest.
		void clear() noexcept
		{
			m_away = {};
			m_late = {};
		}

	private:
		void add(const graph::ProcessEvent& event) noexcept
		{
			if (m_resets.add(event))
				followControl(m_away, event);
			else
				comesLate(event);
		}

		void comesLate(const graph::ProcessEvent& event) noexcept
		{
			const auto bit = static_cast<uint16_t>(1U << (event.channel & 15U));
			const auto index = static_cast<size_t>(controlIndex(event));
			m_away.at(index) = static_cast<uint16_t>(m_away.at(index) | bit);
			m_late.at(index) = static_cast<uint16_t>(m_late.at(index) | bit);
		}

		TransportJumps m_jumps;
		ControlBits m_away{};
		ControlBits m_late{};
		graph::EventBuffer m_resets{size_t{16} * std::tuple_size_v<ControlBits>}; // every control once
	};
}
