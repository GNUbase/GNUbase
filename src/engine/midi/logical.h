// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Rule-based MIDI transforming (#178, reference manual pp. 1392-1423): filter lines that find events, a function that
// says what happens to them and action lines that change them. The rule editor applies rules to MIDI parts
// (logicalcommands.h), the input transformer to what a track's MIDI input plays (processors/midieffects.h), and the
// transformer MIDI effect is a rule of this kind with a fixed shape. Values are those of MIDI 1.0 (0 to 127), channels
// count from 1 to 16 and positions and lengths are in ticks of 480 to a quarter note, as the reference shows them, so
// presets mean the same everywhere (docs/features/midi-rules.md).
namespace gnubase::engine::midi
{
	enum class LogicalType : uint8_t
	{
		Note,
		PolyPressure,
		Controller,
		Program,
		Aftertouch, // channel pressure
		PitchBend,
		Registered, // registered (RPN) controllers, in parts only (#737)
		Assignable, // assignable (NRPN) controllers, in parts only
	};

	inline constexpr int g_logicalTypes = 8;

	// Registered and assignable controllers (#177) have 16384 parameter numbers and 14-bit values, which the rules
	// see as the subtype and the main value; live input has none.
	constexpr bool isParameterType(LogicalType type)
	{
		return type == LogicalType::Registered || type == LogicalType::Assignable;
	}
	inline constexpr double g_logicalTicksPerQuarter = 480.0;

	// The properties of an event that a Property line tests (reference manual p. 1411), which the engine sets where
	// it reads an event out of a part and a line finds with Property is Set and Property is Not Set: the flags that
	// decide whether and how an event plays (docs/features/midi-rules.md). An event that isn't in a part, which is live
	// input, has none, so the input transformers have no such lines.
	enum class LogicalProperty : uint8_t
	{
		IsMuted,         // it doesn't play: a note's Mute, or a part that is muted
		IsQuantized,     // quantizing moved it
		HasArticulation, // notes: it has an attribute of its track's articulation map
		HasExpression,   // notes: it has note expression points (reference manual pp. 1313-1320)
	};

	inline constexpr size_t g_logicalProperties = 4;

	// The properties of one event, as LogicalEvent::properties holds them.
	using LogicalProperties = uint32_t;

	// The counter that a Last Event line reads (reference manual pp. 1411, 1415): one counter for each filter line,
	// counting the events that reach that line, from 1, in the order the events sound (docs/features/midi-rules.md says
	// how we read it), so that its condition finds every x-th of them. The lines before it in its And group let an
	// event through or stop it, and each side of an Or counts on its own.
	enum class LogicalCounter : uint8_t
	{
		EventCounter,
	};

	inline constexpr size_t g_logicalCounters = 1;

	constexpr LogicalProperties propertyBit(LogicalProperty property)
	{
		return LogicalProperties{1} << static_cast<unsigned>(property);
	}

	// An event as the rules see it. Subtype and main value: a note's pitch and velocity, poly pressure's pitch and
	// pressure, a controller's number and value, a program change's program (main value unused), aftertouch's pressure
	// (main value unused), pitch bend's least and most significant 7 bits and a registered or assignable controller's
	// parameter number (0-16383) and 14-bit value. Secondary value: a note's note-off velocity.
	struct LogicalEvent
	{
		LogicalType type = LogicalType::Note;
		int channel = 1; // 1 to 16
		int subtype = 0;
		int mainValue = 0;
		int secondaryValue = 0;
		double position = 0.0;            // project position in ticks of 480 to a quarter note; 0 for live input
		double length = 0.0;              // notes, in those ticks
		LogicalProperties properties = 0; // propertyBit() for each property of the event
	};

	// The last event lines' counters in one run of the rules (reference manual pp. 1411, 1415): one counter for each
	// filter line, counting the events that reach that line, from 1, in the order the events sound. The rule editor
	// makes one for each Apply, and the input transformers one for each module when the engine publishes its rules
	// (sequencer.h), so that no line allocates on the audio thread. Real-time safe while no line is added.
	class LogicalCounters
	{
	public:
		explicit LogicalCounters(size_t lines) : m_counts(lines, 0) {}

		// The place of the event that reaches the line at index, from 1.
		uint64_t reached(size_t line) noexcept { return ++m_counts[line]; }

	private:
		std::vector<uint64_t> m_counts;
	};

	enum class LogicalTarget : uint8_t
	{
		Position,
		Length,
		Subtype,
		MainValue,
		Channel,
		Type,
		SecondaryValue,
		Property,  // its parameter 1 is a LogicalProperty, as the type target's is a LogicalType
		LastEvent, // its parameter 1 is a LogicalCounter and its parameter 2 how many events: a filter target only
	};

	enum class LogicalCondition : uint8_t
	{
		Equal,
		Unequal,
		Bigger,
		BiggerOrEqual,
		Less,
		LessOrEqual,
		InsideRange,  // from parameter 1 to parameter 2, both included
		OutsideRange, // below parameter 1 or above parameter 2
		// Positions only, from the transport (reference manual pp. 1414-1415): those from InsideBarRange to
		// InsideSelectedMarker test where the event lies in the project, the others the values of the line.
		InsideBarRange,       // parameter 1 to parameter 2, as offsets into the event's own bar
		OutsideBarRange,      // the same, outside that zone
		BeforeCursor,         // starts before the cursor
		BeyondCursor,         // starts after the cursor
		InsideCycle,          // starts inside the locators
		OutsideCycle,         // starts outside the locators
		InsideTrackLoop,      // starts inside the track loop of the part or track it is in
		ExactlyMatchingCycle, // starts where the cycle starts
		InsideSelectedMarker, // starts inside the cycle marker the command names
		NoteIsEqualTo,        // the same pitch class as parameter 1, in any octave
		// The property target's own (reference manual p. 1415): whether the event has the property parameter 1 names.
		PropertyIsSet,
		PropertyIsNotSet,
		// The last event target's own (reference manual pp. 1411, 1415): every x-th of the events the rules test,
		// x in parameter 2, counted from the first one the run tests.
		EveryOther,
	};

	// Whether a condition needs the transport: the bar ranges, the cursor, the cycle, the track loop and the selected
	// marker. Those are for the position target, and only in the rule editor, which knows the project (midi-rules.md).
	constexpr bool needsTransport(LogicalCondition condition)
	{
		return condition >= LogicalCondition::InsideBarRange && condition <= LogicalCondition::InsideSelectedMarker;
	}

	// The time base that the parameters of a line whose target is a position or a length are in (reference manual
	// p. 1409): ticks of 480 to a quarter note, unless the line says otherwise. Positions and lengths of the events
	// stay in ticks; a line reads them in its base.
	enum class LogicalTimeBase : uint8_t
	{
		Ticks,
		Seconds,
		Samples,
		Frames,
	};

	// What the position conditions need beyond the event itself: where the transport is, and how positions in other
	// time bases convert, from the project the rules are applied to (ruleposition.h). Positions are project samples
	// (time::Samples), as the transport has them. A context without a tempo map reads every time base in ticks. One
	// that isn't given the transport has the cursor and the locators at the project's start and no track loop or
	// selected marker: Before Cursor and Inside Cycle then find nothing, while Beyond Cursor and Outside Cycle find
	// every event.
	struct LogicalPositionContext
	{
		const time::TempoMap* tempo = nullptr;
		const time::SignatureMap* signatures = nullptr;
		double sampleRate = 48000.0;
		double framesPerSecond = 25.0;
		// The cursor and the locators, from the transport.
		double cursor = 0.0;
		double cycleStart = 0.0;
		double cycleEnd = 0.0;
		// The cycle marker the rules are applied to, or none.
		bool selectedMarker = false;
		double markerStart = 0.0;
		double markerEnd = 0.0;
		// The track loop of the part or track the event is in, or none: it belongs to one track, so the caller sets it
		// before each part or track it tests.
		bool trackLoop = false;
		double trackLoopStart = 0.0;
		double trackLoopEnd = 0.0;
	};

	enum class LogicalBool : uint8_t
	{
		And,
		Or,
	};

	// A filter line: open brackets, the test, close brackets, and how it joins the next line. And binds more tightly
	// than or; brackets are evaluated first, from the innermost out.
	struct FilterLine
	{
		int open = 0; // 0 to 3
		LogicalTarget target = LogicalTarget::Type;
		LogicalCondition condition = LogicalCondition::Equal;
		double parameter1 = 0.0; // for type, a LogicalType
		double parameter2 = 0.0;
		int close = 0; // 0 to 3
		LogicalBool join = LogicalBool::And;
		// The base of parameter1 and parameter2 while the target is a position or a length.
		LogicalTimeBase timeBase = LogicalTimeBase::Ticks;
	};

	enum class LogicalFunction : uint8_t
	{
		Delete,          // the input transformer's Filter: found events go
		Transform,       // found events change by the actions
		Insert,          // found events stay, and changed copies are added
		InsertExclusive, // found events change, the others go
		Copy,            // changed copies go into a new part on a new track, the events stay
		ExtractToTrack,  // found events change and move to a new part on a new track
		ExtractToLanes,  // the same, onto a new lane of their part's track
		Select,          // the rule editor only: returns the found notes and changes nothing
	};

	// Whether the function puts what it finds into a part of its own, on a new track or lane (reference manual p.
	// 1419): Copy leaves the events where they are and copies them there, the two extracts move them. Only the rule
	// editor has them: live MIDI input has no project to make parts in.
	constexpr bool makesNewPart(LogicalFunction function)
	{
		return function == LogicalFunction::Copy || function == LogicalFunction::ExtractToTrack ||
			function == LogicalFunction::ExtractToLanes;
	}

	enum class LogicalOperation : uint8_t
	{
		Add,
		Subtract,
		MultiplyBy,
		DivideBy,
		RoundBy,           // to the nearest multiple of parameter 1
		SetRandom,         // a random whole number from parameter 1 to parameter 2
		SetFixed,          // parameter 1
		SetRelativeRandom, // adds a random whole number from parameter 1 to parameter 2
		UseSubtype,        // main value only: the subtype
		UseMainValue,      // subtype only: the main value
		Mirror,            // around parameter 1
		TransposeToScale,  // subtype only: the closest pitch of the scale with root parameter 1 (0 is C) and type
						   // parameter 2 (a midi::ScaleType)
		AddLength,         // position only: moves notes to where they end
		MoveToCursor,      // position only: moves notes to the cursor (p. 1422)
	};

	struct ActionLine
	{
		LogicalTarget target = LogicalTarget::Subtype;
		LogicalOperation operation = LogicalOperation::Add;
		double parameter1 = 0.0;
		double parameter2 = 0.0;
	};

	struct LogicalRules
	{
		std::vector<FilterLine> filters; // none find every event
		LogicalFunction function = LogicalFunction::Transform;
		std::vector<ActionLine> actions;
	};

	bool operator==(const FilterLine& a, const FilterLine& b);
	bool operator==(const ActionLine& a, const ActionLine& b);
	bool operator==(const LogicalRules& a, const LogicalRules& b);
	inline bool operator!=(const LogicalRules& a, const LogicalRules& b)
	{
		return !(a == b);
	}

	namespace detail
	{
		// Reads filter lines as tokens: each line's open brackets, the line, its close brackets and its join.
		template <typename Line, typename Test> class LineExpression
		{
		public:
			LineExpression(const Line* lines, size_t count, const Test& test) noexcept
				: m_lines(lines), m_count(count), m_test(test), m_open(count > 0 ? lines[0].open : 0)
			{
			}

			// expression := term (or term)*
			bool expression() noexcept
			{
				bool result = term();
				while (m_line < m_count && m_phase == Phase::Join && m_lines[m_line].join == LogicalBool::Or)
				{
					next();
					result = term() || result; // every line is read, also when the result is known
				}
				return result;
			}

		private:
			enum class Phase : uint8_t
			{
				Open,  // m_open brackets before the line
				Close, // m_close brackets after it
				Join,  // its join to the next line
			};

			// term := factor (and factor)*
			bool term() noexcept
			{
				bool result = factor();
				while (result && m_line < m_count && m_phase == Phase::Join && m_lines[m_line].join == LogicalBool::And)
				{
					next();
					result = factor();
				}
				// The lines after the first one that doesn't hold are not tested: a last event line counts only the
				// events that reach it (docs/features/midi-rules.md). They are read all the same, so that the brackets
				// and the joins stay counted.
				while (
					!result && m_line < m_count && m_phase == Phase::Join && m_lines[m_line].join == LogicalBool::And)
				{
					next();
					skipFactor();
				}
				return result;
			}

			// The same as expression, term and factor, without testing anything: what the lines left after a false one
			// are, so that the expressions around them are read as if they had been.
			void skipExpression() noexcept
			{
				skipTerm();
				while (m_line < m_count && m_phase == Phase::Join && m_lines[m_line].join == LogicalBool::Or)
				{
					next();
					skipTerm();
				}
			}

			void skipTerm() noexcept
			{
				skipFactor();
				while (m_line < m_count && m_phase == Phase::Join && m_lines[m_line].join == LogicalBool::And)
				{
					next();
					skipFactor();
				}
			}

			void skipFactor() noexcept
			{
				if (m_line >= m_count)
					return;
				if (m_phase == Phase::Open && m_open > 0)
				{
					--m_open;
					skipExpression();
					if (m_phase == Phase::Close && m_close > 0)
						--m_close;
					afterClose();
					return;
				}
				if (m_phase != Phase::Open)
					return; // not reached for matching brackets
				m_phase = Phase::Close;
				m_close = m_lines[m_line].close;
				afterClose();
			}

			// factor := ( expression ) | line
			bool factor() noexcept
			{
				if (m_line >= m_count)
					return false;
				if (m_phase == Phase::Open && m_open > 0)
				{
					--m_open;
					const bool result = expression();
					if (m_phase == Phase::Close && m_close > 0)
						--m_close;
					afterClose();
					return result;
				}
				if (m_phase != Phase::Open)
					return false; // not reached for matching brackets
				const bool result = m_test(m_lines[m_line]);
				m_phase = Phase::Close;
				m_close = m_lines[m_line].close;
				afterClose();
				return result;
			}

			void afterClose() noexcept
			{
				if (m_phase == Phase::Close && m_close == 0)
				{
					if (m_line + 1 < m_count)
						m_phase = Phase::Join;
					else
						m_line = m_count;
				}
			}

			void next() noexcept
			{
				++m_line;
				m_phase = Phase::Open;
				m_open = m_lines[m_line].open;
			}

			const Line* m_lines;
			size_t m_count;
			const Test& m_test;
			size_t m_line = 0;
			Phase m_phase = Phase::Open;
			int m_open;
			int m_close = 0;
		};
	}

	// Whether filter lines, with their open and close brackets and their joins (and binding more tightly than or),
	// hold, test saying whether each line does; no lines hold. The rule editor's lines and the project rules' lines
	// (document/projectrules.h) are read alike. Real-time safe if test is.
	template <typename Line, typename Test>
	bool evaluateLines(const Line* lines, size_t count, const Test& test) noexcept
	{
		if (count == 0)
			return true;
		return detail::LineExpression<Line, Test>(lines, count, test).expression();
	}

	// Whether the filter lines find the event, with the position conditions that need the transport read from
	// context. counters, if given, holds one counter for each of the lines, which a last event line reads: the events
	// that reach it, in the order the caller goes through them. Real-time safe while no line needs the transport.
	bool matches(const FilterLine* lines, size_t count, const LogicalEvent& event,
		const LogicalPositionContext& context = {}, LogicalCounters* counters = nullptr) noexcept;

	// A position or a length in a line's time base: ticks of 480 to a quarter note as they are, the others from the
	// context's tempo, sample rate and frame rate. Without a tempo map every base reads in ticks. Real-time safe.
	double timeBaseValue(double ticks, LogicalTimeBase base, const LogicalPositionContext& context) noexcept;

	// How deep into its bar a position is, in the line's time base: from the context's signature map, or ticks
	// without one. Real-time safe.
	double inBarValue(double ticks, LogicalTimeBase base, const LogicalPositionContext& context) noexcept;

	// Where an element lies and how long it is, in ticks of 480 to a quarter note: the position conditions test where
	// it lies, and Exactly Matching Cycle its end too. The end is the start plus the length.
	struct LogicalSpan
	{
		double start = 0.0;
		double length = 0.0;
	};

	// Whether a line's test on a position holds, with the parameters in the line's time base, and the conditions that
	// need the transport read from the context. The rule editor and the project rules both test their positions with
	// this. Real-time safe while the line needs no transport.
	bool matchesTime(LogicalCondition condition, const LogicalSpan& span, double parameter1, double parameter2,
		LogicalTimeBase timeBase, const LogicalPositionContext& context) noexcept;

	// The same for a line's test on a length, which converts the element's start and its end and takes the
	// difference. Real-time safe.
	bool matchesLength(LogicalCondition condition, const LogicalSpan& span, double parameter1, double parameter2,
		LogicalTimeBase timeBase, const LogicalPositionContext& context) noexcept;

	// A random number generator for the random operations: the same seed gives the same numbers everywhere.
	struct LogicalRandom
	{
		uint64_t state = 0;
		// A whole number from low to high, both included.
		int between(int low, int high) noexcept;
	};

	// A seed for a command that isn't given one: each call returns another, counting from a random value when GNUbase
	// starts, so that each Apply of random operations gives new values, in every session.
	uint64_t nextLogicalSeed() noexcept;

	// Applies the actions in order, then keeps the values in their ranges: pitches beyond 0 to 127 delete the note,
	// other values stay from 0 to 127 (the callers keep velocities of notes from 1, and play a velocity of 0 that a
	// controller turned into a note became as a note-off), channels from 1 to 16, and positions the actions changed
	// from 0 and lengths they changed from 1 tick; positions and lengths stay finite. cursor is where Move to Cursor
	// moves a position, in ticks of 480 to a quarter note, as positions are. Returns false if the event is deleted.
	// Real-time safe.
	bool transform(const ActionLine* actions, size_t count, LogicalEvent& event, LogicalRandom& random,
		double cursor = 0.0) noexcept;

	// The subtype and main value of an event that isn't a note (type), as the rules see them, from its number and its
	// value at GNUbase's resolution (controllers and pressure 32 bits, pitch bend 32 bits with g_pitchBendCenter in
	// the middle, a program change's bank). Real-time safe.
	void setLogicalValues(LogicalType type, uint16_t number, uint32_t value, LogicalEvent& event) noexcept;
	// Back: the number and value of what the rules made (changed, not a note) of original. Values the rules didn't
	// change keep their full resolution; a program change made of another event has no bank (0xFFFFFFFF). Real-time
	// safe.
	void logicalValues(
		const LogicalEvent& changed, const LogicalEvent& original, uint16_t& number, uint32_t& value) noexcept;

	const char* toString(LogicalType type);
	const char* toString(LogicalFunction function);

	Json toJson(const LogicalRules& rules);
	// Brackets nest at most this deep (reference manual p. 1418), so that matches' recursion stays small.
	inline constexpr int g_maxLogicalBrackets = 3;

	// Throws std::invalid_argument for rules that don't fit logicalRulesSchema or have brackets that don't match or
	// nest deeper than g_maxLogicalBrackets.
	LogicalRules logicalRulesFromJson(const Json& json);
	Json logicalRulesSchema();

	struct LogicalPreset
	{
		std::string name; // "Category/Name" for a factory preset
		LogicalRules rules;
	};

	// The presets that come with GNUbase, for the rule editor and the input transformers.
	const std::vector<LogicalPreset>& factoryLogicalPresets();

	// Input transformers (reference manual pp. 1097-1099, 1392-1404): up to four modules that change what MIDI input
	// plays, each a set of rules, in order.
	struct InputTransformerModule
	{
		bool on = false;
		LogicalRules rules;
	};

	inline constexpr size_t g_inputTransformerModules = 4;
	using InputTransformerModules = std::array<InputTransformerModule, g_inputTransformerModules>;

	bool operator==(const InputTransformerModule& a, const InputTransformerModule& b);

	enum class InputTransformerMode : uint8_t
	{
		Off,
		Track,   // the track's own modules
		Project, // the project's modules, which every track in this mode shares
	};

	// A MIDI or instrument track's input transformer.
	struct InputTransformer
	{
		InputTransformerMode mode = InputTransformerMode::Off;
		InputTransformerModules modules;
	};

	bool operator==(const InputTransformer& a, const InputTransformer& b);
	inline bool operator!=(const InputTransformer& a, const InputTransformer& b)
	{
		return !(a == b);
	}

	Json toJson(const InputTransformerModules& modules);
	// base with what json changes: an array of at most four modules, each {on, rules} with either left out. Throws
	// std::invalid_argument for what doesn't fit, or rules input transformers don't have: the select
	// function, or position or length in a filter or an action.
	InputTransformerModules inputTransformerModulesFromJson(const Json& json, InputTransformerModules base);

	Json toJson(const InputTransformer& transformer);
	// base with what json changes: {mode: off, track or project, modules}.
	InputTransformer inputTransformerFromJson(const Json& json, InputTransformer base);
}
