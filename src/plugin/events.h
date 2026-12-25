// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

// Events of the GNUbase plugin API (docs/plugin-api.md, "Events and notes"). An event is a fixed-size record without
// pointers, so the plugin IPC (#62) copies it into shared memory as it is, between 32- and 64-bit processes alike.
namespace gnubase::plugin
{
	enum class EventType : uint8_t
	{
		NoteOn,            // value: velocity 0-1
		NoteOff,           // value: release velocity 0-1
		NoteChoke,         // stop the matching voices at once, without a release
		NoteEnd,           // output only: a voice has ended, so the host can free what it holds for the note
		NoteExpression,    // expression: an expression id (NoteExpression or the plugin's own); value: its value
		ParamValue,        // param: the parameter; value: the new plain value. A note match makes it per voice.
		ParamMod,          // param: the parameter; value: the modulation amount, added to the value without changing it
		ParamGestureBegin, // output only: the user grabbed the parameter in the plugin's editor
		ParamGestureEnd,   // output only: the user let it go
		Midi,              // data[0]: up to three MIDI 1.0 bytes, the status byte in the lowest byte
		Midi2,             // data[0..3]: one MIDI 2.0 universal MIDI packet of up to four words
		Sysex,             // data[0]: the offset of the message in the list's bytes, data[1]: its size
	};

	// The namespace of an event's type. The core namespace holds EventType; other namespaces belong to the extensions
	// that define events of their own (articulations, #175, and GNUbase's other extensions, #154), each with a fixed
	// id defined next to its extension. A receiver ignores events of a namespace it doesn't know, and the IPC passes
	// them on as they are, so a new namespace never changes the layout of Event.
	inline constexpr uint16_t g_coreEventSpace = 0;

	// The smallest sub-block, in frames, of parameter automation: adapters of formats without sample-accurate
	// parameter changes split blocks at parameter changes but never make a sub-block shorter, and the engine samples
	// automation curves for plugin parameters at this interval. A constant, not a setting, so that rendering is
	// bit-identical for any number of threads.
	inline constexpr uint32_t g_minParameterSubBlock = 32;

	// Per-note expression kinds (#176, #2207). The first seven are the common set of the plugin formats that have
	// them: their ids are those of NoteExpression events; VST3 uses the same numbers for the first six.
	enum class NoteExpression : uint8_t
	{
		Volume = 0,     // linear gain, 0-4
		Pan = 1,        // 0 left, 0.5 center, 1 right
		Tuning = 2,     // semitones, -120 to 120
		Vibrato = 3,    // 0-1
		Expression = 4, // 0-1
		Brightness = 5, // 0-1
		Pressure = 6,   // 0-1
		// MIDI expression kinds stored with engine notes (#2207). The engine plays these as MIDI messages, never
		// as plugin NoteExpression events. The first seven ids above keep their common-expression meaning.
		MidiPitchBend = 7,    // 0-1, 0.5 centered
		MidiAftertouch = 8,   // 0-1
		MidiPolyPressure = 9, // 0-1, on the note's played key
		MidiControlFirst = 10,
		MidiControlLast = MidiControlFirst + 127,
	};

	// The numeric id of an expression kind.
	constexpr uint32_t expressionId(NoteExpression expression)
	{
		return static_cast<uint32_t>(expression);
	}

	// Expression ids from here on are a plugin's own expressions, such as VST3's custom note expressions, which the
	// plugin describes with their names and ranges (#176).
	inline constexpr uint32_t g_firstPluginExpression = 0x10000;

	// A note, expression, parameter change or MIDI message at a frame offset within one block. Notes are matched by
	// note id, port, channel and key, where -1 is a wildcard, as in CLAP.
	struct alignas(8) Event
	{
		enum Flags : uint8_t
		{
			Live = 1,       // played live, not from the timeline
			DontRecord = 2, // an output the host keeps in its value mirror but must not record as automation
			// Notes: the key is a drum sound's pitch, not an I-note (graph::ProcessEvent::drumSound). GNUbase's
			// built-in MIDI effects keep it on the notes they play for such a note; other plugins ignore it.
			DrumSound = 4,
		};

		uint32_t offset = 0;                // frame within the block
		uint16_t space = g_coreEventSpace;  // the namespace of type
		EventType type = EventType::NoteOn; // in the core namespace; other namespaces cast their own types
		uint8_t reserved0 = 0;
		uint16_t flags = 0;
		int16_t port = -1; // note port index
		int32_t noteId = -1;
		int16_t channel = -1;
		int16_t key = -1;
		uint32_t param = 0;
		double value = 0.0;
		uint32_t expression = 0; // NoteExpression events: an expression id, see expressionId()
		uint32_t output = 0;     // internal MIDI effect routing; built-in effects preserve the note's output index
		uint32_t data[4] = {};
	};

	static_assert(std::is_trivially_copyable_v<Event> && std::is_standard_layout_v<Event>);
	static_assert(sizeof(Event) == 56 && offsetof(Event, space) == 4 && offsetof(Event, noteId) == 12 &&
			offsetof(Event, value) == 24 && offsetof(Event, expression) == 32 && offsetof(Event, data) == 40,
		"Event has the same layout in every process");

	// A NoteOn event's MIDI 2.0 note-on attribute (#1862), the orchestral articulation profile's classification and
	// 16-bit attribute data; type 0 is none. It is held in data[0]: bits 16 to 23 the type, bits 0 to 15 the data.
	inline uint32_t packNoteAttribute(uint8_t type, uint16_t data) noexcept
	{
		return (static_cast<uint32_t>(type) << 16U) | data;
	}

	inline uint8_t noteAttributeType(const Event& event) noexcept
	{
		return static_cast<uint8_t>((event.data[0] >> 16U) & 0xFFU);
	}

	inline uint16_t noteAttributeData(const Event& event) noexcept
	{
		return static_cast<uint16_t>(event.data[0] & 0xFFFFU);
	}

	// Semitones of MIDI 2.0's per-note pitch bend each way: MPE's default for member channels.
	inline constexpr uint32_t g_perNoteBendRange = 48;

	// What a MIDI 2.0 channel voice packet (UMP type 4) sets of its note's expression: a per-note pitch bend the
	// tuning, over g_perNoteBendRange, a registered per-note controller 7, 10, 11, 74 or 77 the common expression of
	// that MIDI controller. False for every other packet, also poly pressure, which is a message of its own in every
	// format. Real-time safe.
	inline bool perNoteExpression(uint32_t word0, uint32_t word1, NoteExpression& kind, double& value) noexcept
	{
		if ((word0 >> 28U) != 0x4U)
			return false;
		const uint32_t status = (word0 >> 16U) & 0xF0U;
		value = word1 / 4294967295.0;
		if (status == 0x60U) // centered at 0x80000000
		{
			kind = NoteExpression::Tuning;
			value = ((word1 / 2147483648.0) - 1.0) * g_perNoteBendRange;
			return true;
		}
		if (status != 0x00U)
			return false;
		switch (word0 & 0xFFU)
		{
		case 7: // MIDI's volume is the square root of a gain
			kind = NoteExpression::Volume;
			value *= value;
			return true;
		case 10:
			kind = NoteExpression::Pan;
			return true;
		case 11:
			kind = NoteExpression::Expression;
			return true;
		case 74:
			kind = NoteExpression::Brightness;
			return true;
		case 77:
			kind = NoteExpression::Vibrato;
			return true;
		default:
			return false;
		}
	}

	// Events that end something: a note, or the user's drag of a parameter. Losing one leaves a note hanging or touch
	// automation recording, so event lists keep room for them.
	constexpr bool endsSomething(const Event& event)
	{
		if (event.space != g_coreEventSpace)
			return false;
		switch (event.type)
		{
		case EventType::NoteOff:
		case EventType::NoteChoke:
		case EventType::NoteEnd:
		case EventType::ParamGestureEnd:
			return true;
		default:
			return false;
		}
	}

	// The events of one block in order of their offsets, plus the bytes of their system exclusive messages. Memory is
	// allocated in the constructor only, so pushing, reading and clearing are real-time safe.
	//
	// The last endReserve() places only take events that end something (endsSomething()), so a list that fills up
	// still takes the note offs and gesture ends of what it already holds. Every event a list refuses is counted
	// (dropped()), so whoever fills a list can report the loss instead of losing events silently.
	class EventList
	{
	public:
		// Keeps an eighth of the capacity for ends.
		explicit EventList(size_t capacity = 0, size_t byteCapacity = 0)
			: EventList(capacity, byteCapacity, capacity / 8)
		{
		}

		EventList(size_t capacity, size_t byteCapacity, size_t endReserve)
			: m_events(capacity), m_bytes(byteCapacity), m_endReserve(endReserve < capacity ? endReserve : capacity)
		{
		}

		// Appends the event. Returns false, drops the event and counts it if the list is full, if only the places for
		// ends are left and the event doesn't end something, or if the event is earlier than the last one: whoever
		// fills a list fills it in order.
		bool push(const Event& event) noexcept
		{
			const size_t limit = endsSomething(event) ? m_events.size() : m_events.size() - m_endReserve;
			if (m_size >= limit || (m_size > 0 && event.offset < m_events[m_size - 1].offset))
			{
				++m_dropped;
				return false;
			}
			m_events[m_size++] = event;
			return true;
		}

		// Appends a system exclusive message (F0 to F7) at the offset, copying its bytes.
		bool pushSysex(uint32_t offset, int16_t port, const uint8_t* bytes, uint32_t size) noexcept
		{
			if (m_byteCount + size > m_bytes.size())
			{
				++m_dropped;
				return false;
			}
			Event event;
			event.offset = offset;
			event.type = EventType::Sysex;
			event.port = port;
			event.data[0] = static_cast<uint32_t>(m_byteCount);
			event.data[1] = size;
			if (!push(event))
				return false;
			if (size > 0)
				std::memcpy(m_bytes.data() + m_byteCount, bytes, size);
			m_byteCount += size;
			return true;
		}

		// The bytes of a Sysex event of this list.
		const uint8_t* bytes(const Event& event) const { return m_bytes.data() + event.data[0]; }

		void clear() noexcept
		{
			m_size = 0;
			m_byteCount = 0;
			m_dropped = 0;
		}

		size_t size() const { return m_size; }
		bool empty() const { return m_size == 0; }
		size_t capacity() const { return m_events.size(); }
		size_t endReserve() const { return m_endReserve; }
		// The events push() and pushSysex() refused since the list was cleared.
		size_t dropped() const { return m_dropped; }

		const Event& operator[](size_t index) const { return m_events[index]; }
		const Event* begin() const { return m_events.data(); }
		const Event* end() const { return m_events.data() + m_size; }

	private:
		std::vector<Event> m_events; // sized to the capacity; the first m_size are in use
		std::vector<uint8_t> m_bytes;
		size_t m_endReserve = 0;
		size_t m_size = 0;
		size_t m_byteCount = 0;
		size_t m_dropped = 0;
	};
}
