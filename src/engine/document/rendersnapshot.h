// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/fades.h"
#include "engine/document/document.h"
#include "engine/dsp/warp.h"
#include "engine/midi/hermode.h"
#include "engine/midi/modifiers.h"
#include "engine/midi/padvoices.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	struct RenderAutomationPoint
	{
		time::Samples position = 0;
		double value = 0.0; // in the target's unit; volume as a linear gain
		AutomationShape shape = AutomationShape::Linear;
		double curve = 0.0;
		// A gap from here to the next point (virgin territory, or after a terminator): the lane's static value, which
		// channelAutomation() gives it; a mute lane's has the mute button's value already. A MIDI lane without a static
		// value of the channel sends nothing there.
		bool gap = false;

		bool operator==(const RenderAutomationPoint& other) const
		{
			return position == other.position && value == other.value && shape == other.shape && curve == other.curve &&
				gap == other.gap;
		}
	};

	// A lane that plays: read-enabled and with points, and with gap points where it has gaps.
	struct RenderAutomationLane
	{
		AutomationTarget target;
		std::vector<RenderAutomationPoint> points; // sorted by position; points at one position in the order added
	};

	// Whether the lanes switch direct routing destinations.
	inline bool automatesDirectRoutes(const std::vector<RenderAutomationLane>& automation)
	{
		return std::any_of(automation.begin(), automation.end(),
			[](const RenderAutomationLane& lane) { return lane.target.type == AutomationTargetType::DirectRoute; });
	}

	struct RenderMedia
	{
		ObjectId id = 0;
		std::string path;
		double sampleRate = 48000.0;
		int channels = 2;
		time::Samples length = 0;
		// An audio event of a warped clip, or one that global transposition shifts (#1368), plays a media file of its
		// own, the event's id: path played through this warp map (dsp::WarpReader) with the algorithm and the pitch
		// map, from the event's start. Empty for a plain file.
		std::vector<dsp::WarpPoint> warp;
		dsp::StretchAlgorithm algorithm;
		std::vector<dsp::PitchPoint> pitch;
		std::vector<dsp::FormantPoint> formants;
		std::vector<dsp::GainPoint> gains;
	};

	// A clip of the project: its media file (an id of RenderSnapshot::media) and its fades, for auditioning it on its
	// own (audition.start). Not read on the audio thread.
	struct RenderClip
	{
		ObjectId id = 0;
		ObjectId media = 0;
		Fade fadeIn;
		Fade fadeOut;
	};

	// Where a channel's output goes: an index into RenderSnapshot::busses or RenderSnapshot::channels.
	struct RenderTarget
	{
		enum class Kind : uint8_t
		{
			None,
			Bus,
			Channel,
			SideChain, // the side-chain input of a plugin on the channel index (#74)
		};

		Kind kind = Kind::None;
		int index = -1;
		ObjectId plugin = 0; // SideChain: the plugin's slot, or the channel for its hosted instrument or its strip
		// SideChain: which of the plugin's side-chain inputs, or from g_stripSideChainInput on the strip's.
		uint32_t sideChainInput = 0;
	};

	// Where an audio event plays, in the project's samples, and its clip's frame at start, at the project's rate.
	struct RenderPlace
	{
		time::Samples start = 0;
		time::Samples end = 0;
		time::Samples frame = 0;
	};

	struct RenderAudioEvent
	{
		ObjectId id = 0;
		time::Samples start = 0;  // in the project's samples
		int media = -1;           // index into RenderSnapshot::media
		time::Samples offset = 0; // in the media file's sample frames
		time::Samples length = 0; // in the media file's sample frames
		float gain = 1.0f;        // the event volume, linear; negative for an inverted phase (AudioEvent::invertPhase)
		bool muted = false;
		Fade fadeIn; // fade lengths in the media file's sample frames
		Fade fadeOut;
		Fade clipFadeIn; // at the media file's start and end
		Fade clipFadeOut;
		Crossfade crossfade;                // only one that applies (crossfadeApplies)
		std::vector<GainPoint> volumeCurve; // in the media file's sample frames
		ObjectId front = 0;                 // frontOf: where events overlap, the highest plays
		int64_t rank = 0;                   // of events at the same front, the highest plays (AudioEvent::rank)
		// An event of a warped clip (RenderMedia::warp): where its clip's start and end play, in its media file's
		// frames, for the clip fades. Other events' clips start and end with their media files.
		time::Samples clipStart = 0;
		time::Samples clipEnd = 0;
		// What the event's audio part cuts off it at its start and end (#471), in its media file's frames: its own
		// fades there play on from where the cut leaves them.
		time::Samples cutStart = 0;
		time::Samples cutEnd = 0;
		// No auto fade at its start or end: it plays its clip from the start, or up to the end, where the file has
		// the fade (Clip::fadedIn and fadedOut).
		bool fadedIn = false;
		bool fadedOut = false;
		// Where that part ends, in the project's samples: the event plays no further.
		time::Samples partEnd = std::numeric_limits<time::Samples>::max();
		// In event.bounce's render, which has only the events bounced: where it plays among all of its track's.
		std::optional<RenderPlace> place = std::nullopt;
		// A repeat of an editor's Independent Track Loop (#146): it doesn't make the project any longer.
		bool repeated = false;
	};

	struct RenderNoteRoll
	{
		uint64_t seed = 0; // the part's and the note's draw seed (#128)
		double probability = 1.0;
		double velocityVariance = 0.0;
		midi::VelocityChain velocity{};
		// A layered instrument's layer (#1854): the MIDI 1.0 velocities its filter lets through, after that, and what
		// the modifiers of the layer's own channel do to them.
		int layerLow = 0;
		int layerHigh = 127;
		midi::VelocityChain layerVelocity{};
	};

	struct RenderNote
	{
		time::Samples start = 0;
		time::Samples end = 0;
		uint8_t pitch = 60;
		uint16_t velocity = 0; // on pass 0, and always while probability and velocity variance are their defaults
		uint8_t channel = 0;
		// An articulation map's key switch (#175): a jump sends the last one of its pitch before it, sounding or not.
		bool keySwitch = false;
		// Which of tuning (1), pressure (2) and brightness (4) the note has a point of at its start (#176): MPE's
		// initial value of the others comes before it (addInitialExpressions).
		uint8_t startsWith = 0;
		uint32_t output = 0; // 0 for the track, otherwise an index into soundOutputs plus one
		RenderNoteRoll roll{};
		// A sound slot's MIDI 2.0 note-on attribute (#1862): the orchestral articulation profile's classification and
		// 16-bit data, type 0 for none.
		uint8_t attributeType = 0;
		uint16_t attributeData = 0;
		// How far before the project's start a negative track delay would play the note, which plays there instead:
		// notes of one pitch held there keep the order of their times.
		time::Samples held = 0;
		// A repeat of an editor's Independent Track Loop (#719), which doesn't make the project any longer.
		bool repeated = false;
		bool layered = false; // as RenderController::layered
		// Audio thread: whether the note plays on a cycle pass, and with what velocity. Pass 0 is the first, so a
		// note drawing probability and velocity variance anew on each cycle lap changes between passes.
		bool playsOn(uint64_t pass, uint16_t& playedVelocity) const noexcept;
	};

	// A point of a note's per-note expression (#176), with the note's played pitch and channel.
	struct RenderExpression
	{
		time::Samples position = 0;
		uint8_t pitch = 60;
		uint8_t channel = 0;
		uint32_t type = plugin::expressionId(plugin::NoteExpression::Volume);
		double value = 0.0;
		uint32_t output = 0; // the note's output, as RenderNote::output
		// A point of the note's release phase (#1515): the note's RenderNote::end, after which it plays; else -1.
		time::Samples releaseOf = -1;
	};

	// RenderController::part of a sound slot's output events (#175): they are the track's, whichever part's note sent
	// them, so a chase limited to the parts under the position takes them too (#1521).
	inline constexpr int32_t g_soundSlotPart = -2;

	struct RenderController
	{
		time::Samples position = 0;
		ControllerType type = ControllerType::Control;
		// 0-127; a registered or assignable controller in a chase index: 0 to g_maxParameterNumber
		uint16_t number = 0;
		uint32_t value = 0;
		uint8_t channel = 0;
		std::vector<uint8_t> data; // SysEx
		int32_t part = -1;         // the index of its MIDI part in the channel's midiParts, or g_soundSlotPart
		uint32_t output = 0;       // poly pressure: the note's output, as RenderNote::output
		// The event ramps from the one before it on its lane (reference manual pp. 1181-1182): the snapshot adds
		// the values playback interpolates between them.
		bool ramp = false;
		double bend = 0.0;     // the ramp's curve, -1 to 1 (p. 1182)
		bool repeated = false; // as RenderNote::repeated
		bool layered = false;  // a layer's: from a part of its layered instrument's source, not one of its own
	};

	struct RenderPart
	{
		time::Samples start = 0;
		time::Samples end = 0; // or of the last note, with its release phase, that a track delay holds at the start
		ObjectId id = 0;
	};

	// A parameter a slot's plugin reported when the engine made it (document.h, PluginParameter), for the lanes the
	// channel's automation plays into the plugin (#70).
	struct RenderPluginParameter
	{
		uint32_t id = 0;
		double minimum = 0.0;
		double maximum = 1.0;
		double defaultValue = 0.0;
		double value = 0.0; // what the plugin had when it was made
		bool stepped = false;
		// Whether value is the plugin's own report; the automation then doesn't send it back (#70).
		bool fromPlugin = true;
		// Whether the plugin interpolates between consecutive parameter changes, so automation uses breakpoints.
		bool interpolates = false;
	};

	// A side-chain source of a slot (#74): a send from another channel into one of the plugin's side-chain inputs.
	struct RenderSideChainSource
	{
		uint32_t input = 0; // the plugin's side-chain input, 0 for its first
		int channel = -1;   // an index into RenderSnapshot::channels
		float gain = 0.0f;  // linear; 0 while the source is silent
		bool preFader = false;
	};

	// A plugin slot of a channel, as the engine makes and runs its plugin.
	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct RenderSlot
	{
		ObjectId id = 0;
		std::string plugin; // "<format>:<id>"
		bool bypass = false;
		bool active = true;
		bool preFader = true; // before the fader; false: after the fader and the channel's or bus's output
		std::map<uint32_t, double> parameters;             // the values set on top of its state
		std::shared_ptr<const std::vector<uint8_t>> state; // its state from a file, or none
		// The parameters the plugin reported when it was made, for plugins that aren't built in; a built-in plugin's
		// are in processors::builtin.h, which the automation reads.
		std::vector<RenderPluginParameter> parameterInfos;
		// A stereo output treated as two mono ones (#638): the indices in RenderSnapshot::channels of the two mono
		// channels the slot's left and right side are routed to, or -1 for none (the split off).
		int splitLeft = -1;
		int splitRight = -1;
		std::vector<RenderSideChainSource> sideChain; // its side-chain sources, in the order their sends add up
		// A hosted instrument's further output ports that returns play (RenderChannel::outputOf): the active ones.
		std::set<uint32_t> outputs;
		std::optional<bool> sideChainEnabled = std::nullopt;
	};

	// Whether a slot's stereo output is split into two mono ones, routed to two channels (#638).
	inline bool splitOutput(const RenderSlot& slot)
	{
		return slot.splitLeft >= 0 && slot.splitRight >= 0;
	}

	// The format of a slot's node in the graph: with the output split, at least stereo even on a mono channel, so
	// that both sides of the plugin's output reach their destinations.
	inline ChannelFormat slotNodeFormat(ChannelFormat channel, const RenderSlot& slot)
	{
		return splitOutput(slot) && channel == ChannelFormat::Mono ? ChannelFormat::Stereo : channel;
	}

	struct RenderBus
	{
		ObjectId id = 0;
		BusDirection direction = BusDirection::Output;
		ChannelFormat format = ChannelFormat::Stereo;
		std::vector<std::string> ports; // as in Bus
		int parent = -1;                // child busses: an index into RenderSnapshot::busses
		std::vector<int> parentChannels;
		bool mainMix = false;       // the default output
		double volume = 0.0;        // the fader, in dB
		ObjectId parentChannel = 0; // a group/effect parent's id; stays an id when a mixdown drops downstream channels
		ChannelSections sections = {};
		HardwareRouting directRouting = {};
		bool cue = false; // a cue mix: output to its ports only, without the automatic ports and bus controls
		// The strip parameters and direct routing switches its lanes play: read-enabled and with points (#2339).
		std::vector<RenderAutomationLane> automation;
		std::vector<RenderSlot> slots; // top-level output busses: the inserts (#2911), as RenderChannel::slots
		int cueSlot = 0;               // a cue mix's number, 1 to g_maxCueMixes, else 0
		// As RenderChannel::stripSideChain. NOLINTNEXTLINE(readability-redundant-member-init): see Bus::slots
		std::vector<RenderSideChainSource> stripSideChain = {};
	};

	// Whether a bus has a node of its own for what plays into it: its slots come after that, and the side-chain
	// sources of its strip meet the audio behind it.
	inline bool hasSource(const RenderBus& bus)
	{
		return !bus.slots.empty() || !bus.stripSideChain.empty();
	}

	// Whether a channel's or bus's strip modules have a node before its insert slots. Without pre-fader slots the
	// place makes no difference, and the fader's node plays them.
	template <typename Strip> bool stripBeforeInserts(const Strip& strip)
	{
		return strip.sections.stripPreInserts &&
			std::any_of(strip.slots.begin(), strip.slots.end(), [](const RenderSlot& slot) { return slot.preFader; });
	}

	// A send with a destination (graph::NodeKind::Send).
	struct RenderSend
	{
		int number = 0;      // 0 to 15, its index in Channel::sends
		int destination = 0; // an index into RenderSnapshot::channels
		float gain = 0.0f;   // linear; 0 while it is off or silenced
		bool preFader = false;
		int bus = -1;       // a group/effect child in RenderSnapshot::busses; destination is its parent channel's index
		double level = 1.0; // the static level as a linear gain, also while off
		bool on = false;
		double pan = 0.0;
		double panLeft = -1.0;
		double panRight = 1.0;
		StereoPanner stereo = StereoPanner::Balance;
		bool linkPan = false;
		Panner panner = Panner::None;
		// The plugin on the channel destination whose side-chain input it goes to (RenderTarget::plugin), or 0 (#74).
		ObjectId sideChain = 0;
		SurroundPan surround = {};   // its surround panner settings, when panner is Panner::Surround
		SpeakerStates speakers = {}; // that panner's speaker states, a linked send's from its channel
		uint32_t sideChainInput = 0; // which of the plugin's side-chain inputs sideChain means
	};

	// One of a channel's cue sends (#1865, graph::NodeKind::CueSend): a share of its audio before or after its fader,
	// into a cue mix's node, at a level and pan.
	struct RenderCueSend
	{
		int slot = 0;        // its index in Channel::cueSends, 0 to g_maxCueMixes - 1
		int destination = 0; // the index of its cue mix in RenderSnapshot::busses
		float gain = 0.0f;   // linear; 0 while it is off or silent
		bool preFader = false;
		double pan = 0.0;
		Panner panner = Panner::None;
		SurroundPan surround = {};   // its surround panner settings, when panner is Panner::Surround
		SpeakerStates speakers = {}; // that panner's speaker states
		// Its format converter, where the channel is wider than its cue mix (#188, p. 831): the cue send's own.
		FormatConverter converter;
	};

	// A chord or scale of the chord track from start (samples) on, until the next: its pitch classes, bit n for
	// pitch class n (C is 0).
	struct LiveHarmony
	{
		time::Samples start = 0;
		uint16_t classes = 0;
	};

	// What a note played into a track with a drum map plays (#882, reference manual pp. 1239-1240): through the I-notes
	// to the sound's pitch, then the sound's O-note on its channel, unless it is muted.
	struct LiveDrumNote
	{
		uint8_t key = 0;
		int8_t channel = -1; // 0-15, or -1 for the note's own (Any)
		bool mute = false;
		uint32_t output = 0; // the note's output, as RenderNote::output
	};

	// A configured direct routing destination of a channel (reference manual p. 493), active or not.
	struct RenderDirectRoute
	{
		int slot = 0; // 0 to 7, its index in the direct routing slots
		RenderTarget target;
		bool on = false;
	};

	// A modulator that plays (#187), with its connections that aren't bypassed.
	struct RenderModulator
	{
		Modulator modulator;
		std::vector<int64_t> triggers; // the starts of the notes that retrigger it, sorted; empty unless they do
		std::vector<RenderSideChainSource> sideChain; // its side-chain sources, input the port on its channel's node
	};

	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct RenderChannel
	{
		ObjectId id = 0;
		ObjectId track = 0;
		// Its track is the source track of an ADM object (p. 853): the Object Mode settings apply to the audio.
		bool objectMode = false;
		TrackType type = TrackType::Audio;
		ChannelFormat format = ChannelFormat::Stereo;
		int input = -1;      // the index of an input bus into RenderSnapshot::busses, or -1
		int busChannel = -1; // the one channel of that bus that a mono track takes, or -1 for the whole bus
		// An audio track that records another channel's audio or an output bus's, to record a downmix: what it plays
		// reaches the track's input from the graph, after the channel's fader (reference manual pp. 472-473).
		// Kind::None for none, and for an input bus, which input holds: only an output bus reaches the input from the
		// graph.
		RenderTarget inputMix;
		RenderTarget output; // the first direct routing slot
		// The active direct routing destinations after the fader and panner, in slot order; slot 1 is output.
		std::vector<RenderTarget> outputs;
		std::vector<RenderDirectRoute> directRoutes;
		std::string instrument; // instrument tracks: a built-in instrument's id or a plugin id, or empty
		std::map<uint32_t, double> instrumentParameters; // its parameters' static values that aren't the defaults
		// Instrument tracks whose instrument is a plugin (#73): the slot the engine hosts it in, keyed by the channel's
		// id; none for a built-in instrument.
		std::optional<RenderSlot> instrumentSlot;
		std::vector<RenderSideChainSource> stripSideChain; // of the strip's dynamics, input StripSideChain's
		bool stripFed = false; // an output, direct route or send of a channel goes into the strip's side-chain
		// A rack return that plays a further output of another channel's plugin instrument: that channel's index in
		// RenderSnapshot::channels, or -1, and the plugin's output port.
		int outputOf = -1;
		uint32_t outputPort = 0;
		double volume = 1.0;                        // the fader's static value, a linear gain
		double pan = 0.0;                           // the static pan, -1 to 1
		Panner panner = Panner::None;               // by its format and its destination's
		ChannelFormat panned = ChannelFormat::None; // what the panner puts out if it is wider (pannerOutput)
		FormatConverter converter;                  // when panner is Panner::Converter (#188)
		StereoPanner stereoPanner = StereoPanner::Balance;
		double panLeft = -1.0; // the combined panner's static positions
		double panRight = 1.0;
		bool panBypass = false;
		// The channel whose post-fader audio goes into the decoder's side-chain input, the head-locked signal (pp.
		// 861, 865): an index into RenderSnapshot::channels, or -1 for none.
		int decoderSideChain = -1;
		std::optional<int> midiVolume; // MIDI channels: CC 7 and CC 10 to send, 0 to 127
		std::optional<int> midiPan;
		std::optional<int> program; // MIDI channels and external instruments: the program change, after bank if set
		std::optional<int> bank;
		uint8_t midiChannel = 0;    // MIDI channels: the MIDI channel the above go out on, 0 to 15 (Any: 0)
		std::string midiOutputPort; // MIDI channels: the MIDI output port they play to (Channel::midiPort), or empty
		std::string device; // MIDI channels: the MIDI device they name (Channel::device), whose output they may play to
		int8_t inputChannel = -1;  // MIDI channels: the one the events played into it go out on, -1 (Any) for theirs
		midi::Modifiers modifiers; // MIDI and instrument channels: notes has them applied, live notes get them
		midi::HmtType hmtType = midi::HmtType::None; // Hermode tuning: the project's type and depth
		int hmtDepth = 100;
		bool expressionBypass = false; // MIDI and instrument channels: the notes play without their expression (#1513)
		// MIDI and instrument channels: NoteExpressionSetup's recordMidi, overdub and latchBuffer (#1515).
		bool expressesMidi = false;
		bool overdubsExpression = false;
		bool latchesExpression = false;
		// MIDI and instrument channels: the input assignment of each expression, by plugin::NoteExpression (#1513).
		std::array<ExpressionInput, g_pointExpressionNames.size()> expressionInputs;
		midi::EffectRack midiInserts; // MIDI and instrument channels: the effects their sequencer runs
		midi::EffectRack midiSends;
		// MIDI and instrument channels: where each MIDI send's effect plays, an instrument channel's index, or -1 for
		// the track's own output, or -2 for a MIDI output port (EffectSlot::port).
		std::array<int, midi::g_effectSlots> midiSendOutputs{-1, -1, -1, -1};
		// MIDI and instrument channels whose MIDI sends play before modifiers that change notes: the notes of their
		// parts without the track's MIDI modifiers, sorted as notes, and their expression points, sorted as
		// expressions; empty otherwise.
		std::vector<RenderNote> preNotes;
		std::vector<RenderExpression> preExpressions;
		// Those channels: their controller events as the parts play them without the modifiers, whose poly pressure
		// presses the keys of preNotes, sorted as controllers (preCompiled); empty and false otherwise.
		std::vector<RenderController> preControllers;
		bool preCompiled = false;
		// MIDI and instrument channels: the rules of their input transformer's modules that are on, the track's or
		// the project's, in order; empty for none.
		std::vector<midi::LogicalRules> inputTransformer;
		// MIDI and instrument channels: Live Input (#933, reference manual p. 1338), the chord track's chords or
		// scales that the notes played into the track move to, the nearest note of the one playing at the transport
		// position; empty for none.
		std::vector<LiveHarmony> liveInput;
		// MIDI and instrument channels: the track's articulation map (#175), whose remote triggers select the sound
		// slot of the notes played into the track; without slots for none.
		ArticulationMap articulations;
		// MIDI and instrument channels with a drum map: what each note played into the track plays, by its pitch (128
		// of them), then what each sound plays, by the sound's pitch (128 more, for midi.inject drumSounds); empty
		// without one.
		std::vector<LiveDrumNote> drumInput;
		// MIDI and instrument channels with a drum map: what its sounds play to instead of the channel's output
		// (DrumSound::output, reference manual p. 1238): a MIDI output port by its key (backend/out/id), or an
		// instrument track's channel as a decimal id. Notes keep their output through pitch and channel changes.
		std::vector<std::string> soundOutputs;
		bool monitor = false; // the monitor and record enable buttons
		bool recordEnable = false;
		bool latencyCompensation = false;
		// The track's delay (Channel::delay) in samples, which the positions of audioEvents, notes, controllers,
		// expressions and midiParts have in them; 0 on a frozen track, whose freeze file has it.
		time::Samples delay = 0;
		// MIDI and instrument channels that record while they write automation: the controllers whose input goes to
		// an automation track instead of the MIDI part (CC Automation Setup, reference manual p. 1184).
		std::bitset<128> controllersToAutomation;
		// MIDI and instrument tracks: they play what comes from all MIDI inputs (MIDI thru), since they monitor or
		// are record-enabled and their MIDI input is all MIDI inputs.
		bool midiThru = false;
		// The same for a single MIDI input port: chordPadPortHash of its key, or 0 (#641).
		uint64_t midiPort = 0;
		// MIDI and instrument tracks whose MIDI input is the chord pads, and that monitor or are record-enabled: they
		// play the chord pads (#1089).
		bool padThru = false;
		int padPlayer = -1; // the chord pads' player whose track it is, or -1 for the selected one
		// A layered instrument's layer (#1854): the index of its source's channel, whose input it plays through layer's
		// filter, or -1 for none, also while the source's mute button or its disabled track silences the layers.
		int layerOf = -1;
		InstrumentLayer layer;
		// A layer that the source's mute button or its disabled track silences: what the source's parts hold on it
		// ends.
		bool layerMuted = false;
		// The pedals that the source's automation lanes play on such a layer, where it has no lane of its own for them:
		// CC 64, 66 and 69, one bit per MIDI channel. None while layerMuted, which lets go of those that were played.
		std::array<uint16_t, 3> layerPedals = {};
		// Such a layer whose source has MIDI inserts for its parts or a mute lane that plays: the source's parts,
		// modifiers and inserts as a channel of their own, later by the layer's delay too, whose notes and controllers
		// pass layer's filter as they play. Its automation is the source's mute lane. Else the parts are in the
		// layer's own notes and controllers.
		std::shared_ptr<const RenderChannel> layerFeed;
		std::vector<RenderModulator> modulators; // in the order they run
		// Muted, silenced by another channel's solo, or on a disabled track: outputs silence. A quiet MIDI channel
		// has no notes or controllers, and a disabled track no events or parts.
		bool silent = false;
		// Silenced by another channel's solo or on a disabled track: silent but for the mute button. Its strips output
		// silence (ChannelStrip), which stays on through every switch between the mute button and mute automation.
		bool quiet = false;
		// Its mute button mutes it (no mute automation plays): it is the static value of the channel's mute lane
		// (channelAutomation), so the fader mutes it, and pre-fader sends follow it with the user setting
		// audio.mutePreSends.
		bool muted = false;
		bool listen = false; // also plays on the monitoring bus, after its fader (graph::NodeKind::ListenBus)
		AutoFades autoFades; // audio tracks: their own settings or the project's
		std::vector<RenderAudioEvent> audioEvents; // sorted by start
		std::vector<RenderNote> notes;             // sorted by start, key switches first, then pitch
		// A MIDI channel that solo silences, its notes when Hermode tuning analyzes them (#3375): they don't play.
		std::vector<RenderNote> analysisNotes;
		std::vector<RenderController> controllers;    // sorted by position
		std::vector<RenderExpression> expressions;    // the notes' points that lie within them, sorted by position
		std::vector<RenderPart> midiParts;            // sorted by start
		std::vector<RenderAutomationLane> automation; // in the order of the lanes' ids
		std::vector<RenderSlot> slots;                // from top to bottom
		ChannelSections sections;                     // the strip's sections before the fader
		std::vector<RenderSend> sends;                // those with a destination, by number
		std::vector<RenderCueSend> cueSends;          // those whose cue mix exists, by slot
		// The media files a sampler (#180) or a drum machine (#182) plays, by slot: the sampler's one, the drum
		// machine's pads; empty for none.
		std::vector<std::string> samples;
	};

	// Whether direct routing automation plays on the channel: every configured destination then goes through a gate
	// (graph::NodeKind::DirectRoute) that the switches' curves open and close without a graph rebuild.
	inline bool switchesDirectRoutes(const RenderChannel& channel)
	{
		return !channel.directRoutes.empty() && automatesDirectRoutes(channel.automation);
	}

	// Whether an audio track plays its clips through a ClipPlayer node of its own: a feed into its input or a
	// modulator's side-chain reaches its first node, whose latency the clips would otherwise play ahead of (#3186,
	// #3224).
	inline bool needsClipPlayer(const RenderChannel& channel)
	{
		if (channel.type != TrackType::Audio)
			return false;
		if (channel.inputMix.kind != RenderTarget::Kind::None)
			return true;
		return std::any_of(channel.modulators.begin(), channel.modulators.end(),
			[](const RenderModulator& modulator) { return !modulator.sideChain.empty(); });
	}

	// What a channel node puts out: the channel's format, or its panner's if that is wider: stereo with a mono
	// channel's onto a stereo destination, or the destination's format with the surround panner.
	inline ChannelFormat channelOutputFormat(const RenderChannel& channel)
	{
		return channel.panned == ChannelFormat::None ? channel.format : channel.panned;
	}

	// A channel volume in dB as a linear gain; the fader's bottom, g_minChannelVolume, is silence.
	double volumeGain(double decibels);

	// Combine Automation of VCA and Linked Channels (reference manual p. 516): the volume curve a channel plays
	// with VCA faders that control it, each's volume automation that plays or else its static volume, multiplied
	// as compile plays them. Positions in samples, linear gains, no gaps (they play the static volumes). Empty if
	// none has volume automation that plays.
	std::vector<RenderAutomationPoint> volumeWithVca(
		const Project& project, ObjectId channel, const std::vector<ObjectId>& vcas);

	// The chord pads' remote keys (#174, reference manual p. 1386): per MIDI note, the pitches that a MIDI input's note
	// there plays instead while the pad remote control is active; keys with none play themselves.
	struct ChordPadKeys
	{
		static constexpr size_t g_maxPitches = 8;
		static constexpr size_t g_maxPlayers = 8; // the chord pads' players (#1089)
		bool active = false;
		uint8_t start = 36; // the remote range, which Filter Notes keeps from playing itself
		uint8_t end = 47;
		bool latch = false;
		bool filter = false;
		midi::PadOverlap overlap = midi::PadOverlap::HoldFirst;
		bool output = true; // Chord Pad Output Mode: the pads play into the tracks of all MIDI inputs too
		// The chord modifiers' remote keys (p. 1387), while they are active: previous and next voicing, fewer and more
		// tensions, transpose down and up. They play nothing; the command thread applies them (chordPads.remoteInput).
		bool modifiers = false;
		std::array<uint8_t, 6> modifierKeys{};
		// The MIDI input that the remote keys come from (p. 1386), chordPadPortHash of its midi.portSettings key such
		// as "dummy/in/Keys"; 0 for all inputs that belong to all MIDI inputs.
		uint64_t portHash = 0;
		// Snap Playback to Musical Grid (p. 1349): the grid in ticks, the quantize grid's; 0 while it's off.
		int64_t snapTicks = 0;
		// The pattern player mode (pp. 1379-1380): the pattern the pads' chords play while it's on.
		midi::PadPatternSteps pattern;
		// The sections player mode (pp. 1381-1385, 1389): its remote keys (255 for none), as ChordPads has them.
		bool sections = false;
		std::array<uint8_t, 5> sectionKeys{};
		std::array<uint8_t, 5> subsectionKeys{};
		std::array<uint8_t, 5> subsectionSections{};
		std::array<int16_t, 5> subsectionOffsets{};
		uint8_t sectionPlay = 0; // 0 sections, 1 chordPads, 2 combination
		bool latchPads = false;
		bool spread = false;
		std::array<bool, 5> mutedSections{};
		std::array<uint8_t, 3> playerKeys{}; // previous, next, mute player
		// What moves all pads' voicings, tensions and transposition (p. 1387): 0 nothing, 1 channel pressure, 2 pitch
		// bend, 3 a controller of controlNumbers.
		std::array<uint8_t, 3> controlSources{};
		std::array<uint8_t, 3> controlNumbers{};
		// Per player and key, as the player voices the pad's chord. The selected player and those with a track play
		// (players, a bit per player).
		std::array<std::array<uint8_t, 128>, g_maxPlayers> counts{};
		std::array<std::array<std::array<uint8_t, g_maxPitches>, 128>, g_maxPlayers> pitches{};
		uint8_t players = 1;
		uint8_t selected = 0;
	};

	// A MIDI port's key (backend/in/id) as ChordPadKeys::portHash has it: FNV-1a, 0 for none.
	inline uint64_t chordPadPortHash(const std::string& key)
	{
		if (key.empty())
			return 0;
		uint64_t hash = 14695981039346656037ULL;
		for (const char letter : key)
			hash = (hash ^ static_cast<unsigned char>(letter)) * 1099511628211ULL;
		return hash == 0 ? 1 : hash;
	}

	// A VCA fader (docs/features/link-groups.md), whose meter shows the sum of the audio channels it controls, also
	// through nested VCA faders: their indices into RenderSnapshot::channels.
	struct RenderVca
	{
		ObjectId id = 0; // its channel
		std::vector<int> channels;
	};

	// What the audio thread needs from the project, compiled by the command thread after every change and handed
	// over with rt::SnapshotPublisher. Objects refer to each other by index and every position is in the project's
	// samples, so the audio thread never looks anything up. Immutable once published.
	struct RenderSnapshot
	{
		uint64_t revision = 0; // counts the snapshots compiled for an engine
		uint64_t opened = 0; // the open project (ProjectModel::openedRevision): another one when a project replaces it
		double sampleRate = 48000.0;
		time::TempoMap tempo{120.0}; // for processors that follow the tempo, e.g. a synced delay
		time::SignatureMap signatures;
		metronome::MetronomeSettings metronome;
		time::FrameRate frameRate = time::g_fps25; // the project setup's, for MIDI timecode (SyncOutput)
		double startTime = 0.0;                    // the project setup's: the time at the project start, in seconds
		PanLaw panLaw = PanLaw::Minus3;
		double maxVolume = 6.0;               // dB
		std::string recordBitDepth = "int24"; // the project's, for audio.get; not read on the audio thread
		std::vector<RenderBus> busses;
		std::vector<RenderMedia> media;
		std::vector<RenderClip> clips;
		std::vector<RenderChannel> channels; // in track order
		std::vector<RenderVca> vcas;         // every VCA fader, in track order
		// The volume lanes that play, by channel, as the faders show them: without the VCA faders' curves, which the
		// channels' lanes have in them. Not read on the audio thread.
		std::vector<std::pair<ObjectId, RenderAutomationLane>> faders;
		// What arranger mode plays (#167); shared with the cue thread.
		std::shared_ptr<const ArrangerPlan> arranger = std::make_shared<const ArrangerPlan>();
		ChordPadKeys chordPadKeys;
	};

	// Moves audio events later by so many samples, or earlier if it is negative.
	void moveAudio(std::vector<RenderAudioEvent>& events, time::Samples by);

	// Calls visit(owner, slot) for every insert slot, the channels' and then the output busses': owner is the id of
	// the channel or bus the slot is on.
	template <typename Visit> void forEachSlot(const RenderSnapshot& snapshot, const Visit& visit)
	{
		for (const RenderChannel& channel : snapshot.channels)
			for (const RenderSlot& slot : channel.slots)
				visit(channel.id, slot);
		for (const RenderBus& bus : snapshot.busses)
			for (const RenderSlot& slot : bus.slots)
				visit(bus.id, slot);
	}

	// previous is the snapshot published before: its arranger plan stays if the new one plays the same, since the
	// transport finds its place again in every new plan. opened identifies the project (RenderSnapshot::opened). The
	// MIDI tracks in unsilenced play although other channels are soloed, without what they play into being heard for
	// it. liveFaders gives tracks whose faders temporarily use a live value in dB while a write waits for audio.
	std::unique_ptr<const RenderSnapshot> compile(const Project& project, uint64_t revision,
		const RenderSnapshot* previous = nullptr, uint64_t opened = 0, const std::set<ObjectId>& unsilenced = {},
		const std::map<ObjectId, double>& liveFaders = {});

	// The arranger plan of a project: its arranger events and the active chain's steps in samples (arranger.cpp).
	ArrangerPlan arrangerPlan(const Project& project);
}
