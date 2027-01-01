// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace gnubase::engine::graph
{
	// A MIDI event or parameter change at a sample offset within one processing block. MIDI values have the
	// resolution of MIDI 2.0 (see engine/midi/midivalues.h for MIDI 1.0).
	struct ProcessEvent
	{
		// What a Type::Controller event is: a control change, or a registered (RPN) or assignable (NRPN) controller
		// (#177, #737) as one event, which only the MIDI effects see (see parameter).
		enum class ControllerKind : uint8_t
		{
			Control,
			Registered,
			Assignable,
		};

		enum class Type : uint8_t
		{
			NoteOn,
			NoteOff,
			Controller,      // key: the controller number; value
			PitchBend,       // value: 0x80000000 is no bend
			ChannelPressure, // value
			PolyPressure,    // key: the pitch; value
			Program,         // key: the program; value: the bank, or 0xFFFFFFFF for none
			SysEx,           // data and size: the whole message, from 0xF0 to 0xF7
			Parameter,
			// A note's per-note expression (#176): key and channel are the note's, parameter the expression's id
			// (plugin::NoteExpression), parameterValue its value in that expression's unit.
			NoteExpression,
		};

		uint32_t offset = 0; // frame within the block
		Type type = Type::NoteOn;
		uint8_t channel = 0;    // MIDI channel, 0-15
		uint8_t key = 0;        // notes: the pitch; see Type for the others
		bool drumSound = false; // notes played into a track: key is a drum sound's pitch, not an I-note
		uint32_t output = 0;    // notes: 0 for the track, otherwise a stable MIDI output slot plus one
		uint16_t velocity = 0;  // notes, 0-65535
		uint32_t value = 0;     // 0-4294967295; see Type
		uint32_t parameter = 0; // parameter changes: the processor's parameter id; a registered or assignable
								// controller: its number, 0-16383 (key is 0, value its 32 bits)
		ControllerKind controllerKind = ControllerKind::Control; // controllers
		double parameterValue = 0.0;                             // parameter changes: the new value
		uint32_t ramp = 0;             // parameter changes: frames over which the value moves in a straight line from
									   // the current one to the new one, the frame at offset still having the current
									   // one; 0 jumps. Processors that don't glide take the new value at once.
		const uint8_t* data = nullptr; // SysEx; valid during the block
		uint32_t size = 0;
		// A NoteOn's MIDI 2.0 note-on attribute (#1862): the orchestral articulation profile's classification (0x10
		// to 0x1F) and its 16-bit attribute data; 0 for none. bits 15-12 subclass, 11-8 variation, 7-6 direction, 3
		// reset round robin, 2-0 string assignment.
		uint8_t attributeType = 0;
		uint16_t attributeData = 0;
		// Which MIDI send of another track the event comes from on its way to an instrument track (MidiSendTap), 0 for
		// none; and for a note-off or a pedal's release, whether it only ends what that send holds there, as its track
		// went silent or is heard again: the instrument leaves it out while anything else holds the note or the pedal
		// (InstrumentChannel::followHolds).
		uint32_t send = 0;
		bool endsSendOnly = false;
		bool keySwitch = false; // notes: a sound slot's key switch (#175), which the track's MIDI inserts leave alone
		// Played into a track by midi.inject, or into a layer by its source, not by MIDI thru: the thru filter leaves
		// it alone (MidiSequence::thruFilter).
		bool injected = false;
	};

	// Whether an event is a registered or assignable controller as one event (ProcessEvent::ControllerKind). The
	// track's sequencer plays it as its four MIDI 1.0 control changes (midi::parameterControls) when its events leave
	// it, so no other processor sees one.
	inline bool isParameterController(const ProcessEvent& event)
	{
		return event.type == ProcessEvent::Type::Controller &&
			event.controllerKind != ProcessEvent::ControllerKind::Control;
	}

	// Whether a controller is a pedal that holds notes: sustain (64), sostenuto (66) or hold 2 (69).
	constexpr bool holdsNotes(uint8_t controller)
	{
		return controller == 64 || controller == 66 || controller == 69;
	}

	// Whether an event ends notes: a note-off, or a pedal that holds notes going up (below 64 in MIDI 1.0).
	inline bool endsNotes(const ProcessEvent& event)
	{
		return event.type == ProcessEvent::Type::NoteOff ||
			(event.type == ProcessEvent::Type::Controller && holdsNotes(event.key) && event.value < 0x80000000U);
	}

	// The note an event belongs to, as MIDI channel * 128 + pitch: a note-on or note-off, poly pressure or note
	// expression. -1 for the others.
	inline int noteKey(const ProcessEvent& event)
	{
		using Type = ProcessEvent::Type;
		if (event.type != Type::NoteOn && event.type != Type::NoteOff && event.type != Type::PolyPressure &&
			event.type != Type::NoteExpression)
			return -1;
		return ((event.channel & 15) * 128) + (event.key & 127);
	}

	// The events of one block from one or more sources, sorted by offset. Each source's events keep their order, so a
	// note of no length or a note-on followed by pressure on it arrives as sent. At one offset a source's events go
	// before the earlier sources' events that rank after them: note-offs first, then the other events, then note-ons,
	// so a note that starts where a note of the same pitch from another source ends still sounds. Memory is allocated
	// in the constructor only, so adding, merging, reading and clearing are real-time safe.
	class EventBuffer
	{
	public:
		explicit EventBuffer(size_t capacity = 0) : m_events(capacity) {}

		// Inserts an event of the current source by its offset, after the source's previous event unless that one
		// comes later. Returns false and drops the event if the buffer is full.
		bool add(const ProcessEvent& event) noexcept
		{
			if (m_size == m_events.size())
				return false;
			insert(event);
			return true;
		}

		// The events added from now on come from another source.
		void nextSource() noexcept { m_after = 0; }

		// Adds an event that ends notes (endsNotes: a note-off or a pedal's release) as add does; in a full buffer it
		// takes the place of the last event that doesn't end notes, so that no note hangs. Returns false and drops it
		// only if all the buffer's events end notes.
		bool addEnd(const ProcessEvent& event) noexcept
		{
			if (m_size == m_events.size() && !dropLastNotEnd())
				return false;
			insert(event);
			return true;
		}

		// Adds the events of another source. In a full buffer an event that ends notes takes the place of the last
		// one that doesn't, so that no note hangs; other events are dropped.
		void merge(const EventBuffer& source) noexcept
		{
			nextSource();
			for (const ProcessEvent& event : source)
				if (endsNotes(event))
					addEnd(event);
				else
					add(event);
		}

		// Removes the events that remove returns true for, keeping the order of the others. The events added next come
		// from another source.
		template <typename Predicate> void removeIf(Predicate remove) noexcept
		{
			size_t kept = 0;
			for (size_t i = 0; i < m_size; ++i)
				if (!remove(m_events[i]))
					m_events[kept++] = m_events[i];
			m_size = kept;
			m_after = 0;
		}

		// Replaces each event that expand turns into events with them, in place: expand(event, made) writes up to
		// made.size() events to made and returns how many, 0 for an event that stays. Events that don't fit in the
		// buffer are dropped. The events added next come from another source.
		template <typename Expand> void expand(Expand expand) noexcept
		{
			std::array<ProcessEvent, 4> made;
			for (size_t i = 0; i < m_size; ++i)
			{
				size_t count = std::min(expand(m_events[i], made), made.size());
				if (count == 0)
					continue;
				count = std::min(count, m_events.size() - m_size + 1);
				for (size_t j = m_size; j > i + 1; --j)
					m_events[j + count - 2] = m_events[j - 1];
				for (size_t j = 0; j < count; ++j)
					m_events[i + j] = made[j];
				m_size += count - 1;
				i += count - 1;
			}
			m_after = 0;
		}

		void clear() noexcept
		{
			m_size = 0;
			m_after = 0;
		}

		// Sets the MIDI send that all the events come from (ProcessEvent::send). heardAgain: its track is heard again
		// at the block's start, where the pedals chased as up end only what the send holds (endsSendOnly).
		void comesFrom(uint32_t send, bool heardAgain) noexcept
		{
			for (size_t i = 0; i < m_size; ++i)
			{
				ProcessEvent& event = m_events[i];
				event.send = send;
				if (heardAgain && event.offset == 0 && event.type == ProcessEvent::Type::Controller && endsNotes(event))
					event.endsSendOnly = true;
			}
		}

		// Moves all the events later by frames.
		void delay(uint32_t frames) noexcept
		{
			for (size_t i = 0; i < m_size; ++i)
				m_events[i].offset += frames;
		}

		size_t size() const { return m_size; }
		bool empty() const { return m_size == 0; }
		size_t capacity() const { return m_events.size(); }

		const ProcessEvent& operator[](size_t index) const { return m_events[index]; }
		const ProcessEvent* begin() const { return m_events.data(); }
		const ProcessEvent* end() const { return m_events.data() + m_size; }

	private:
		// Before the first event at the offset that ranks after it, but not before the source's previous event.
		void insert(const ProcessEvent& event) noexcept
		{
			size_t i = m_after > 0 && m_events[m_after - 1].offset <= event.offset ? m_after : 0;
			const int rank = rankOf(event.type);
			while (i < m_size && !comesAfter(m_events[i], event.offset, rank))
				++i;
			for (size_t j = m_size; j > i; --j)
				m_events[j] = m_events[j - 1];
			m_events[i] = event;
			++m_size;
			m_after = i + 1;
		}

		bool dropLastNotEnd() noexcept
		{
			for (size_t i = m_size; i > 0; --i)
			{
				if (endsNotes(m_events[i - 1]))
					continue;
				for (size_t j = i; j < m_size; ++j)
					m_events[j - 1] = m_events[j];
				--m_size;
				if (i <= m_after)
					--m_after;
				return true;
			}
			return false;
		}

		static int rankOf(ProcessEvent::Type type) noexcept
		{
			if (type == ProcessEvent::Type::NoteOff)
				return 0;
			return type == ProcessEvent::Type::NoteOn ? 2 : 1;
		}

		static bool comesAfter(const ProcessEvent& existing, uint32_t offset, int rank) noexcept
		{
			return existing.offset > offset || (existing.offset == offset && rankOf(existing.type) > rank);
		}

		std::vector<ProcessEvent> m_events; // sized to the capacity; the first m_size are in use
		size_t m_size = 0;
		size_t m_after = 0; // the current source's next event goes after this many, or 0
	};

	// The bytes of system exclusive messages on their way from one thread to another (#2829): a ring in which each
	// message's bytes are contiguous. The writer passes the pointer that write returns, and written() after it, on
	// with the event, through a queue that publishes them; the reader releases the bytes up to there when it is done
	// with them. Memory is allocated in the constructor only.
	class SysexRing
	{
	public:
		// Holds capacity bytes, of messages of at most maxMessage bytes.
		SysexRing(size_t capacity, size_t maxMessage)
			: m_bytes(capacity + maxMessage), m_capacity(capacity), m_maxMessage(maxMessage)
		{
		}

		// Writer: copies a message in. Returns its bytes there, or nullptr, copying nothing, if it is longer than
		// maxMessage or the ring has no room for it.
		const uint8_t* write(const uint8_t* data, size_t size) noexcept
		{
			// The acquire makes the reader's last look at the bytes happen before they are overwritten.
			const uint64_t used = m_written - m_released.load(std::memory_order_acquire);
			if (size > m_maxMessage || size > m_capacity - used)
				return nullptr;
			// A message that starts before the ring's end runs on past it, into the maxMessage bytes there, and the
			// bytes it would have wrapped around to stay unused. So whether a message fits doesn't depend on where
			// the ring stands, and two messages never meet there: the ring never holds two that cross its end.
			uint8_t* const to = m_bytes.data() + (m_written % m_capacity);
			if (size > 0)
				std::memcpy(to, data, size);
			m_written += size;
			return to;
		}

		// Writer: the bytes written so far, which is where the last message ends.
		uint64_t written() const noexcept { return m_written; }

		// Reader: is done with all bytes before end, a value of written().
		void release(uint64_t end) noexcept { m_released.store(end, std::memory_order_release); }

	private:
		std::vector<uint8_t> m_bytes;
		size_t m_capacity;
		size_t m_maxMessage;
		uint64_t m_written = 0; // the writer's
		std::atomic<uint64_t> m_released{0};
	};
}
