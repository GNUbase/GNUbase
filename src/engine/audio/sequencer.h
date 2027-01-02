// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/heardagain.h"
#include "engine/audio/midifilter.h"
#include "engine/audio/transportjumps.h"
#include "engine/document/rendersnapshot.h"
#include "engine/graph/processor.h"
#include "engine/midi/effects.h"
#include "engine/midi/mpeinput.h"
#include "engine/processors/builtinplugin.h"
#include "engine/processors/midieffects.h"
#include "platform/rt/snapshotpublisher.h"
#include "platform/rt/spscqueue.h"
#include "plugin/events.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gnubase::engine::metronome
{
	class Metronome;
}

namespace gnubase::engine
{
	struct MidiSequence;
	struct SoundPortEvents;

	// The events of one kind, in time order, for chasing: a run of an index's events, or of an order vector.
	struct ChaseLane
	{
		// channel * 128 + pitch or number; programs and pitch bends follow; then the sequence's registered and
		// assignable parameters, one slot each (ChaseParameter, MidiSequence::parameters)
		uint32_t kind = 0;
		uint32_t first = 0;
		uint32_t last = 0;
	};

	// A registered or assignable parameter that a sequence's chase keeps: slot i's kind is g_notes + 32 + i.
	// Numbered when the chase index is built, on the command thread (makeChaseTrack), so the sequencer needs a slot
	// per parameter the sequence has, not per MIDI channel and number (#2331).
	struct ChaseParameter
	{
		bool registered = false; // false: assignable
		uint8_t channel = 0;
		uint16_t number = 0; // 0 to g_maxParameterNumber
	};

	// A controller event to chase, at the kind it is stored under: below the parameter slots its type and channel come
	// from the kind; a parameter slot's come from the sequence's MidiSequence::parameters.
	struct ChasedController
	{
		int64_t position = std::numeric_limits<int64_t>::min(); // where it was; the minimum: none of its kind
		uint32_t value = 0;
		uint16_t track = 0;   // in MidiSequence::chase
		uint8_t number = 0;   // the program's, which its kind doesn't hold
		bool played = false;  // one of its kind is at the position and plays there: not chased
		bool layered = false; // RenderController::layered
	};

	// Audio-thread scratch of a chase, sized in setSequence by the kinds the sequence's chase tracks have (its
	// parameters' slots included), so it grows with the sequence instead of a fixed table in the sequencer.
	struct ChaseScratch
	{
		std::vector<ChasedController> chased; // by kind
		std::vector<uint32_t> order;          // while finding: touched kinds; then chased kinds by time
		std::vector<uint8_t> resent;          // while chasing tracks heard again: the kinds their channels sent
		std::vector<uint8_t> expressed;       // while chasing notes: whether an expression lane's value was sent
		size_t count = 0;                     // order's first count kinds were found, by time
		size_t sent = 0;                      // order's first sent were sent
		size_t touched = 0;                   // while finding, order's first touched kinds are those chased holds
	};

	// Controller events that can be chased (control changes, program changes and pitch bends), sorted by kind, then
	// position, so a chase finds each kind's last event by binary search.
	struct ChaseIndex
	{
		std::vector<RenderController> controllers;
		std::vector<ChaseLane> lanes; // runs of controllers, by kind
	};

	struct ChasePart
	{
		RenderPart range;
		ChaseIndex index; // the part's own controller events
	};

	// A track's controller events for chasing (makeChaseTrack): all of them, those of each MIDI part, and its sound
	// slots' output events (g_soundSlotPart).
	struct ChaseTrack
	{
		ChaseIndex all;
		std::vector<ChasePart> parts; // sorted by start
		ChaseIndex slots;
		// A MIDI or instrument track's AutomationPlayer::heardAgain, or none: raised for the block in which the track
		// is heard again after playback moved while it was silent, or ran while it was soloed out or disabled, when
		// the sequencer chases its parts where playback is.
		std::shared_ptr<const std::atomic<HeardAgain>> heardAgain;
		// The kinds (ChaseLane::kind) its channel sends again when it is heard again after a move (channelChaseKinds),
		// before the chase: their latest event is chased whichever track it is on, as at a jump.
		std::vector<uint32_t> channelKinds;
		// A routed MIDI track's mute lane (RenderChannel::automation), when the track is chased by its instrument:
		// where the lane mutes at the position playback lands, the instrument leaves the track out of its chase, as
		// one its mute button mutes, and its strip keeps its own chase for unmuting. Empty when the track's own
		// sequencer chases it into its strip.
		std::vector<RenderAutomationPoint> muteLane;
		// A routed MIDI track's AutomationPlayer::buttonMuted when its instrument chases it, or none: while it is set
		// and the track has no mute lane, the instrument leaves the track out of its chase. The flag comes with the
		// automation that the track's strip plays in the block, as the mute that keeps the strip's own chase for
		// unmuting does, so the two agree whichever of the new sequence, automation and graph comes first.
		std::shared_ptr<const std::atomic<bool>> buttonMuted;
	};

	// Command thread: the chase index of a track's controller events (sorted by position, each with the index of its
	// part in parts, or g_soundSlotPart for a sound slot's output events, which go to ChaseTrack::slots) and MIDI parts
	// (sorted by start). The sequence's registered and assignable parameters get their slots in sequence.parameters.
	ChaseTrack makeChaseTrack(
		const std::vector<RenderController>& controllers, const std::vector<RenderPart>& parts, MidiSequence& sequence);

	// Command thread: the kinds of controller events (ChaseLane::kind) that a MIDI channel's own values and automation
	// send (channelAutomation): its program, with bank select if it has a bank, its MIDI volume and pan, and its
	// controller and pitch bend automation.
	std::vector<uint32_t> channelChaseKinds(const RenderChannel& channel);

	// An event of a chase kind (ChaseLane::kind), at offset 0 and without a value.
	graph::ProcessEvent chaseKindEvent(uint32_t kind) noexcept;

	// What a track's sequencer is to the MIDI effects in its slots: their plugin host, which hands the built-in ones
	// the project's tempo map of the block they process.
	class MidiEffectHost final : public plugin::Host, public processors::HostTempoMap
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override { return plugin::provide<processors::HostTempoMap>(this, id); }

		const time::TempoMap* tempoMap() const noexcept override { return m_tempoMap; }
		// Audio thread: the tempo map of the block the effects process next.
		void setTempoMap(const time::TempoMap* tempoMap) noexcept { m_tempoMap = tempoMap; }

	private:
		const time::TempoMap* m_tempoMap = nullptr;
	};

	// An instance of a MIDI effect, a plugin with a note port in and out, with its lifecycle as a plugin slot has it
	// (plugins::PluginSlot): the command thread activates it, the audio thread starts it processing before its first
	// block, and where it goes, after the last block that processes it, it stops processing and is deactivated before
	// it is destroyed. Its host must outlive it.
	class MidiEffectInstance
	{
	public:
		// The plugin is initialized.
		explicit MidiEffectInstance(std::unique_ptr<plugin::Plugin> plugin);
		~MidiEffectInstance();
		MidiEffectInstance(const MidiEffectInstance&) = delete;
		MidiEffectInstance& operator=(const MidiEffectInstance&) = delete;
		MidiEffectInstance(MidiEffectInstance&&) = delete;
		MidiEffectInstance& operator=(MidiEffectInstance&&) = delete;

		// Its parameters, for the values the automation sent its slot last, or nullptr.
		plugin::Params* params() const noexcept { return m_params; }

		// Command thread, while no block processes it: activates it for blocks of up to maxFrames, again if it was
		// active.
		void activate(double sampleRate, uint32_t maxFrames);
		// Audio thread: one block, after it starts processing if it hasn't yet. Error while it isn't active or
		// doesn't start.
		plugin::ProcessStatus process(const plugin::Process& process) noexcept;
		// Audio thread: forgets the past (plugin::Plugin::reset), the notes it holds too, if it processes.
		void startAfresh() noexcept;

	private:
		void deactivate();

		std::unique_ptr<plugin::Plugin> m_plugin;
		plugin::Params* m_params = nullptr;
		bool m_active = false;
		bool m_started = false;
	};

	// A MIDI effect a track's sequencer runs (MidiSequence::effects), a built-in one (processors::BuiltinPlugin),
	// active.
	struct RunningEffect
	{
		std::shared_ptr<MidiEffectInstance> effect;
		const processors::BuiltinInfo* info = nullptr; // which effect it is
		uint64_t serial = 0;                           // the instance's: another instance has another one
		size_t slot = 0;                               // its slot in its section
		bool elsewhere = false; // a send that plays to another instrument track (MidiSequence::sendOutputs)
		bool send = false;      // a MIDI send, not an insert
	};

	// A point of the notes' expression as a jump into a note chases it (#1516). own: not a point but an event of the
	// track's parts with the same MIDI message, after which an earlier point no longer counts.
	struct ChasedExpression
	{
		int64_t position = 0;
		double value = 0.0;
		uint32_t type = plugin::expressionId(plugin::NoteExpression::Volume);
		bool own = false;
	};

	class MidiSequencer;

	// A graph node that only makes one node come after another (graph::NodeKind::LayerInput): it passes nothing on.
	class OrderingNode : public graph::Processor
	{
	public:
		void process(const graph::ProcessContext& /*context*/) noexcept override {}
	};

	// What a MIDI or instrument track plays, in the project's samples.
	struct MidiSequence
	{
		std::vector<RenderNote> notes;             // sorted by start, key switches first, then pitch
		std::vector<RenderController> controllers; // sorted by position
		std::vector<RenderExpression> expressions; // the notes' expression points, sorted by position (#176)
		// The tracks whose controller events a jump chases here: an instrument track's own and those of the MIDI
		// tracks routed to it that the mute button doesn't mute, so they are chased by time across them. A MIDI track
		// routed to an instrument chases its own into its strip (chaseIntoStrip).
		std::vector<ChaseTrack> chase;
		// The chase's registered and assignable parameter slots (ChaseParameter): slot i's kind in chase is
		// g_notes + 32 + i. Filled in by makeChaseTrack, on the command thread.
		std::vector<ChaseParameter> parameters;
		// Audio thread: the chase's state, sized in setSequence by the kinds the chase tracks use, its parameter slots
		// included, so it doesn't carry a fixed table of every possible kind.
		mutable ChaseScratch chaseScratch;
		// A MIDI track routed to an instrument: its chase goes to stripChase() instead of its output, so its strip
		// knows which pedals are down, and a mute button keeps the values for unmuting (ChannelStrip), and to its MIDI
		// sends to other destinations, which nothing else chases.
		bool chaseIntoStrip = false;
		// An instrument track's: what the input of the other tracks that play to its instrument holds, those routed to
		// it and those whose MIDI sends lead there, whose strips may drop it, except for an instrument track's sends,
		// which don't pass a strip (MidiSequencer::liveControls).
		struct LiveSource
		{
			std::shared_ptr<const LiveControls> controls;
			bool throughStrip = true;
		};
		std::vector<LiveSource> liveSources;
		// A layered instrument's layer (#1854): the source's sequencer, which the graph runs before this one
		// (graph::NodeKind::LayerInput), and the filter that what is played into the source passes on its way here.
		std::shared_ptr<const MidiSequencer> layerSource;
		InstrumentLayer layer;
		bool layerMuted = false;                  // RenderChannel::layerMuted
		std::array<uint16_t, 3> layerPedals = {}; // RenderChannel::layerPedals
		// Such a layer whose source's parts play through its MIDI inserts or a mute lane (RenderChannel::layerFeed):
		// what the source plays, which setSequence hands to feeder, a sequencer that plays it for this layer alone,
		// and the points of the mute lane, or none. What feeder plays, the source's input among it, passes the filter
		// and the modifiers on its way here.
		std::unique_ptr<MidiSequence> feed;
		std::shared_ptr<MidiSequencer> feeder;
		std::vector<RenderAutomationPoint> feedMute;
		std::vector<uint32_t> noteOrder;  // filled in by setSequence: indices into notes with a length, by pitch, then
										  // start
		std::vector<ChaseLane> noteLanes; // filled in by setSequence: runs of noteOrder, by channel and pitch
		// Filled in by setSequence: the notes' expression to chase with them, by what it changes (its kind: output,
		// channel, for a note's own expression its pitch, and expression) and then position, and the runs of a kind.
		std::vector<ChasedExpression> chasedExpressions;
		std::vector<ChaseLane> expressionLanes;
		// The number of distinct expression types in the lanes, at least 1: the stride between the expression lanes of
		// one output, channel and pitch (#1516).
		uint32_t expressionTypeCount = 1;
		midi::Modifiers modifiers; // for the notes played into the track (input); notes has them applied
		midi::HmtType hmtType = midi::HmtType::None; // Hermode tuning: the project's type and depth
		int hmtDepth = 100;
		// The track's input transformer, which plays the input after the MIDI thru, and the rules it applies. Its
		// last event lines count from when the engine publishes the modules, each with a counter of its own that the
		// engine makes then: no line allocates on the audio thread (midi/logical.h).
		std::shared_ptr<processors::InputTransformerProcessor> inputTransformer;
		std::vector<midi::LogicalRules> inputTransformerRules;
		std::vector<std::shared_ptr<midi::LogicalCounters>> inputTransformerCounters;
		std::vector<LiveHarmony> liveInput;  // Live Input: what the notes played into the track move to, by position
		std::vector<LiveDrumNote> drumInput; // RenderChannel::drumInput: by I-note, then by sound; or empty
		int8_t inputChannel = -1; // the MIDI channel the events played into the track go out on, or -1 for theirs
		// What of its MIDI thru only records and doesn't play (reference manual pp. 1613, 1615): the messages that
		// thruFilter leaves out, or with thruOff all of it.
		MidiFilter thruFilter;
		bool thruOff = false;
		// The track's note expression setup (#1513): the input assignment of each expression, by
		// plugin::NoteExpression, and whether the events played into the track play without their expression.
		std::array<ExpressionInput, g_pointExpressionNames.size()> expressionInputs;
		bool expressionBypass = false;
		bool assignsExpression = false; // filled in by setSequence: an expression has a message
		// Record MIDI as Note Exp. (#1515): messages no expression has as its input play as their own MIDI expression
		// kind of the notes held. Overdub Note Exp.: assigned messages play as the expression of the parts' notes that
		// sound too. Latch Buffer: the assigned expressions' latest values are kept, for the parts' notes that start
		// while it overdubs.
		bool expressesMidi = false;
		bool overdubs = false;
		bool latches = false;
		// The track's articulation map (#175): its remote triggers select the sound slot of the notes played into the
		// track; without slots for none.
		ArticulationMap articulations;
		midi::EffectRack inserts; // the track's MIDI inserts and sends (docs/features/midi-effects.md)
		midi::EffectRack sends;
		// Per send slot, the instrument track's channel its effect plays to (a MidiSendTap takes it there), or 0
		// for the track's own output.
		std::array<uint64_t, midi::g_effectSlots> sendOutputs{};
		// Sends before modifiers that change notes: the notes of the parts without the modifiers and their expression
		// points (RenderChannel).
		std::vector<RenderNote> preNotes;
		std::vector<RenderExpression> preExpressions;
		// Their controller events, if preCompiled; else those sends get controllers (RenderChannel).
		std::vector<RenderController> preControllers;
		bool preCompiled = false;
		// Filled in by setSequence: the inserts that play, in order, then the sends that play. The first inputCount
		// inserts are above the divider: they play the track's input alone, before the rest (MidiSequencer::process).
		std::vector<RunningEffect> effects;
		// Filled in by setSequence: per slot, the inserts' then the sends', the effect it holds, also while it doesn't
		// play, or none.
		std::array<const processors::BuiltinInfo*, 2 * midi::g_effectSlots> slotEffects{};
		size_t inputCount = 0;
		size_t insertCount = 0;
		// Filled in by setSequence when sends play before modifiers that change notes: a sequencer that plays the
		// track's events without them, for those sends.
		std::shared_ptr<MidiSequencer> pre;
		bool sendBuffers = false; // filled in by setSequence: MidiSequencer::sendOutput has room, from now on
		uint64_t serial = 0;      // filled in by setSequence: counts the sequences it was given
		// Filled in by setSequence: changes when another map is assigned or the map's slots change, so that the
		// notes played into the track start from the default slot again.
		uint64_t slotsSerial = 0;
		// The generation of the first graph that plays it (graph::TransportBlock::generation).
		uint64_t generation = 0;
	};

	// Which events a jump chases (the midi.chase* user settings): the controller events in effect where playback
	// lands, the last of each kind before it, and the notes that sound there.
	struct MidiChase
	{
		bool notes = false;
		bool controllers = false; // control changes, each number by itself
		bool programs = false;
		bool pitchBend = false;
		// Controller events from the whole track, not just the parts under the position and the sound slots' output
		// events, which are the track's.
		bool beyondParts = true;
		// Never Reset Chased Controllers (midi.neverResetChasedControllers, reference manual p. 1610): a stop and a
		// jump leave the pedals, modulation and pitch bend as playback left them (ControlReset).
		bool neverReset = false;
	};

	// Plays a track's MIDI parts as events at their sample offsets, after the events it receives (from MIDI tracks
	// routed to an instrument track). Where events meet at one sample, note-offs come first, then controller events,
	// then note-ons, then the expression of the notes that sound (#176); a note that starts while the same pitch sounds
	// ends it first.
	//
	// It remembers which notes sound, and ends them where they end, where the transport stops and where playback
	// jumps: a start, a locate or a cycle jump. The engine keeps one sequencer per channel across graph rebuilds, so a
	// note removed while it sounds still ends.
	//
	// Where playback jumps, it chases what MidiChase chooses, at the jump's offset: after the note-offs, the last
	// controller event of each kind before the position (MidiSequence::chase), in time order, unless one of its kind is
	// at the position itself, on any of the tracks chased, and plays there; then the controller events at the position;
	// then the notes that sound there as they would have if playback had run up to it: of each pitch the last one that
	// started, with its velocity, until its end, or for a sample if it is an articulation map's key switch that ended
	// (RenderNote::keySwitch), each followed by the last value of each of its expressions since it started, unless a
	// point there plays; then the notes that start there. A locate while stopped chases the
	// controller events alone, up to and including those at the cursor. A chase takes a binary search per kind of
	// event. A registered or assignable controller is chased by its number, as the four control changes it plays as
	// (#2331): the last value of each registered and assignable parameter the sequence has, one compact slot each
	// (ChaseParameter), so a sequencer's chase stays small however many there are. A track whose mute lane mutes at
	// the landing position is left out of the instrument's chase, as one its mute button mutes; its strip keeps its
	// own chase for unmuting.
	//
	// A soloed-out or disabled MIDI track's parts aren't in the sequence, nor a disabled instrument track's, so a jump
	// or playback while it isn't heard doesn't chase or play them. When it is heard again (ChaseTrack::heardAgain),
	// the sequencer chases them in that block, where playback is, as the jump would have: of each kind the latest event
	// before the position on the tracks chased, if it is the heard track's or of a kind its channel's values and
	// automation have just sent (ChaseTrack::channelKinds), which come first, in its events; stopped, up to and
	// including the cursor. A MIDI channel's bank select chased that way brings the channel's latest program after it,
	// or after the earlier of CC 0 and CC 32, whichever track has it, as a jump sends them. A track that only its mute
	// button muted had its parts in the sequence, and its strip sends what the mute dropped: only the kinds its channel
	// sent are chased, whose dropped values the strip forgets. After a chase that didn't fit, it chases everything
	// there again. Notes aren't chased.
	//
	// The track's own events, those of its input and of its parts, go through its MIDI inserts in order, each effect
	// playing what the one before it played, and each MIDI send plays its effect on them beside that, before or after
	// the inserts. When the effects that play change (one added, removed, replaced, switched off or bypassed), it ends
	// the notes it sounds at the next block, those the effects played too, so that none hangs: the effects that leave
	// can't end theirs, and those that arrive didn't see the note-ons.
	//
	// When the block's event buffer is full, the sequencer skips the rest of the segment: notes that should have
	// ended in it end at the start of the next block that has room, notes that should have started don't play, and
	// the rest of a chase follows in the next blocks, the notes that sound at their position. When a new sequence
	// arrives while a chase is still to send, the chase is found again in the new one, without its parameter
	// entries (#2331).
	class MidiSequencer : public graph::Processor
	{
	public:
		static constexpr size_t g_notes = size_t{16} * 128; // a note per MIDI channel and pitch
		// The parameter ids below it, per effect, whose automated values a new instance of the effect takes (a test
		// checks that every MIDI effect's are).
		static constexpr size_t g_automated = 16;
		// effects makes the MIDI effects' plugins by "builtin:" and the effect's id; nullptr: the
		// processors::BuiltinFactory every sequencer shares.
		explicit MidiSequencer(std::shared_ptr<plugin::Factory> effects = nullptr);

		// Command thread: what to play from the next block of its graph on (MidiSequence::generation). Indexes the
		// notes for chasing, and makes the MIDI effects its slots hold, keeping those that play in the same slot as
		// before, unless an effect before them in their chain is new or gone: they would hold notes whose note-offs
		// they never get (#1157). blocks: the graphs a block may still run, which keep theirs.
		void setSequence(std::unique_ptr<MidiSequence> sequence, rt::BlockGenerations blocks = {});

		// Command thread: what jumps chase from the next block on. Nothing until set.
		void setChase(const MidiChase& chase) noexcept;
		// Any thread: whether a jump chases events of the kind of event (a controller, program or pitch bend), as
		// set.
		bool chasesKindOf(const graph::ProcessEvent& event) const noexcept;
		// Any thread: MidiChase::neverReset, as set.
		bool keepsControls() const noexcept;
		// The controls its MIDI input holds away from rest on the channels they play on.
		const std::shared_ptr<LiveControls>& liveControls() const noexcept { return m_live; }
		// Audio thread, after process: those, and those that the input of the other tracks that play to its
		// instrument holds (MidiSequence::liveSources).
		const ControlBits& heldLive() const noexcept { return m_heldLive; }

		// The controller events its last block chased with MidiSequence::chaseIntoStrip, at the offset of the jump or
		// of the segment where its track is heard again (ChaseTrack::heardAgain); empty without. Cleared and filled in
		// by process, so the strip that runs it reads them after it in the same block.
		std::shared_ptr<const graph::EventBuffer> stripChase() const { return m_stripChase; }

		// Runs the inserts above the divider on its input first, with their automation at its samples, so that the
		// input then holds what they played: the audio engine records it after the graph's block (reference manual
		// p. 1105).
		void process(const graph::ProcessContext& context) noexcept override;

		// Audio thread, after process: what the MIDI send in a slot played in the block, where it plays to another
		// instrument track; empty otherwise.
		const graph::EventBuffer& sendOutput(size_t slot) const noexcept { return m_sendOut[slot % m_sendOut.size()]; }
		// Audio thread, before processing: forgets held notes and effect voices without moving the playback cursor.
		void reset() noexcept override;
		// Any thread while another processes it (a prefetched chain): resets at the start of its next block.
		void requestReset() noexcept { m_resetRequested.store(true, std::memory_order_release); }
		// Audio thread, at a chain's restart in the device's block, after it is claimed: the reset a prefetch thread
		// may have taken on a block that was thrown away (#3209).
		void resetMidi() noexcept override { requestReset(); }

		// Audio thread: hands the sequencer's next block its input from outside its parts. It waits in a lock-free
		// queue that the thread that processes the sequencer (the audio thread or a prefetch thread) empties at the
		// start of its block, after clearing the input (#3209). position is the project position of the device block
		// that queues it, so that an event of an earlier device block can go to the start of the block that plays it.
		// Injected: midi.inject's (direct goes to direct(), mpe through the setup, 0 for none); false if the queue
		// is full, leaving it unqueued. Thru: MIDI thru's state for the block (on, port), then the events it plays;
		// and the chord pads' events after a source boundary.
		bool queueInjected(const graph::ProcessEvent& event, uint64_t mpe, bool direct, int64_t position) noexcept;
		void queueThru(bool on, uint64_t port, int64_t position) noexcept;
		void queueThruEvent(const graph::ProcessEvent& event, int64_t position) noexcept;
		void queuePadsBegin(int64_t position) noexcept;
		void queuePadEvent(const graph::ProcessEvent& event, int64_t position) noexcept;
		// While no audio thread runs: forgets what waits in the queue, e.g. for a new device.
		void discardQueued() noexcept;

		// Audio thread: whether the note, channel * 128 + pitch, sounds.
		bool sounds(uint16_t index) const noexcept;

		// Audio thread: sounding voice indices, ascending; below g_notes they are channel * 128 + pitch,
		// above it voices on MIDI output ports.
		const uint16_t* soundingBegin() const noexcept { return m_sounding.data(); }
		const uint16_t* soundingEnd() const noexcept { return m_sounding.data() + m_soundingCount; }

		// Audio thread: whether the note sounds, from the track's parts, held through its input (a note-on came in
		// and no note-off yet; a stop ends those too) or played by its MIDI effects to its output.
		bool holds(uint16_t index) const noexcept;

		// Audio thread: forgets the notes it holds without ending them, after the instrument they sounded on ended
		// them (InstrumentChannel::releaseNotesOf).
		void forget() noexcept
		{
			size_t kept = 0;
			for (size_t i = 0; i < m_soundingCount; ++i)
				if (m_sounding[i] >= g_notes)
					m_sounding[kept++] = m_sounding[i];
			m_soundingCount = kept;
			m_inputHeld.fill(false);
			m_fedEnded.set();
			forgetEffects();
		}

		// Audio thread, before the first block of a graph, after its releases: the serial of the instrument channel its
		// track plays on in that graph (InstrumentChannel::serial), or 0. When that changes (the instrument replaced,
		// the instrument track removed, routed from nowhere), the notes its input holds sounded on another instrument
		// or none, so it forgets them: they mustn't keep the same notes of other sources from ending on this one
		// (#391). Its parts' notes still end. Serials are never reused, unlike the addresses of freed channels.
		void playOn(uint64_t instrument) noexcept
		{
			if (instrument == m_instrument)
				return;
			m_inputHeld.fill(false);
			m_fedEnded.set();
			forgetEffects();
			m_instrument = instrument;
		}

		// Audio thread: the serial of the instrument channel it played on in the graph that ran last (playOn).
		uint64_t playsOn() const noexcept { return m_instrument; }

		// Audio thread: the events played into the track in this block (midi.inject), as from its MIDI input. They go
		// out after the events it receives and before its parts' events, also while the transport stands, their notes
		// as the track's MIDI modifiers play them; a note-off and poly pressure go where their note-on went, also
		// after the modifiers changed. With an articulation map its remote triggers select sound slots instead of
		// playing, and the notes play with the selected slot's MIDI modifiers before the track's (#175). The audio
		// engine fills them before the graph processes a block.
		graph::EventBuffer& input() noexcept { return m_input; }
		// Audio thread, after the injected events: the block's events from the track's MIDI input go to input while on
		// is (MIDI thru, MidiTap::thru); port is the single port's hash they come from, 0 for all MIDI inputs. When it
		// goes off or the source changes, the keys and pedals they hold are released there instead.
		void thru(const graph::EventBuffer& events, bool on, uint64_t port) noexcept;
		// Audio thread: an event of midi.inject's into input through an MPE setup (midi::MpeSetup::pack), as from a
		// port with it: the track keeps the state of the notes' channels while the setup stays. False, adding nothing,
		// if input has no room for all that the event adds (midi::MpeInput::maxEvents).
		bool injectMpe(uint64_t setup, const graph::ProcessEvent& event) noexcept;

		// Audio thread: the notes played straight to the track's instrument in this block (midi.inject direct, #1614),
		// as they are: neither its input's mapping and modifiers nor its MIDI effects change them, and they aren't its
		// MIDI input, so nothing records them. The audio engine fills them before the graph processes a block.
		graph::EventBuffer& direct() noexcept { return m_direct; }

		// Audio thread, after process: what its input played in the block, after its modifiers, for the layers of the
		// layered instrument it is the source of (MidiSequence::layerSource).
		const graph::EventBuffer& playedInput() const noexcept { return m_playedInput; }
		// Audio thread, after process: what overdubbing and the latch buffer take of the block's input (#1515), for the
		// recorder: note expression events of an assigned message's values, whose key is g_anyKey, or poly pressure's
		// key, and of g_latchReset where the latch buffer was reset.
		const graph::EventBuffer& overdubbed() const noexcept { return m_overdubbed; }
		// Audio thread, before the graph processes a block, which may leave the sequencer out.
		void clearOverdubbed() noexcept { m_overdubbed.clear(); }
		static constexpr uint8_t g_anyKey = 255;
		static constexpr uint32_t g_latchReset = 0xFFFFFFFF;
		// Any thread: empties the latch buffer in the next block (Reset Latch Buffer, reference manual p. 1308).
		void resetLatchBuffer() noexcept { m_resetLatch.store(true, std::memory_order_release); }

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		struct QueuedInput;
		// The track's own events: its input's and, by the transport, its parts'.
		void playOwn(const MidiSequence& sequence, const graph::ProcessContext& context, graph::EventBuffer& out,
			bool sequenceChanged) noexcept;
		// Runs an effect on in, with the parameter events of its automation (m_effectEvents), into to. Logs the events
		// its event lists drop as it starts to drop them. In a block the effect fails, an insert passes in on as it is,
		// as a third-party effect that fails would otherwise swallow the block's note-offs, and a send plays nothing,
		// as the inserts' notes play already. An effect that failed its last block is reset before it processes, so
		// that it doesn't play on the notes whose note-offs passed it meanwhile. Returns true as the effect starts to
		// fail, which it logs, and as it processes again: then the notes its slot holds end, as those it played
		// itself get no note-off, and the effects after it start afresh (reset), as they hold the notes it played
		// before or passed on meanwhile.
		bool runEffect(const RunningEffect& running, const graph::EventBuffer& in, graph::EventBuffer& to,
			uint32_t frames, const graph::TransportBlock& transport) noexcept;
		// process without playing registered and assignable controllers as control changes.
		void processEvents(const graph::ProcessContext& context) noexcept;
		// reset's, with the sequence it plays.
		void resetState(const MidiSequence& sequence) noexcept;
		// Clears the input, direct and overdubbed buffers and empties the queue into them, then runs the input
		// transformer. An event of an earlier device block goes to the start of the block, in the order it came, and
		// every offset stays below context.frames. Sources start within a device block, not between blocks, so that
		// rankOf does not sort a later block's note-off before an earlier block's note-on at the same offset.
		void takeQueued(const MidiSequence& sequence, const graph::ProcessContext& context) noexcept;
		// Whether an event of its input plays, or MidiSequence::thruFilter and thruOff leave it to the recorder. What
		// ends a note or a pedal that its input holds always plays.
		bool playsThru(const MidiSequence& sequence, const graph::ProcessEvent& event) const noexcept;
		// Applies one queued item; false if the buffer it goes to has no room, to retry in the next block. sameBlock:
		// the item's device block already put events in the input. startSource: the event starts a new source.
		// touched: it may have put events there.
		bool applyQueued(const QueuedInput& item, bool sameBlock, bool startSource, bool& touched) noexcept;
		// Runs the inserts above the divider on m_input, which then holds what they play.
		void runInputEffects(const MidiSequence& sequence, const graph::ProcessContext& context) noexcept;
		// Runs the effects below the divider on the events in m_own and adds what they play to out.
		void runEffects(
			const MidiSequence& sequence, const graph::ProcessContext& context, graph::EventBuffer& out) noexcept;
		// Ends the notes held holds, at offset 0 in out, unless another of the effects' outputs to the track's output
		// holds them too (shared), and forgets them.
		void endHeld(std::array<bool, g_notes>& held, graph::EventBuffer& out, bool shared) noexcept;
		// When the sequence is new: ends the notes that the effects that go played, at the track's output unless one
		// that stays holds them too, and at the instrument tracks the sends played to. The inserts' output counts as
		// gone when any insert is new or gone, as the effects that arrive didn't see the note-ons. When an insert above
		// the divider goes, the notes the inserts there played (m_inputPlayed) end in the track's input too, where the
		// track records them. A new instance takes the values its slot's automation sent last (m_automated), which the
		// lanes don't send again.
		void takeEffects(const MidiSequence& sequence, graph::EventBuffer& out) noexcept;
		// Remembers the values the automation sends the effects' parameters in the block (m_automated).
		void remember(const MidiSequence& sequence, const graph::EventBuffer& events) noexcept;
		// Plays the messages of the input that the track's note expression setup assigns as the expression of the
		// notes the input holds on their channel, each expression's value over its range, in their place (#1513).
		void assignExpression(const MidiSequence& sequence, const graph::TransportBlock& transport) noexcept;
		// Plays an event of m_overdubbed as the expression of the parts' notes that sound.
		void playOverdubbed(const graph::ProcessEvent& event, uint32_t offset, graph::EventBuffer& out) noexcept;
		// Such an event as the expression of the note that a note event sounds.
		static graph::ProcessEvent overdubbedOn(
			const graph::ProcessEvent& note, const graph::ProcessEvent& event, uint32_t offset) noexcept;
		// Forgets the notes the inserts and the sends to the track's output hold.
		void forgetEffects() noexcept;
		void releaseThru(bool newSource = true) noexcept; // ends what MIDI thru holds (thru)
		// What a layer's filter let through of its source's input (played) or of what is played straight to the
		// instrument (direct): where each note went, as channel * 128 + pitch, g_notes for nowhere, so that its
		// note-off follows it whatever the filter does meanwhile, and the pedals that are down.
		struct LayerHolds
		{
			LayerHolds() noexcept { to.fill(static_cast<uint16_t>(g_notes)); }
			std::array<uint16_t, g_notes> to{};
			std::bitset<size_t{16} * 128> pedals; // by channel * 128 + controller
			bool any = false;
		};
		// Adds the source's input to this layer's, through its filter; without a source, or with another one than
		// before, ends what the input of the one before holds here first.
		void takeLayerInput(const MidiSequence& sequence) noexcept;
		static void passLayer(const InstrumentLayer& layer, const graph::EventBuffer& from, LayerHolds& holds,
			graph::EventBuffer& to) noexcept;
		// One event, whose notes the modifiers, if any, change after the filter, with the seed for their random values.
		static void passEvent(const InstrumentLayer& layer, graph::ProcessEvent event, LayerHolds& holds,
			graph::EventBuffer& to, const midi::Modifiers* modifiers = nullptr, uint64_t seed = 0) noexcept;
		static void releaseLayer(LayerHolds& holds, graph::EventBuffer& to) noexcept;
		static void releaseLayerNotes(LayerHolds& holds, uint32_t offset, graph::EventBuffer& to) noexcept;
		// Runs MidiSequence::feeder on what is played into the source and adds what it plays to out, through the
		// layer's filter and modifiers and the source's mute lane, which releases the pedals as it mutes and presses
		// them again as it unmutes, as a MIDI track's strip does (ChannelStrip::muteMidi). After the layer's own
		// events, whose key switches come first at a sample.
		void takeFeed(
			const MidiSequence& sequence, const graph::ProcessContext& context, graph::EventBuffer& out) noexcept;
		// Ends the notes that the source's parts started in the layer's own sequence and that still sound, where the
		// source mutes.
		void endLayered(uint32_t offset, graph::EventBuffer& out) noexcept;
		// Keeps the value of a pedal that the source's parts play in m_fedPedals; other events change nothing.
		void followPedal(const graph::ProcessEvent& event) noexcept;
		// An event of its input as the modifiers play it, on the track's MIDI channel if it has one
		// (MidiSequence::inputChannel); false if left out. A second note-on for a held key whose
		// note goes elsewhere this time sets ends to where the first one went, which still sounds: that note ends
		// first, so that no note hangs, unless another held key plays it too: a note that several held keys play
		// ends with the last of their note-offs (Live Input moves keys onto one note).
		bool modifyInput(const MidiSequence& sequence, int64_t position, graph::ProcessEvent& event, uint16_t& ends,
			uint32_t& endOutput) noexcept;
		// Whether Hermode tuning is on for the track's input notes.
		static bool liveHermodeActive(const MidiSequence& sequence) noexcept;
		// Hermode tuning of the notes the input holds (#3375): retunes them as their tuning expressions when a note
		// starts, following the project's HMT type and depth, adding to the tuning they have of their own.
		void liveHermode(const MidiSequence& sequence, uint32_t offset, graph::EventBuffer& out) noexcept;
		// A note-on on the channel of its input: the keys there that aren't held lose the note their expression went
		// to, which has faded as far as MPE is concerned.
		void forgetReleased(uint8_t channel) noexcept;
		// Remote triggers on its input (#175, reference manual pp. 1263, 1268): whether the event is one of the
		// articulation map's, which selects its sound slot instead of playing. A new slot sends the off events of the
		// one before, then its own on events.
		bool triggerSlot(
			const MidiSequence& sequence, const graph::ProcessEvent& event, graph::EventBuffer& out) noexcept;
		// Audio thread, of the sequencer for sends before the modifiers once it plays (MidiSequence::pre) and of a
		// layer's feeder: takes the sound slot that the remote triggers of the track's or the source's sequencer
		// selected, which its own triggers select from then on. It is made anew whenever such sends or a feed start to
		// play, after triggers that it didn't get.
		void takeSlot(const MidiSequencer& track) noexcept;
		// again sends the off and on events of the slot that is selected, as for a new one.
		void selectSlot(const ArticulationMap& map, int slot, uint8_t channel, uint32_t offset, graph::EventBuffer& out,
			bool again = false) noexcept;
		// Ends the add-on slots on (m_inputAddOns) that have an articulation of a group of slot, but slot itself: their
		// off events on the channel their on events went to (#1667).
		void endAddOns(
			const ArticulationMap& map, const SoundSlot& slot, uint32_t offset, graph::EventBuffer& out) noexcept;
		// The channel the notes played into the track play on: the selected slot's, else the default slot's own, else
		// channel (the track's or the trigger's).
		uint8_t notesChannel(const ArticulationMap& map, uint8_t channel) const noexcept;
		// The add-on slots on follow the notes to another channel: their off events on the channel their on events
		// went to, their on events on the new one (#1718). track is the track's MIDI channel, -1 for none: then each
		// goes by the channel of the trigger that turned it on.
		void moveAddOns(const ArticulationMap& map, int track, uint32_t offset, graph::EventBuffer& out) noexcept;
		// A slot's on or off output events, on channel. The layers get them too (m_switches).
		void sendSlotEvents(
			const SoundSlot& slot, bool off, uint8_t channel, uint32_t offset, graph::EventBuffer& out) noexcept;
		void play(
			const MidiSequence& sequence, const graph::TransportSegment& segment, graph::EventBuffer& out) noexcept;
		// Each returns false if the event buffer was full; then the note didn't start or end (though noteOn may have
		// ended the same pitch first).
		bool noteOn(const RenderNote& note, uint32_t offset, graph::EventBuffer& out, bool live = false) noexcept;
		uint16_t routedIndex(uint16_t key, uint32_t output) const noexcept;
		graph::ProcessEvent soundingEvent(
			graph::ProcessEvent::Type type, uint16_t index, uint32_t offset) const noexcept;
		bool noteOff(uint16_t index, uint32_t offset, graph::EventBuffer& out) noexcept;
		// Notes it can't end for a full buffer end as soon as there is room.
		void endAll(uint32_t offset, graph::EventBuffer& out) noexcept;
		// Ends a note its input holds; if the buffer is full, at the start of the next block (m_inputEnds).
		void endInput(uint16_t index, uint32_t offset, graph::EventBuffer& out, uint32_t output = 0) noexcept;
		// Finds the controller events to chase at a position; sendChased sends them, false if the buffer filled first.
		// Stopped, it takes the events at the position too. heardAgain: only those of the tracks heard again in this
		// block, of a soloed-out or disabled one's every kind, of one muted by its button only the kinds its channel
		// sent (ChaseTrack::channelKinds), and the latest of those kinds whichever track has it. skipParameters: leave
		// out the registered and assignable parameters (a pending chase carried over by a new sequence, #2331).
		static void findChased(const MidiSequence& sequence, int64_t position, uint8_t chase, bool stopped,
			bool heardAgain = false, bool skipParameters = false) noexcept;
		// A chase of the tracks heard again in this block, unless a jump chases there anyway.
		static void chaseHeardAgain(
			const MidiSequence& sequence, int64_t position, uint8_t chase, bool stopped) noexcept;
		static void consider(ChaseScratch& scratch, const ChaseIndex& index, uint16_t track, int64_t position,
			uint8_t chase, bool stopped, bool skipParameters) noexcept;
		bool sendChased(const MidiSequence& sequence, uint32_t offset, graph::EventBuffer& out) noexcept;
		// Sends a chased note's expression, after its note-on: of each kind the last point since the note's start, if
		// none plays at the position and no event of the track's parts has changed it since (#1516). MIDI expressions
		// that a whole channel shares may be another note's, and come with the first note that has them. Control
		// changes and pitch bends as chase has them. Returns how many events that is; without out it only counts.
		static size_t chaseExpression(const MidiSequence& sequence, const RenderNote& note, int64_t position,
			uint8_t chase, uint32_t offset, graph::EventBuffer* out) noexcept;
		// Starts the notes that sound at a position; false if the buffer was full before it started them all.
		bool chaseNotes(
			const MidiSequence& sequence, int64_t position, uint32_t offset, graph::EventBuffer& out) noexcept;

		// A note on an output port that sounds: what routes its note-off and expression back to it, as its voices
		// are numbered above g_notes instead of by channel and pitch alone.
		struct RoutedNote
		{
			uint32_t output = 0;
			uint8_t pitch = 60;
			uint8_t channel = 0;
		};

		// What the audio thread hands the next block: see queueInjected, queueThru and queuePadsBegin.
		struct QueuedInput
		{
			enum class Kind : uint8_t
			{
				Injected,
				Direct,
				Mpe,
				Thru,
				ThruEvent,
				PadsBegin,
				PadEvent,
			};
			graph::ProcessEvent event{};
			uint64_t value = 0;   // Mpe: the setup; Thru: the port hash
			int64_t position = 0; // the project position of the device block that queues it
			Kind kind = Kind::Injected;
			bool on = false; // Thru
		};
		static constexpr size_t g_queued = 2048;
		rt::SpscQueue<QueuedInput> m_queued{g_queued};

		// The effects' plugin host, which the effects keep: before the sequences and slots that hold them, so it goes
		// after them. Their factory.
		MidiEffectHost m_host;
		std::shared_ptr<plugin::Factory> m_factory;
		rt::GenerationPublisher<MidiSequence> m_sequence;
		std::atomic<uint8_t> m_chase{0};                // MidiChase as flags
		std::array<int64_t, 2 * g_notes> m_ends{};      // where each sounding note ends
		std::array<uint16_t, 2 * g_notes> m_sounding{}; // the sounding notes, as channel * 128 + pitch, in order
		// Extra voices for notes on ports: equal channel and pitch on different outputs must not end one another.
		std::array<RoutedNote, g_notes> m_routed{};
		std::array<bool, g_notes> m_routedLive{};
		// Where the note that sounded last on each channel * 128 + pitch since playback jumped ended, or -1, for its
		// release phase (#1515).
		std::array<int64_t, g_notes> m_ended{};
		size_t m_soundingCount = 0;
		// What the notes in m_sounding are: key switches, and those that a layered instrument's source plays.
		std::bitset<2 * g_notes> m_keySwitches;
		std::bitset<2 * g_notes> m_layeredNotes;
		TransportJumps m_jumps;      // while stopped, its cursor is the position whose controller events were sent last
		uint64_t m_pass = 0;         // the current cycle pass, for play probability and velocity variance (#128)
		bool m_chaseNotes = false;   // whether the last jump has yet to chase the notes
		bool m_resetChase = false;   // a reset: do not chase controllers back into the first stopped block
		bool m_chasePending = false; // the last block left a chase still to send (ChaseScratch::sent < count)
		std::array<uint32_t, 2 * g_notes> m_chasedNotes{}; // while chasing: the notes to start, as indices into notes
		graph::EventBuffer m_input;
		graph::EventBuffer m_direct;                  // see direct
		graph::EventBuffer m_playedInput;             // see playedInput
		const MidiSequencer* m_layerSource = nullptr; // whose input m_layerPlayed and m_layerDirect hold
		LayerHolds m_layerPlayed;
		LayerHolds m_layerDirect;
		LayerHolds m_layerFed; // what m_fedBy played that went on here
		// The keys in m_layerFed whose notes the instrument ended, at a stop or as it went, before their note-offs.
		std::bitset<g_notes> m_fedEnded;
		// The pedals' values as m_fedBy left them, by MIDI channel and index in ControlBits, also while the lane mutes;
		// without a feeder as the source's parts in the layer's own sequence left them, for a feeder that comes later.
		std::array<std::array<uint32_t, 3>, 16> m_fedPedals{};
		const MidiSequencer* m_fedBy = nullptr;  // the MidiSequence::feeder of the last block
		bool m_fedMuted = false;                 // MidiSequence::feedMute muted where the last block ended
		bool m_layerMuted = false;               // MidiSequence::layerMuted of the last block
		std::array<uint16_t, 3> m_layerPedals{}; // MidiSequence::layerPedals of the last block
		std::shared_ptr<MidiSequencer> m_feeder; // command thread: MidiSequence::feeder while the layer needs it
		bool m_feeds = false;                    // it is one: the source sends the slots' output events to the layer
		bool m_takesQueued = true;               // takes its input from the queue (not the pre or feeder sequencer)
		graph::EventBuffer m_feedOut;            // what the feeder played in the block
		graph::EventBuffer m_feedEvents;         // its effects' parameter events
		graph::EventBuffer m_switches; // the output events of the sound slots its input's triggers selected, for layers
		std::shared_ptr<graph::EventBuffer> m_stripChase; // see stripChase
		std::shared_ptr<LiveControls> m_live;             // see liveControls
		ControlBits m_heldLive{};                         // see heldLive
		std::array<bool, g_notes> m_inputHeld{};          // notes its input sent a note-on for and no note-off since
		// Held notes of its input that a second note-on for their key had to end in a block without room: they end at
		// the start of the next block, unless something else ended them first. m_inputEnding: any of them.
		std::array<bool, g_notes> m_inputEnds{};
		bool m_inputEnding = false;
		// Hermode tuning of the input's notes: each held note's last offset in cents, its own tuning in semitones and
		// the last tuning value it was sent, all NaN or zero as it isn't held or hasn't sounded yet; the tuning events
		// waiting for their offset's Hermode calculation; and Baroque mode's offsets of the harmony before, by pitch.
		std::array<double, g_notes> m_liveHermode{};
		std::array<double, g_notes> m_liveHermodeOwn{};
		std::array<double, g_notes> m_liveHermodeLast{};
		std::array<bool, g_notes> m_liveTuningDirty{};
		std::array<uint32_t, g_notes> m_liveTuningOutput{};
		std::array<uint16_t, g_notes> m_liveTuningDirtyKeys{};
		size_t m_liveTuningDirtyCount = 0;
		std::array<double, 128> m_liveHermodePrevious{};
		std::array<bool, g_notes> m_thruDown{};          // the keys MIDI thru holds (thru)
		std::array<bool, size_t{16} * 3> m_thruPedals{}; // the pedals it holds, per channel (graph::holdsNotes)
		bool m_thruHolds = false;                        // any of them
		uint64_t m_thruPort = 0;                         // the source they come from (thru)
		// Notes the inserts above the divider played a note-on for and no note-off since, before the modifiers.
		std::array<bool, g_notes> m_inputPlayed{};
		// Where each note of its input went after the modifiers, as channel * 128 + pitch; g_notes: left out, or no
		// note-on came. It stays after the note-off, for the note's expression while it fades (forgetReleased).
		std::array<uint16_t, g_notes> m_inputTo{};
		std::array<uint32_t, g_notes> m_inputOutput{}; // destination of each input key's note-on, kept for its note-off
		std::array<bool, g_notes> m_inputDown{};       // the keys of its input, as channel * 128 + pitch, that are held
		std::array<uint16_t, g_notes> m_inputKeys{};   // how many held keys play each note, as channel * 128 + pitch
		uint64_t m_random = 0;                         // the random modifiers' seed for the next note of its input
		// The sound slot its input's remote triggers selected, -1 for none yet (the default slot plays), the channel
		// its on events went to, and without latch the slot again while the key that selected it is held, else -1.
		int m_inputSlot = -1;
		uint8_t m_inputSlotChannel = 0;
		int m_inputSlotHeld = -1;
		uint64_t m_inputSlotsSerial = 0; // the MidiSequence::slotsSerial they belong to
		// midi.inject's MPE input (injectMpe) and the setup it is for.
		midi::MpeInput m_injectedMpe;
		uint64_t m_injectedMpeSetup = 0;
		int8_t m_inputSlotTrack = -1;   // the MidiSequence::inputChannel they belong to
		uint8_t m_inputSlotTrigger = 0; // the channel of the trigger that selected the slot
		bool m_tookSlot = false;        // a sequencer for sends before the modifiers or a feeder: takeSlot ran
		// The add-on slots its input's remote triggers turned on and nothing turned off yet, by index, with the
		// channel their on events went to (#1667) and that of their trigger (#1718). ponytail: at most 16 at once, one
		// per group as a rule; one more sends no off events.
		struct InputAddOn
		{
			int slot = -1;
			uint8_t channel = 0;
			uint8_t trigger = 0;
		};
		std::array<InputAddOn, 16> m_inputAddOns{};
		size_t m_inputAddOnCount = 0;
		uint64_t m_instrument = 0; // playOn: where its notes went in the graph that runs

		// Command thread: the effect in each slot, the inserts' then the sends', while it plays.
		struct SlotEffect
		{
			std::string id;
			std::shared_ptr<MidiEffectInstance> effect;
			uint64_t serial = 0;
			uint64_t output = 0;                // sends: MidiSequence::sendOutputs
			std::string port;                   // sends: the port it plays to instead
			bool input = false;                 // inserts: above the divider
			uint8_t source = 0;                 // sends: where their events come from (setSequence)
			std::vector<midi::KeyChord> chords; // the chord generator's
		};
		std::array<SlotEffect, 2 * midi::g_effectSlots> m_slots;
		uint64_t m_effectSerial = 0;   // the last RunningEffect::serial given
		uint64_t m_sequenceSerial = 0; // the last MidiSequence::serial given
		// The articulation map's id and slots of the last sequence given, and its MidiSequence::slotsSerial.
		ObjectId m_mapId = 0;
		std::vector<SoundSlot> m_mapSlots;
		uint64_t m_slotsSerial = 0;
		double m_sampleRate = 0.0; // prepare's, for new effects; 0: not prepared yet
		uint32_t m_maxFrames = 0;
		// Audio thread: allocated by setSequence before the first sequence with effects.
		graph::EventBuffer m_own;      // the track's own events, for the effects
		graph::EventBuffer m_assigned; // assignExpression's, there once a sequence assigned a message
		std::array<std::bitset<128>, 16> m_assignedHeld{}; // the notes the input holds, by channel, for it
		graph::EventBuffer m_overdubbed;                   // see overdubbed
		// The latch buffer: the latest event of each assigned expression but poly pressure's, which is one key's.
		std::array<std::optional<graph::ProcessEvent>, g_pointExpressionNames.size()> m_latched{};
		std::atomic<bool> m_resetLatch{false};
		std::atomic<bool> m_resetRequested{false};
		bool m_playsLatched = false; // the parts' notes that start get them, in place of their own points
		graph::EventBuffer m_chainA; // what the effects play, in turns
		graph::EventBuffer m_chainB;
		// The block's parameter events for the effects (midi::g_effectEvents), which its automation sends among its
		// events in, and an effect's events in with its own of them.
		graph::EventBuffer m_effectEvents;
		graph::EventBuffer m_effectIn;
		// An effect's events in and its transport as the plugin API has them, and per slot, the inserts' then the
		// sends', what its effect played, whose SysEx bytes stay there until it plays again, and the serial of the
		// effect that fails its blocks there, and of the one that drops events there, 0 for none.
		plugin::EventList m_pluginIn;
		std::array<plugin::EventList, 2 * midi::g_effectSlots> m_pluginOut;
		std::vector<plugin::TransportSegment> m_pluginTransport;
		std::array<uint64_t, 2 * midi::g_effectSlots> m_failing{};
		std::array<uint64_t, 2 * midi::g_effectSlots> m_dropping{};
		plugin::EventList m_automatedIn; // the values the automation sent a new instance's slot last, and nothing out
		plugin::EventList m_automatedOut;
		uint64_t m_serial = 0; // the sequence it took last
		// The serials of the inserts that played, in order, of the effect each send slot played, 0 for none, and the
		// highest serial that played.
		std::array<uint64_t, midi::g_effectSlots> m_inserts{};
		size_t m_insertCount = 0;
		size_t m_inputCount = 0; // of them above the divider
		bool m_inputGo = false;  // one of those went: runInputEffects ends the notes they played (m_inputPlayed)
		std::array<uint64_t, midi::g_effectSlots> m_sends{};
		std::array<bool, midi::g_effectSlots> m_sendElsewhere{}; // those sends played to another instrument track
		uint64_t m_newest = 0;
		bool m_effects = false; // whether effects played: else the track's own events went to the output
		// Whether process plays registered and assignable controllers as control changes as it ends; the sequencer
		// of the sends before the modifiers leaves them for those sends' effects.
		bool m_expandsParameters = true;
		// Notes the inserts' output played a note-on for and no note-off since: with effects but no inserts, the
		// track's own events.
		std::array<bool, g_notes> m_insertsHeld{};
		std::array<graph::EventBuffer, 1 + midi::g_effectSlots> m_routedEffectHeld;
		// Per slot, the inserts' then the sends', the values the automation sent its effect's parameters last (NaN:
		// none), and the effect they were for.
		std::array<std::array<double, g_automated>, 2 * midi::g_effectSlots> m_automated{};
		std::array<const processors::BuiltinInfo*, 2 * midi::g_effectSlots> m_automatedEffect{};
		MidiChase m_chaseSetting;             // setChase's, for the sequencer of the sends before the modifiers
		std::shared_ptr<MidiSequencer> m_pre; // command thread: MidiSequence::pre while sends need it
		graph::EventBuffer m_preOut;          // audio thread: what it played in the block
		graph::EventBuffer m_none;            // nothing, for its events in
		// Per send slot, what it played in the block to another instrument track, and the notes it holds where it
		// plays (m_sendElsewhere): there or at the track's output.
		std::array<graph::EventBuffer, midi::g_effectSlots> m_sendOut;
		std::array<std::array<bool, g_notes>, midi::g_effectSlots> m_sendHeld{};
	};

	// What one of an instrument's sources holds there: the notes, by channel * 128 + pitch, and the pedals pressed at
	// least half (graph::endsNotes; the other controls of ControlBits are followed but not used).
	struct MidiHolds
	{
		std::array<bool, MidiSequencer::g_notes> notes{};
		ControlBits controls{};

		// An event of the source that arrives.
		void follow(const graph::ProcessEvent& event) noexcept;
		// Whether it holds the note or the pedal that the event ends.
		bool holds(const graph::ProcessEvent& event) const noexcept;
		// A jump or a stop puts the controls back to rest, except those that MIDI input holds (ControlReset).
		void rest(const ControlBits& live) noexcept;
	};

	// A MIDI send's way to another instrument track (graph::NodeKind::MidiSend): it outputs what the send's effect
	// played in the block (MidiSequencer::sendOutput), after the track's sequencer. A MIDI track's goes through a
	// ChannelStrip of its own, which silences it with the track. The instrument notes here what of it arrives and
	// still holds there, so that it ends the notes when the send goes (InstrumentChannel::releaseNotesOf).
	class MidiSendTap : public graph::Processor
	{
	public:
		// id: the send's ProcessEvent::send, unique in the engine; 0 for a send to a MIDI output port.
		MidiSendTap(std::shared_ptr<MidiSequencer> source, size_t slot, uint32_t id = 0);

		void process(const graph::ProcessContext& context) noexcept override;

		uint32_t id() const noexcept { return m_id; }
		// Audio thread, for the instrument it plays to.
		MidiHolds& held() noexcept { return m_held; }
		// The controls that its track's MIDI input holds and that reach the instrument.
		ControlBits live() const noexcept;
		// Audio thread: whether a note-on for the note, channel * 128 + pitch, arrived and no note-off since.
		bool holds(uint16_t index) const noexcept { return m_held.notes[index]; }
		void forget() noexcept { m_held = {}; }

	private:
		std::shared_ptr<MidiSequencer> m_source;
		size_t m_slot = 0;
		uint32_t m_id = 0;
		MidiHolds m_held;
	};

	// A drum sound's way to another instrument track (graph::NodeKind::SoundOutput): it outputs what the source
	// channel took out of its own output for the sound's output index (SoundPortEvents), after that channel's first
	// node, with the output index cleared, and remembers the notes it holds there, so that the instrument ends them
	// when the sound goes (InstrumentChannel::releaseNotesOf).
	class SoundTap : public graph::Processor
	{
	public:
		SoundTap(std::shared_ptr<const SoundPortEvents> source, uint32_t output);

		void process(const graph::ProcessContext& context) noexcept override;

		// Audio thread: whether a note-on for the note, channel * 128 + pitch, went through and no note-off since.
		bool holds(uint16_t index) const noexcept { return m_held[index]; }
		void forget() noexcept { m_held.fill(false); }

	private:
		std::shared_ptr<const SoundPortEvents> m_source;
		uint32_t m_output = 0;
		std::array<bool, MidiSequencer::g_notes> m_held{};
	};

	// An instrument track's channel: its own parts' events and those of the MIDI tracks routed to it, played by its
	// instrument (none: silence). When the transport stops, it ends every note the instrument still holds.
	class InstrumentChannel : public graph::Processor
	{
	public:
		// The audio engine gives each channel it makes a new serial, for MidiSequencer::playOn.
		InstrumentChannel(std::shared_ptr<MidiSequencer> sequencer, std::shared_ptr<graph::Processor> instrument,
			uint64_t serial = 0);

		void process(const graph::ProcessContext& context) noexcept override;
		// The instrument's latency: a plugin instrument reports it, a built-in one has none (#71, #73).
		uint32_t latency() const override { return m_instrument ? m_instrument->latency() : 0; }
		uint64_t settingsSerial() const noexcept override { return m_instrument ? m_instrument->settingsSerial() : 1; }

		uint64_t serial() const noexcept { return m_serial; }
		// Whether a built-in instrument plays here: an empty slot or an unknown id has none.
		bool hasInstrument() const noexcept { return m_instrument != nullptr; }
		// Audio thread: the next block ends held notes and resets controllers before playing new events.
		void reset() noexcept override { m_resetMidi.store(true, std::memory_order_release); }
		// Audio thread, at a chain's restart in the device's block, after it is claimed: the same for the instrument
		// and its sequencer, which a prefetch thread may have reset on a block that was thrown away (#3209).
		void resetMidi() noexcept override
		{
			m_sequencer->requestReset();
			m_resetMidi.store(true, std::memory_order_release);
		}

		// Command thread, before the graph compiles: the events of the channel's drum sounds that play on an
		// output of their own (SoundTap or MIDI output port) leave for those outputs here, before its own instrument
		// gets them (SoundPortEvents).
		void playsSoundPorts(std::shared_ptr<SoundPortEvents> sounds) { m_soundPorts = std::move(sounds); }
		// Command thread, before the graph compiles: the events its instrument gets leave for a MIDI output port
		// (the external instrument of an external instrument track). The channel stays over graph rebuilds, so the
		// audio thread reads it as an atomic.
		void playsToPort(bool on) noexcept { m_playsToPort.store(on, std::memory_order_relaxed); }

		// Command thread: the other tracks' MIDI sends that play here from the graph of that generation on.
		void playsSends(
			std::vector<std::shared_ptr<MidiSendTap>> sends, uint64_t generation, rt::BlockGenerations blocks);

		// The notes a MIDI track's connection delivered and that haven't ended, by channel * 128 + pitch.
		using PassedNotes = std::shared_ptr<const graph::RoutedMidiNotes>;

		// Audio thread, before the first block of the graph without a MIDI track that was routed here (removed or
		// rerouted), and before the sequencers' playOn: ends the notes that track delivered here. A note remains held
		// until the delay delivers its note-off, even after the sequencer let it go. The channel's own sequencer,
		// staying tracks, MIDI sends and drum sounds can keep the note sounding. A staying track must have played here
		// in the last graph. Its delivered notes are in passed, in the order of staying. The departed sequencer
		// forgets its notes.
		void releaseNotesOf(MidiSequencer& departed, const std::vector<std::shared_ptr<MidiSequencer>>& staying,
			const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends, const std::vector<PassedNotes>& passed = {},
			const std::vector<std::shared_ptr<SoundTap>>& stayingSounds = {},
			const PassedNotes& delivered = {}) noexcept;
		// The same for another track's MIDI send that played here and goes: the notes it holds here end.
		void releaseNotesOf(MidiSendTap& departed, const std::vector<std::shared_ptr<MidiSequencer>>& staying,
			const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends, const std::vector<PassedNotes>& passed = {},
			const std::vector<std::shared_ptr<SoundTap>>& stayingSounds = {}) noexcept;
		// And for a drum sound of another track that played here and goes: the notes its tap holds here end, except
		// those the staying tracks, sends and sounds hold.
		void releaseNotesOf(SoundTap& departed, const std::vector<std::shared_ptr<MidiSequencer>>& staying,
			const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends, const std::vector<PassedNotes>& passed = {},
			const std::vector<std::shared_ptr<SoundTap>>& stayingSounds = {}) noexcept;
		// And for the metronome's MIDI click, gone elsewhere or off (#747).
		void releaseNotesOf(metronome::Metronome& departed, const std::vector<std::shared_ptr<MidiSequencer>>& staying,
			const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends, const std::vector<PassedNotes>& passed = {},
			const std::vector<std::shared_ptr<SoundTap>>& stayingSounds = {}) noexcept;

		// Audio thread, after the block's process: the events its instrument got (midi.capture).
		const graph::EventBuffer& played() const noexcept { return m_events; }

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		// Ends the held notes that departed holds and no other source does.
		template <typename Departed> void release(const Departed& departed,
			const std::vector<std::shared_ptr<MidiSequencer>>& staying,
			const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends,
			const std::vector<std::shared_ptr<SoundTap>>& stayingSounds, const std::vector<PassedNotes>& passed,
			const PassedNotes& delivered = {}) noexcept;
		// Follows what each MIDI send that plays here holds, and all other sources together, through the block's
		// events, and leaves out the ends of a silenced send's notes and pedals that something else still holds
		// (ProcessEvent::endsSendOnly).
		void followHolds(const graph::ProcessContext& context) noexcept;

		struct Sends
		{
			std::vector<std::shared_ptr<MidiSendTap>> taps;
			uint64_t generation = 0;
		};

		std::shared_ptr<MidiSequencer> m_sequencer;
		std::shared_ptr<graph::Processor> m_instrument;
		uint64_t m_serial = 0;
		graph::EventBuffer m_events;
		std::shared_ptr<SoundPortEvents> m_soundPorts;       // see playsSoundPorts
		std::atomic<bool> m_playsToPort{false};              // see playsToPort
		std::array<bool, MidiSequencer::g_notes> m_held{};   // notes the instrument got a note-on for and no note-off
		std::array<bool, MidiSequencer::g_notes> m_ending{}; // held notes to end as soon as the buffer has room
		size_t m_endingCount = 0;                            // how many m_ending are set
		bool m_playing = false;                              // in the last block
		std::atomic<bool> m_resetMidi{false};
		ControlReset m_controls; // where the events left the pedals, modulation and pitch bend
		rt::GenerationPublisher<Sends> m_sends{std::make_unique<Sends>()}; // see playsSends
		MidiHolds m_others;     // what the sources that aren't MIDI sends hold
		TransportJumps m_jumps; // for followHolds
	};
}
