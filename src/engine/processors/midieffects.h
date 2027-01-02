// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/midi/effects.h"
#include "engine/midi/logical.h"
#include "engine/processors/builtin.h"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// GNUbase's built-in MIDI effects (#135): processors that change the events going through them and add new ones,
// for the MIDI insert and send slots of MIDI and instrument tracks (midi/effects.h). They run inside the engine, on
// the track's sequencer (docs/features/midi-effects.md).
namespace gnubase::engine::processors
{
	// A MIDI effect: it processes events only and leaves the audio as it is. Each one ends the notes it started when
	// the notes that made it start them end, so a track that ends its notes leaves none of the effect's hanging.
	class MidiEffect : public graph::Processor
	{
	public:
		static constexpr size_t g_notes = size_t{16} * 128; // a note per MIDI channel and pitch

		// Audio thread: sets a parameter, as a parameter event would; values beyond its range are clamped.
		virtual void setParameter(uint32_t id, double value) noexcept = 0;

		// Takes parameter events at their offsets, hands the other events to handle in order and calls advance
		// before each one, and at the end of the block, with the offset it has reached.
		void process(const graph::ProcessContext& context) noexcept override;

	protected:
		// Off the audio thread: id names the effect in midiEffects(), whose parameter ranges setParameter uses.
		explicit MidiEffect(const std::string& id);

		// A parameter's value clamped to its range and, if stepped, rounded; the default if it isn't finite.
		double clamped(uint32_t id, double value) const noexcept;

		virtual void handle(const graph::ProcessEvent& event, const graph::ProcessContext& context) noexcept = 0;
		virtual void advance(uint32_t /*to*/, const graph::ProcessContext& /*context*/) noexcept {}
		virtual void endBlock(uint32_t /*frames*/) noexcept {}

	private:
		const BuiltinInfo* m_info = nullptr;
	};

	// The expression that a held note has: the last value of each of its note expressions and its poly pressure, for
	// an effect that plays the note later or again (#1516). Kinds beyond its room are left out.
	class HeldExpression
	{
	public:
		void clear() noexcept { m_count = 0; }
		void keep(const graph::ProcessEvent& event) noexcept;
		// Whether it has a value of the kind of expression that event changes.
		bool has(const graph::ProcessEvent& event) const noexcept;
		size_t size() const { return m_count; }
		const graph::ProcessEvent* begin() const { return m_events.data(); }
		const graph::ProcessEvent* end() const { return m_events.data() + m_count; }

	private:
		std::array<graph::ProcessEvent, 16> m_events{};
		size_t m_count = 0;
	};

	// Plays the notes held one after another at a note value of the tempo, from the first note-on on, over one to
	// four octaves: up, down, up and down (without playing the top and bottom notes twice) or in the order played.
	// Each note lasts the gate's share of a step and has the velocity of the note it comes from, starts with that
	// note's expression and poly pressure as they are then, and follows them until the next step, also while it fades.
	// The expression of a key whose note-on didn't come here passes, and so do other events.
	class Arpeggiator final : public MidiEffect
	{
	public:
		enum Parameter : uint8_t
		{
			Mode,    // Up, Down, UpDown, AsPlayed
			Rate,    // 1/4, 1/8, 1/16, 1/32
			Gate,    // % of a step
			Octaves, // 1 to 4
		};

		enum Modes : uint8_t
		{
			Up,
			Down,
			UpDown,
			AsPlayed,
		};

		static constexpr size_t g_held = 16; // notes held at a time; further ones are left out

		Arpeggiator();
		void setParameter(uint32_t id, double value) noexcept override;
		void reset() noexcept override;

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;
		void handle(const graph::ProcessEvent& event, const graph::ProcessContext& context) noexcept override;
		void advance(uint32_t to, const graph::ProcessContext& context) noexcept override;
		void endBlock(uint32_t frames) noexcept override { m_time += frames; }

	private:
		struct Note
		{
			uint8_t channel = 0;
			uint8_t key = 0;
			uint16_t velocity = 0;
			bool drumSound = false; // graph::ProcessEvent::drumSound
			uint32_t output = 0;    // graph::ProcessEvent::output
			HeldExpression expression{};
		};

		static constexpr uint16_t g_none = 0xFFFF;

		// Both return false when the output is full and they must be called again; a step whose note-on doesn't fit
		// is left out.
		bool step(uint32_t offset, double frames, graph::EventBuffer& out) noexcept;
		bool end(uint32_t offset, graph::EventBuffer& out) noexcept;
		// The frames of a step that starts at offset in the block, at the tempo there.
		double stepFrames(uint32_t offset, const graph::TransportBlock& transport) const noexcept;

		double m_sampleRate = 48000.0;
		uint8_t m_mode = Up;
		uint8_t m_rate = 2;
		double m_gate = 50.0;
		int m_octaves = 1;
		std::array<Note, g_held> m_held{}; // in the order they were played
		size_t m_heldCount = 0;
		int64_t m_time = 0; // frames before this block
		bool m_running = false;
		double m_next = 0.0; // the frame of the next step
		uint64_t m_step = 0; // steps since the first note-on
		bool m_sounding = false;
		uint16_t m_playing = g_none; // the note it played last, as channel * 128 + pitch
		uint16_t m_source = g_none;  // the key that note came from, or g_none once its key was pressed again
		bool m_drumSound = false;    // that note's
		uint32_t m_output = 0;       // that note's
		std::bitset<g_notes> m_came; // the keys whose note-on came
		int64_t m_end = std::numeric_limits<int64_t>::max(); // the frame its note ends
	};

	// A plugin extension of the chord generator's, for the engine: the chords of single keys
	// (midi::EffectSlot::chords), which play instead of the chord chosen. Set them off the audio thread, before the
	// plugin processes.
	class KeyChords
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.builtin.key-chords"; }

		virtual void setKeyChords(const std::vector<midi::KeyChord>& chords) = 0;

	protected:
		~KeyChords() = default;
	};

	// Plays a chord for every note: the chord of its key (KeyChords), or the note and the intervals of the chord chosen
	// above it. Where the chords of two
	// notes share a pitch, it plays once and ends with the last of them. A note's expression and poly pressure go to
	// its chord's notes, also after its note-off while they fade. A shared pitch follows one key at a time: the one
	// that started it until its note-off, then the nearest one whose chord holds it, at or below it first, whose
	// expression it gets there. The expression of a key whose note-on didn't come here passes, and so do other events.
	class ChordGenerator final : public MidiEffect, public KeyChords
	{
	public:
		enum Parameter : uint8_t
		{
			Chord,
		};

		static constexpr size_t g_held = 16; // held keys whose expression it keeps for a shared pitch's next key

		ChordGenerator();
		void setParameter(uint32_t id, double value) noexcept override;
		void reset() noexcept override;
		void setKeyChords(const std::vector<midi::KeyChord>& chords) override;

	protected:
		void handle(const graph::ProcessEvent& event, const graph::ProcessContext& context) noexcept override;

	private:
		static constexpr uint8_t g_none = 0xFF;
		static constexpr uint8_t g_ofKey = 0xFE; // the chord of the key itself, in m_keyChords
		static constexpr uint16_t g_nobody = 0xFFFF;

		struct HeldKey
		{
			uint16_t index = g_nobody;
			HeldExpression expression{};
		};

		// Calls function with each note of a chord (as m_chordOf has it) of the key index, from the lowest up.
		template <typename Function>
		void forEachNote(uint8_t chord, uint16_t index, const Function& function) const noexcept;
		// Whether the chord that a key started and still holds has a note; both on one channel.
		bool holds(uint16_t key, uint16_t note) const noexcept;
		// The place of a held key, or with g_nobody a free one; null if there is none.
		HeldKey* held(uint16_t index) noexcept;
		// Makes a sounding note follow the next key that holds it, after its key from, and sends that key's
		// expression; what only from expressed goes back to its default.
		void handOver(uint16_t note, uint16_t from, uint32_t offset, graph::EventBuffer& out) noexcept;
		// Sends the expression or poly pressure of the note index to the notes of its chord that follow it.
		void express(uint16_t index, const graph::ProcessEvent& event, graph::EventBuffer& out) const noexcept;
		void release(uint16_t index, const graph::ProcessEvent& event, graph::EventBuffer& out) noexcept;

		uint8_t m_chord = 0;
		std::array<std::bitset<128>, 128> m_keyChords{}; // the pitches of each key's own chord, none without one
		std::array<uint8_t, g_notes> m_chordOf{};        // per note played, the chord it started, or g_none
		std::array<uint8_t, g_notes> m_lastChord{};      // as m_chordOf, but it stays after the note-off
		std::array<uint16_t, g_notes> m_sounding{};      // per note out, how many chords hold it
		std::array<uint16_t, g_notes> m_follows{};       // per note out, the note whose expression it has, or g_nobody
		std::array<HeldKey, g_held> m_held{};
	};

	// Rules to apply to events (midi/logical.h), as views of their lines, so that they can be made on the audio thread.
	struct LogicalRulesView
	{
		const midi::FilterLine* filters = nullptr;
		size_t filterCount = 0;
		midi::LogicalFunction function = midi::LogicalFunction::Transform;
		const midi::ActionLine* actions = nullptr;
		size_t actionCount = 0;
		// The counters of its last event lines, one for each of its filter lines, made off the audio thread when the
		// rules are published, or nullptr for a run that counts nothing.
		midi::LogicalCounters* counters = nullptr;
	};

	// Applies rules to events one at a time, as the transformer effect and each module of an input transformer do. A
	// note-off goes where the note-on went, so a note changed by the rules ends where it sounds, and so does the poly
	// pressure of a held note unless the rules find it; a note-on that became another type of event loses its note-off.
	// A note's expression goes where its note-on went, also after its note-off (MPE's release, #1618), and nowhere for
	// a note the rules filtered out; that of a key whose note-on the stage hasn't had passes. Where two held notes play
	// one note, it plays once and ends with the last of them. In a full output, note-offs take the places of other
	// events, and a note-on that doesn't fit is left out with its note-off, so that notes hang only if more of them end
	// in one block than it holds. Velocities stay from 1 to 127, and a controller turned into a note plays a note-on
	// for values above 0 and a note-off for 0, once each while the note is held, counting as a held note. SysEx passes.
	class LogicalStage
	{
	public:
		LogicalStage();
		void reset() noexcept;
		// Audio thread: adds what event becomes to out.
		void handle(const graph::ProcessEvent& event, const LogicalRulesView& rules, graph::EventBuffer& out) noexcept;

	private:
		static constexpr uint16_t g_none = 0xFFFF;

		struct Held
		{
			uint16_t to = g_none; // where the note-on went, as channel * 128 + pitch, besides itself if it passed
			bool passed = false;  // the note-on itself passed
			bool down = false;    // a note-on came and no note-off yet
			bool played = false;  // a note-on came, also if its note-off did since: where its expression goes
		};

		// Whether held, a note-on of source, plays note; source's note-on itself counts if it passed.
		static bool uses(const Held& held, uint16_t source, uint16_t note) noexcept;
		// Counts a note-on of note less; true when none is left and the note ends.
		bool release(uint16_t note) noexcept;
		// Adds what the rules made of an event other than a note-on: a note-on or note-off counts with the held notes,
		// a note-off before the other events in a full output.
		void playMade(const graph::ProcessEvent& event, graph::EventBuffer& out) noexcept;

		std::array<Held, MidiEffect::g_notes> m_held{};
		std::array<bool, MidiEffect::g_notes> m_made{}; // per note out, whether another event's note-on holds it
		std::array<uint16_t, MidiEffect::g_notes> m_sounding{}; // per note out, how many held notes play it
		midi::LogicalRandom m_random;
	};

	// A transformer-style effect: the notes that meet its condition (all, or those with a pitch, velocity or MIDI
	// channel from 1 to 16 from the minimum to the maximum) are transposed, get a velocity set or added, move to
	// another channel, or are deleted, by the value. It is a rule of the rule editor's kind with a fixed shape and
	// plays like an input transformer module (LogicalStage). Other events pass.
	class Transformer final : public MidiEffect
	{
	public:
		enum Parameter : uint8_t
		{
			Condition, // AllNotes, Pitch, Velocity, Channel
			Minimum,
			Maximum,
			Action, // Transpose, SetVelocity, AddVelocity, SetChannel, Delete
			Value,  // -127 to 127
		};

		enum Conditions : uint8_t
		{
			AllNotes,
			Pitch,
			Velocity,
			Channel,
		};

		enum Actions : uint8_t
		{
			Transpose,
			SetVelocity,
			AddVelocity,
			SetChannel,
			Delete,
		};

		Transformer();
		void setParameter(uint32_t id, double value) noexcept override;
		void reset() noexcept override;

	protected:
		void handle(const graph::ProcessEvent& event, const graph::ProcessContext& context) noexcept override;

	private:
		// Makes the rule of the parameters.
		void update() noexcept;

		uint8_t m_condition = AllNotes;
		int m_minimum = 0;
		int m_maximum = 127;
		uint8_t m_action = Transpose;
		int m_value = 0;
		std::array<midi::FilterLine, 2> m_filters{};
		midi::ActionLine m_change;
		LogicalRulesView m_rules;
		LogicalStage m_stage;
	};

	// A MIDI or instrument track's input transformer (midi::InputTransformer): applies the rules of its modules that
	// are on, in order, to what the track's MIDI input plays, before the track plays and records it. It stays with the
	// track while the rules change, so the notes they changed end where they sound.
	class InputTransformerProcessor
	{
	public:
		// Off the audio thread: capacity is that of the track's input.
		explicit InputTransformerProcessor(size_t capacity);

		// Audio thread: changes the events in place. Stages without rules pass events on and still end the notes
		// they changed. counters holds each module's last event lines' counters, which the engine made when it
		// published the modules, and may be empty (the unit tests, and rules that count nothing).
		void process(graph::EventBuffer& events, const std::vector<midi::LogicalRules>& modules,
			const std::vector<std::shared_ptr<midi::LogicalCounters>>& counters = {}) noexcept;

	private:
		std::array<LogicalStage, midi::g_inputTransformerModules> m_stages;
		graph::EventBuffer m_first;
		graph::EventBuffer m_second;
	};

	// Every built-in MIDI effect, sorted by id. Their parameter ids count from 0.
	const std::vector<BuiltinInfo>& midiEffects();

	// The built-in MIDI effect with this id, or nullptr.
	const BuiltinInfo* findMidiEffect(const std::string& id);

	// A MIDI effect's parameter's key in a slot's parameters (channel.set midiInserts): its name, starting in lower
	// case.
	std::string parameterKey(const ParameterInfo& parameter);

	// A new instance of a built-in MIDI effect with its parameters at their defaults. Throws std::invalid_argument for
	// an unknown id.
	std::shared_ptr<MidiEffect> createMidiEffect(const std::string& id);
}
