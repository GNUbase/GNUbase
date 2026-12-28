// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"
#include "engine/schema.h"
#include "plugin/events.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gnubase::engine::midi
{
	// How a MIDI output port sends MPE (#1516, docs/features/note-expression.md): its entry's mpeOutput in the user
	// setting midi.portSettings, which midi.setPort changes and midi.ports lists.
	struct MpeOutputSetup
	{
		// Off: every event plays on its own MIDI channel. Lower zone: manager channel 1, the notes on channels 2 and
		// up. Upper zone: manager channel 16, the notes on channels 15 and down. Both: what plays on one of the upper
		// zone's channels, 16 or a member channel, plays in the upper zone, all else in the lower one.
		enum class Mode : uint8_t
		{
			Off,
			Lower,
			Upper,
			Both,
		};

		Mode mode = Mode::Off;
		int channels = 15;     // the zone's member channels, 1-15; with both the lower zone's
		int upperChannels = 7; // with both the upper zone's, 1-13; together they have at most 14
		int pitchRange = 48;   // of the member channels' pitch bend, in semitones, 1-96

		// From an mpeOutput value as midi.setPort and midi.portSettings have it, clamped; what it lacks has its
		// default.
		static MpeOutputSetup fromJson(const Json& json);
		Json toJson() const;
		// In 32 bits, for the audio thread, and back.
		uint32_t pack() const noexcept;
		static MpeOutputSetup unpack(uint32_t packed) noexcept;
		// The channel, 0-15, on which a channel's control changes and pitch bend arrive at the port: its zone's manager
		// channel, or itself when off.
		uint8_t controlChannel(uint8_t channel) const noexcept
		{
			if (mode == Mode::Off)
				return channel;
			return mode == Mode::Upper || (mode == Mode::Both && channel >= 15 - upperChannels) ? g_upperManager : 0;
		}
		// How many member channels the zone with this manager channel has, 0 if there is no such zone.
		int membersOf(uint8_t manager) const noexcept
		{
			if (manager == g_upperManager && mode == Mode::Both)
				return upperChannels;
			const Mode only = manager == g_upperManager ? Mode::Upper : Mode::Lower;
			return mode == only || mode == Mode::Both ? channels : 0;
		}
		// Its member channels, 0-15, from the one next to the manager channel on.
		static uint8_t memberChannel(uint8_t manager, int index) noexcept
		{
			return static_cast<uint8_t>(manager == g_upperManager ? 14 - index : 1 + index);
		}

		static constexpr uint8_t g_upperManager = 15; // the lower zone's is 0
	};

	// midi.setPort's mpeOutput parameter.
	Json mpeOutputSchema();

	// One output port's MPE zone (M1-100-UM, version 1.1): everything that plays to the port plays in it, whatever MIDI
	// channel it is on. With both zones the MIDI channel chooses the zone (MpeOutputSetup::controlChannel), and each
	// has its own channels.
	//
	// - Each sounding note gets a member channel to itself, where its tuning, pressure and brightness are pitch bend,
	//   channel pressure and CC 74, all three also right before its note-on. Its poly pressure is channel pressure too,
	//   as MPE has none on member channels.
	// - When more notes sound than there are channels, the new one shares the channel with the fewest. The last note
	//   that started there has the channel's expression; when it ends, the one before it gets it back.
	// - A note's expression ends with its note-off, as MPE receivers ignore it from then on.
	// - All other messages go to the zone's manager channel.
	//
	// The audio thread's, but for set and configureAgain. No allocation; notes beyond g_maxVoices end the oldest.
	class MpeOutput
	{
	public:
		static constexpr size_t g_maxVoices = 256;

		// Where the zone's messages go, as events on their MIDI channels; false if there is no room for one.
		class Sink
		{
		public:
			virtual ~Sink() = default;
			virtual bool play(const graph::ProcessEvent& event) noexcept = 0;
		};

		// What plays to the port in a block. id tells the sources' notes apart and stays the same from block to block.
		// With onlyOutput, just the events of that output index (ProcessEvent::output).
		struct Source
		{
			const graph::EventBuffer* events = nullptr;
			const void* id = nullptr;
			int64_t onlyOutput = -1;
			size_t next = 0; // process's
		};

		// Command thread: the port's setup; and that its device needs to hear it again, as the port has opened.
		void set(const MpeOutputSetup& setup) noexcept;
		void configureAgain() noexcept;

		// Takes the setup that follow brings the port to. True if what plays to the port then goes to other channels,
		// as a zone starts, ends, is the other one or gives channels to the other one: what sounds outside the zone
		// must end before follow, and the controls go back to rest.
		bool takeSetup() noexcept;
		// Whether the port has a zone.
		bool on() const noexcept { return m_setup.mode != MpeOutputSetup::Mode::Off; }
		// The channel on which a channel's control changes and pitch bend arrive at the port.
		uint8_t controlChannel(uint8_t channel) const noexcept { return m_setup.controlChannel(channel); }
		// Brings the port to its setup if that changed: ends its notes, takes back their expression, turns off a zone
		// that is no more and sends the new one's MPE Configuration Message and pitch bend range. What finds no room
		// comes with the next call, and nothing plays until then.
		void follow(Sink& sink) noexcept;
		// After a MIDI reset: follow ends the notes and configures the zone again.
		void midiReset() noexcept { m_configured = false; }

		// The sources' events, in the order of their offsets and at one offset note-offs first and note-ons last.
		void process(std::vector<Source>& sources, Sink& sink) noexcept;
		// Ends the notes of a source that left the port.
		void release(const void* source, Sink& sink) noexcept;

	private:
		// Indices of a note's expression.
		enum Dimension : uint8_t
		{
			Bend,
			Pressure,
			Timbre,
		};
		struct Voice
		{
			const void* source = nullptr;
			uint8_t channel = 0; // as the source has the note
			uint8_t key = 0;
			uint8_t member = 0; // its MIDI channel in the zone
			bool ending = false;
			uint16_t offVelocity = 0;
			std::array<uint32_t, 3> values{}; // by Dimension, as MIDI values
			size_t initialEnd = 0;            // the source's events before it are in the note's start already
		};
		// What the member channels remember of their notes that ended, by MIDI channel.
		struct Member
		{
			uint64_t lastOff = 0; // counts note-offs; 0 for none
			int lastKey = -1;
		};

		static bool matches(const Voice& voice, const void* source, const graph::ProcessEvent& event) noexcept;
		// Sets the note's value of an expression or poly pressure event; the dimension, or -1 for the others.
		int take(Voice& voice, const graph::ProcessEvent& event) const noexcept;
		Voice* find(const void* source, const graph::ProcessEvent& event) noexcept;
		void play(const Source& source, size_t index, Sink& sink) noexcept;
		void noteOn(const Source& source, size_t index, Sink& sink) noexcept;
		// The channel for a new note of the key, in the zone with this manager channel.
		uint8_t memberFor(uint8_t key, uint8_t manager) const noexcept;
		// Whether the voice is the last one that started on its channel, whose expression the channel has.
		bool leads(const Voice& voice) const noexcept;
		static bool sendValue(const Voice& voice, int dimension, uint32_t offset, Sink& sink) noexcept;
		// Sends the note-offs of the voices marked as ending and forgets those that found room.
		void endVoices(uint32_t offset, Sink& sink) noexcept;
		bool configure(const MpeOutputSetup& to, Sink& sink) noexcept;

		// The setup's 32 bits, and above them how often the device had to hear it again.
		std::atomic<uint64_t> m_wanted{0};
		uint64_t m_taken = 0; // the audio thread's copy
		uint64_t m_applied = 0;
		MpeOutputSetup m_setup; // m_applied's
		bool m_configured = true;
		std::array<Voice, g_maxVoices> m_voices{}; // the first m_voiceCount, oldest first
		size_t m_voiceCount = 0;
		std::array<Member, 16> m_members{};
		uint64_t m_offs = 0;
	};
}
