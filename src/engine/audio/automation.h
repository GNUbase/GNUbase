// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/downmix.h"
#include "engine/audio/heardagain.h"
#include "engine/audio/hrtf.h"
#include "engine/audio/meters.h"
#include "engine/audio/modulation.h"
#include "engine/audio/stripsections.h"
#include "engine/audio/transporthistory.h"
#include "engine/audio/transportjumps.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/stripparameters.h"
#include "engine/graph/graph.h"
#include "engine/graph/processor.h"
#include "platform/rt/snapshotpublisher.h"

#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

// Automation playback (#120): the audio thread turns a channel's automation curves into parameter events for each
// block, at their sample offsets, and the channel's fader and source processor play them.
namespace gnubase::engine
{
	class HeadTracking;
	class InstrumentChannel;
	class MidiSequencer;

	// Ramps are played in steps of this many frames, counted from the point where the ramp starts: the fader glides
	// along curves in straight pieces of this length (and along straight ramps exactly), instrument parameters get
	// their value at each of these frames, and MIDI controllers get theirs where their MIDI 1.0 value changes.
	inline constexpr uint32_t g_automationInterval = 64;
	// Send level, On and pre/post events and the direct routing switches travel with the fader's events, below the
	// strip's parameter ids.
	inline constexpr uint32_t g_sendEvents = 128;
	inline constexpr size_t g_directRouteControls = 3 * g_maxSends; // the first of the switches' controls, per slot
	inline constexpr size_t g_sendControls = g_directRouteControls + g_maxDirectRoutes;

	// From 0 to 1 as x goes from 0 to 1, bent by curve (-1 to 1): how a curve segment of automation ramps (see
	// AutomationShape::Curve). (1 - e^(-kx)) / (1 - e^(-k)) with k = 6 * curve.
	double automationBend(double x, double curve);
	// The curve, from -1 to 1, whose automationBend(0.5, curve) is middle, or the strongest bend towards it.
	double automationCurveAt(double middle);

	// How long the fader glides to a new static value, e.g. when the volume is set during playback, so it doesn't
	// click: 5 ms.
	inline constexpr double g_faderSmoothing = 0.005;

	// One parameter's automation as the audio thread plays it.
	struct PlayedLane
	{
		enum class Kind : uint8_t
		{
			Fader,      // parameter events for the channel's fader, which glides along ramps
			Instrument, // parameter events for the channel's instrument, which jumps to each value
			Plugin,     // parameter events for the plugin in one of the channel's slots, which jumps to each value
			Strip,      // parameter events for the strip's sections (g_stripEvents), with the fader's events
			Midi,       // MIDI controller events for the channel's source
			Program, // a MIDI channel's program change (parameter) for its source; its static value is the bank or -1
			MidiEffect, // parameter events for the MIDI effects its source runs (midi::g_effectEvents)
		};

		AutomationTarget target;
		Kind kind = Kind::Fader;
		uint32_t parameter = 0;   // Fader, Instrument, Plugin and Strip: the events' parameter id
		double staticValue = 0.0; // the value without points
		double minimum = 0.0;     // values are kept in this range
		double maximum = 1.0;
		std::vector<RenderAutomationPoint> points; // sorted by position; none: the static value
		// A fader lane whose static value changed while it has no points: it glides there over g_faderSmoothing.
		// Not compared: it only says how the new value arrives.
		bool smooth = false;
		// A program lane and a MIDI lane: the revision of the automation that first had it as it is, set by
		// AutomationPlayer::setAutomation. Other new automation doesn't send the value of one without points again,
		// which would override a part's own program change or controller. Not compared.
		uint64_t revision = 0;
		// A MIDI lane with points whose revision is new: the points of the lane it replaced, if any. Where its value
		// differs from theirs, it is the lane's new value there, not one set again (AutomationPlayer::play's
		// sentAgain). Not compared. The initializer lets PlayedLane{...} leave it out without GCC's and Clang's
		// -Wmissing-field-initializers, like the members above with default values.
		// NOLINTNEXTLINE(readability-redundant-member-init): see above
		std::vector<RenderAutomationPoint> replaced = {};
		// A MIDI lane that plays side by side with others of its target (channelAutomation): it sends every point it
		// arrives at, also one that repeats its value or that a gap follows, since another lane may have changed the
		// controller in between; at a start, a locate or a jump only the one whose latest point lies latest sends its
		// value there, also in a gap after its points. Not compared.
		bool shared = false;
		// A plugin lane whose static value is the plugin's own report, not a value the host set: it must not be sent
		// back to the plugin it came from, and its changing report must not re-send the channel's lanes (#70).
		bool reported = false;
		// A plugin lane whose plugin interpolates between parameter changes (Params::paramChangesInterpolated, VST3):
		// its ramps go out as breakpoints with the segment's start and end, not as sampled values.
		bool interpolates = false;
		// An Instrument lane of a hosted plugin instrument, not a built-in one: its curves are sampled every
		// plugin::g_minParameterSubBlock frames like a slot lane's, and it interpolates when its plugin does.
		bool hostedInstrument = false;

		bool operator==(const PlayedLane& other) const;
		// Whether its target glides along ramps, frame by frame: the fader's parameters, the surround panner's and the
		// pre gain. The others get the value of every g_automationInterval frame.
		bool glides() const;
	};

	// What a channel's automation plays, compiled by the command thread: a lane for the fader's volume, pan and mute
	// (whose static value is the mute button, so that switching between the button and mute automation is one change
	// of the fader's mute; on MIDI tracks the mute lane alone, which mutes the track's events, see ChannelStrip), for
	// each of the instrument's parameters, for each parameter of the strip's sections (the pre gain as a linear gain)
	// and for each parameter of the built-in plugins in its slots (their static values are those set, else those of
	// the plugin's state, else the defaults; these lanes are the only way static values reach built-in plugins), with
	// or without points, so that they return to their static values when their automation goes; and a lane for each
	// MIDI controller with points.
	struct ChannelAutomation
	{
		uint64_t revision = 0; // set by AutomationPlayer::setAutomation
		// The revision of the automation that first had its instrument, lanes and silent as they are, set by
		// AutomationPlayer::setAutomation: automation that changes only quiet sends no value again.
		uint64_t content = 0;
		// The generation of the first graph that plays it (graph::TransportBlock::generation).
		uint64_t generation = 0;
		std::bitset<g_sendControls> readingSends;
		std::string instrument; // a new instrument gets every value again
		std::vector<PlayedLane> lanes;
		// A silent MIDI track's (muted, soloed out or disabled): its program and MIDI lanes send nothing, so it doesn't
		// change the instrument that other tracks play. They stay, so that once it is heard again only what changed
		// meanwhile goes out.
		bool silent = false;
		// A MIDI track silent because it is soloed out or disabled (RenderChannel::quiet), not only by its mute
		// button, or an instrument track that is soloed out or disabled: a MIDI track's or a disabled track's parts
		// aren't in the snapshot, so they are chased once it is heard again after playback moved or ran meanwhile.
		bool quiet = false;
		// A MIDI track that its mute button mutes (RenderChannel::muted): its instrument leaves it out of its chase in
		// the blocks that play this automation (AutomationPlayer::buttonMuted). The mute lane's static value has it.
		bool buttonMuted = false;
		// The track's modulators and the lanes they move, and what plays them, kept from the automation before
		// (AutomationPlayer::setAutomation): none until a channel has modulators.
		ModulationPlan modulation;
		std::shared_ptr<ModulationPlayer> modulator;

		bool sameContent(const ChannelAutomation& other) const
		{
			return instrument == other.instrument && lanes == other.lanes && readingSends == other.readingSends &&
				silent == other.silent && quiet == other.quiet && buttonMuted == other.buttonMuted &&
				modulation == other.modulation;
		}
	};

	// What a channel's automation plays: the fader's, the instrument's and the slots' built-in plugins' parameters
	// with their static values or curves, a MIDI channel's program (with its bank) and volume and pan as controllers 7
	// and 10 on its MIDI channel (RenderChannel::midiChannel) when it has them, and the MIDI controllers that have
	// curves. maxVolume is the project's, in dB.
	std::unique_ptr<ChannelAutomation> channelAutomation(const RenderChannel& channel, double maxVolume);

	// What an input or output bus's automation plays (#2339): a lane for its volume, for each parameter of its strip's
	// sections and for each direct routing switch (#108), with the bus's settings as static values and the points of
	// its lanes, and one for each parameter of the plugins in its slots (#2911), which have static values only.
	// maxVolume is the project's, in dB.
	std::unique_ptr<ChannelAutomation> busAutomation(const RenderBus& bus, double maxVolume);

	// The instrument parameters that a channel's automation lanes and modulators target. A drum machine's pads (#182)
	// have lanes for these alone; their other values come with its samples (processors::DrumMachine::setPadValues).
	std::set<uint32_t> automatedInstrumentParameters(const RenderChannel& channel);

	// The value of a curve at a project position (see AutomationLane): before the first point its value, after the
	// last one its value, and where several points share a position the last one's.
	double automationValue(const std::vector<RenderAutomationPoint>& points, int64_t position);

	// How many frames after the transport the audio that a channel's automation applies to arrives where the automation
	// is applied (#71): the path latency up to the processor that takes the lane's events.
	struct AutomationDelays
	{
		uint32_t frames = 0;  // of the block, for which the others are looked up; needed while any of them isn't 0
		uint32_t pre = 0;     // the strip's pre section
		uint32_t strip = 0;   // its other sections, the strip's modules
		uint32_t limiter = 0; // what the limiter's look-ahead adds for the modules after it in order
		StripOrder order = g_stripOrder;
		uint32_t fader = 0;                       // the fader, the panner, the mute and the sends
		std::array<uint32_t, g_maxSlots> slots{}; // the plugins in the slots, by the slot's index in the program
		uint32_t instrument = 0; // the instrument's input, also for the MIDI events its track plays into it

		// The delay of a lane, on a plugin lane that of the slot at index slot.
		uint32_t of(const PlayedLane& lane, size_t slot) const noexcept;
		// That of a section parameter (StripParameter) but the surround panner's.
		uint32_t section(uint32_t parameter) const noexcept;
		bool operator==(const AutomationDelays& other) const noexcept; // but for frames
	};

	// Turns a channel's automation into events, block by block. While stopped, every parameter takes its value at
	// the cursor; while playing, each segment of the transport block plays its part of the curves: steps at their
	// sample, ramps as gliding fader events or as the value every g_automationInterval frames. A start, a locate, a
	// cycle jump, new automation and a new source processor set every value at the frame where they happen, so
	// playback is right from any position on; new automation sends a program, or a MIDI controller without points,
	// only when it changed (PlayedLane::revision), and the controllers with a new program.
	class AutomationPlayer
	{
	public:
		AutomationPlayer();

		// The phases that reach a late instrument input, after play() has added the current block to the history.
		graph::TransportBlock instrumentTransport(const graph::TransportBlock& transport, uint32_t delay,
			uint32_t frames, double sampleRate,
			std::array<graph::TransportSegment, TransportHistory::g_capacity>& segments) const noexcept;

		// Command thread: what to play from the next block of its graph on (ChannelAutomation::generation). Gives it
		// the next revision. blocks: the graphs a block may still run, which keep theirs.
		void setAutomation(std::unique_ptr<ChannelAutomation> automation, rt::BlockGenerations blocks = {});

		// Command thread: the automation last set.
		const ChannelAutomation& latest() const { return m_automation.latest(); }

		// Command thread: a flag that play raises for the block in which a silent MIDI track, or a quiet instrument
		// track, is heard again after playback started, located, jumped or stopped somewhere else while it wasn't
		// heard, or after it played while the track was soloed out or disabled, and lowers in every other block. The
		// sequencer that chases the track's parts (ChaseTrack::heardAgain), which runs after it in the block, chases
		// them there, after the program, MIDI volume and pan that play sends again.
		std::shared_ptr<const std::atomic<HeardAgain>> heardAgain() const { return m_heardAgain; }
		// Audio thread, after play: how the track is heard again in this block.
		HeardAgain heardNow() const noexcept { return m_heardAgain->load(std::memory_order_relaxed); }
		// Audio thread, after play: whether the automation of this block is a soloed-out or disabled track's
		// (ChannelAutomation::quiet). It can differ for a block from the graph's silent strips.
		bool quietNow() const noexcept { return m_quiet; }
		bool readsSend(size_t control) const noexcept
		{
			return (m_readingSends.load(std::memory_order_relaxed) >> control & 1U) != 0;
		}
		// Command thread: a flag that play sets in every block to whether the automation it plays mutes a MIDI track by
		// its button (ChannelAutomation::buttonMuted). The instrument that chases the track (ChaseTrack::buttonMuted),
		// which runs after it in the block, leaves the track out of its chase while it is set: a mute button change
		// takes effect there with the automation that mutes the track's strip, not with the instrument's sequence.
		std::shared_ptr<const std::atomic<bool>> buttonMuted() const { return m_buttonMuted; }

		// Audio thread: adds the block's events for the fader to fader, those for the plugins in the slots to plugins
		// with the slot's index in slots as their key, and the others to source. processors are the source processor
		// and the slots' plugins, top to bottom (only compared, to send every value again to new ones), and slots the
		// slots' ids in the same order: those of the program that plays, which may be older or newer than the
		// automation, so plugin lanes whose slot isn't in it are left out. midiOutput is that program's MIDI
		// destination channel (0 for none): rerouting sends the patch and controllers when the graph with the new route
		// plays. New automation's smooth lanes glide to their values over smoothing frames, and mute glides over them
		// from the sample where it changes, so it doesn't click. sentAgain, if any, gets a copy of the events for
		// source that set a value again, where a start, a locate, a jump, new automation, a new processor or being
		// heard again sends the values (also while stopped), and not those of a new value: a lane's step or ramp, also
		// one at the sample where the values are sent again, a program or MIDI controller without points set in this
		// block, or a MIDI lane's value that new points in this block changed. A MIDI track's strip sends what its mute
		// kept after the values set again and before the new ones.
		// chaseSendLevels: a newly attached tap needs all send controls again, without resending other parameters or
		// MIDI.
		// keepsControls: Never Reset Chased Controllers, with which a stop resets no control that a lane would set
		// again.
		// delays: a lane whose audio arrives late plays where the transport was that many frames before, so that it
		// stays with the audio across starts, locates, cycle jumps and stops. A value set by hand isn't late.
		void play(const graph::TransportBlock& transport, const std::vector<const void*>& processors,
			const std::vector<ObjectId>& slots, graph::EventBuffer& source, graph::EventBuffer& fader,
			graph::EventBuffer& plugins, uint32_t smoothing = 0, graph::EventBuffer* sentAgain = nullptr,
			ObjectId midiOutput = 0, bool chaseSendLevels = false, const AutomationDelays& delays = {},
			bool keepsControls = false) noexcept;
		// Audio thread, after play with the same events and before the source renders: the track's modulators move
		// the values of the parameters they are connected to, except the followers that take the track's own audio,
		// which run in modulateLate, after the source. processors: those of play (ModulationPlayer::process).
		// sideChain, sideChainCount: the node's side-chain input buses, which arrive with the block. The events for
		// the source (source) go to it, which takes them in this block.
		void modulate(const graph::TransportBlock& transport, const graph::AudioBus* sideChain, int sideChainCount,
			uint32_t frames, double sampleRate, const std::vector<ObjectId>& slots,
			const std::vector<const graph::Processor*>& processors, graph::EventBuffer& source,
			graph::EventBuffer& fader, graph::EventBuffer& plugins) noexcept;
		// Audio thread, after the source rendered, together with what a follower that takes the track's own audio
		// (audio, audioChannels) moves: its targets behind the source get their events in this block, those on the
		// source go to `source` with the next block, their offsets inside it. sourceEvents: the block's source
		// events, which the late targets are moved around (the source has taken them already).
		void modulateLate(const graph::TransportBlock& transport, const float* const* audio, int audioChannels,
			const graph::AudioBus* sideChain, int sideChainCount, uint32_t frames, double sampleRate,
			const std::vector<ObjectId>& slots, const std::vector<const graph::Processor*>& processors,
			const graph::EventBuffer& sourceEvents, graph::EventBuffer& source, graph::EventBuffer& fader,
			graph::EventBuffer& plugins) noexcept;
		// Audio thread, before a block's play: a MIDI reset in it put the pedals, modulation and pitch bend to rest,
		// which a stop's or a locate's values in that block don't undo.
		void midiReset() noexcept { m_midiReset.store(true, std::memory_order_release); }

	private:
		rt::GenerationPublisher<ChannelAutomation> m_automation;
		// From the automation actually playing, a bit per control. A prefetch thread may play it (#1866).
		static_assert(g_sendControls <= 64);
		std::atomic<uint64_t> m_readingSends{0};
		bool m_fresh = true;     // audio thread: the last block played was the first one
		uint64_t m_revision = 0; // command thread: the last revision given
		// Command thread: the program lanes and the MIDI lanes, with their revisions, of the automation that isn't
		// silent and that the audio thread may have played last while the track was heard (m_heardPlayed), or may still
		// play: the one it plays now and the newest. A lane set back to one that all of them have while the track is
		// silent keeps the revision of the one played last, as nothing changed since the track was last heard.
		struct HeardLanes
		{
			uint64_t revision = 0;
			std::vector<PlayedLane> lanes;
		};
		std::vector<HeardLanes> m_heardLanes;
		// The audio thread's m_heard, for the command thread.
		std::atomic<uint64_t> m_heardPlayed{0};
		std::shared_ptr<std::atomic<HeardAgain>> m_heardAgain =
			std::make_shared<std::atomic<HeardAgain>>(HeardAgain::No);
		std::shared_ptr<std::atomic<bool>> m_buttonMuted = std::make_shared<std::atomic<bool>>(false);

		// Audio thread.
		uint64_t m_played = 0;                // the revision played last
		bool m_quiet = false;                 // the quiet of the automation played last
		std::atomic<bool> m_midiReset{false}; // see midiReset; a prefetch thread may play the automation
		// The revision played last while not silent; 0 when playback moved, or ran while the track was soloed out or
		// disabled, or the processors changed while silent, so that the program and MIDI lanes all go out again once
		// it is heard.
		uint64_t m_heard = 0;
		ObjectId m_midiOutput = 0; // the MIDI destination played for last
		// Playback moved while it was silent, or played while it was quiet (then Quiet): it raises m_heardAgain once
		// it is heard.
		HeardAgain m_missed = HeardAgain::No;
		uint64_t m_playedContent = 0; // the content (ChannelAutomation::content) played last
		// The processors played for last: the source and the slots' plugins.
		std::array<const void*, g_maxSlots + 1> m_processors{};
		size_t m_processorCount = 0;
		TransportJumps m_jumps; // as the sequencer finds them, so that both chase where playback lands
		TransportHistory m_history;
		AutomationDelays m_delays;   // the last block's: a lane whose delay changed gets its value again
		bool m_chaseDelayed = false; // a block without frames took new automation, which late lanes couldn't play
	};

	// The format converter as a graph plays it (#188, reference manual pp. 834-835): the gains of its downmix,
	// gains[(to * inputs) + from], and the filters of its LFE low-pass and its phase shift. Worked out off the audio
	// thread, when the graph is built.
	struct ConverterMatrix
	{
		std::vector<float> gains;
		size_t inputs = 0;
		size_t outputs = 0;
		ChannelFormat from = ChannelFormat::None; // the channel's format, which the filters' states are laid out by
		double sampleRate = 48000.0;              // what the filters were built for
		downmix::Filters filters;
	};

	// A format converter's gains on their way from one graph's to the next (#188, p. 834): a level, a solo or a
	// mute that changes builds a graph with other gains, which glide in over g_faderSmoothing so that they don't
	// jump at a block's edge, as the Control Room's monitors glide theirs. The channel's state keeps it as a
	// shared_ptr, as it keeps its filters' states, so that a graph that still plays has its own while the change
	// builds the next one: its number of gains (its cells, its inputs times its outputs) is fixed when it is made,
	// and the audio thread only writes into it, with std::copy, so it never allocates.
	struct ConverterGains
	{
		std::vector<float> played; // where the glide starts, the gains of the graph before it
		std::vector<float> to;     // and the ones it glides to
		uint32_t length = 0;       // the glide's length in frames, 0 while it isn't gliding
		uint32_t done = 0;
	};

	// Off the audio thread: keeps the gains a converter glides while one that plays has as many cells as the
	// matrix, so that a change of the settings glides, and makes a new one otherwise, which starts at the matrix,
	// so that the graph that still plays keeps its own.
	void prepareConverterGains(std::shared_ptr<ConverterGains>& gains, const std::vector<float>& matrix);

	// How a channel's fader pans, fixed for one graph: the panner its routing gives it (pannerFor), a stereo
	// channel's panner, pan bypass, the project's pan law and what the panner puts out.
	struct Panning
	{
		Panner panner = Panner::None;
		StereoPanner stereo = StereoPanner::Balance;
		bool bypass = false;
		PanLaw law = PanLaw::Minus3;
		ChannelFormat output = ChannelFormat::None; // the panner's output if it is wider (RenderChannel::panned)
		// For Panner::Decoder: the gains of decoding the channel's Ambisonics components into its output's speakers,
		// gains[to * components + from], computed with the graph off the audio thread (ambisonicsGains).
		std::shared_ptr<const std::vector<float>> decodeGains;
		// For Panner::Decoder in Headphones mode on a stereo destination: the built-in HRTF filters for the channel's
		// Ambisonics order, computed with the graph off the audio thread, and the delay lines of this graph.
		std::shared_ptr<const BinauralFilters> binaural;
		std::shared_ptr<BinauralState> binauralState;
		// The head tracking orientation that the decoder turns the sound field by while decoderHeadTracking is on.
		const HeadTracking* headTracking = nullptr;
		SpeakerStates speakers =
			{};                  // the panner window's solo, mute and disable of the destination's speakers (p. 829)
		bool objectMode = false; // the channel is an ADM object's source track (p. 853)
		// For Panner::Decoder: the side-chain input that carries the head-locked signal (g_decoderSideChainInput), or
		// -1 when the channel has none. The decoder adds it to its output, unturned (pp. 861, 865).
		int decoderSideChain = -1;
		// For Panner::Converter: the downmix and the filters of the channel's format converter, and their states, which
		// outlive the graphs as the Control Room's do, and the gains it glides from one graph's to the next.
		std::shared_ptr<const ConverterMatrix> converter;
		std::shared_ptr<downmix::FilterStates> converterState;
		std::shared_ptr<ConverterGains> converterGains;
	};

	// The channel fader writes these values for linked send panners: pan, panLeft, panRight and the surround panner's
	// settings.
	inline constexpr size_t g_pannerPositionChannels = 3 + g_pannerFieldCount;

	// The ramps of a send's or cue send's panner: pan, panLeft, panRight and the surround panner's settings, kept
	// across graph rebuilds so that changes glide over g_faderSmoothing.
	struct PannerRamps
	{
		std::array<ParameterRamp, 3> pan;
		std::array<ParameterRamp, g_pannerFieldCount> surround;
		// The destination speakers' states that the gains were last worked out for, and the gains themselves: a
		// change of the states comes with the graph that it builds, and glides there over g_faderSmoothing frames
		// (reference manual p. 829), so both are kept across rebuilds as the channel's fader keeps them.
		SpeakerStates states;
		bool statesPrimed = false;
		SurroundGains gains{};
		SurroundGains gainStart{};
		SurroundGains gainTarget{};
		uint32_t gainRampLength = 0;
		uint32_t gainRampDone = 0;
		bool gainsPrimed = false;
	};

	class PreFaderTap;

	// A channel's pre-fader tap that its fader mutes, by how much: 1 as the fader mutes the channel, 0 not at all, and
	// in between while it glides over the block from `from` to `to`, frame by frame as ChannelStrip::glide.
	struct MutedTap
	{
		PreFaderTap* tap = nullptr;
		float from = 1.0f;
		float to = 1.0f;
	};

	// A channel's fader: a linear gain, then its panner. A mono channel on a stereo destination is placed with the
	// pan law and becomes stereo; a stereo channel has a balance as in the built-in gainPan (the side panned away from
	// is lowered, the center is unity gain) or the combined panner, which places its left and its right channel each
	// with the pan law. On wider and Ambisonics destinations the surround panner places mono and stereo channels in the
	// destination's format (surroundGains). Bypassed, mono plays at the center and stereo hard left and right. Every
	// value glides along ramps sample by sample, so automation ramps have no steps.
	class ChannelFader
	{
	public:
		enum Parameter : uint8_t
		{
			Volume,   // a linear gain, 0 to 4
			Pan,      // -1 left, 0 center, 1 right
			PanLeft,  // the combined panner's position of the left channel
			PanRight, // and of the right one
			Mute,     // 1 mutes, 0 doesn't
		};

		ChannelFader();

		// Audio thread. The context has the channel's own channels; a mono panner writes the second one of its
		// stereo output after them. muted's tap, if any, is scaled by the mute alone, frame by frame as the channel
		// is, as far as muted says; unpanned, if any, by the gain and the mute, without the panner; panned, if any,
		// with the panner's output channels, gets the audio through the panner alone, without the gain and the mute.
		// Off the audio thread: prepares the low-pass filter that generates the decoder's LFE signal.
		void prepare(double sampleRate) noexcept;

		void process(const graph::ProcessContext& context, const Panning& panning, const MutedTap& muted = {},
			PreFaderTap* unpanned = nullptr, PreFaderTap* panned = nullptr, PreFaderTap* positions = nullptr) noexcept;

	private:
		using Ramp = ParameterRamp;

		void render(const graph::ProcessContext& context, const Panning& panning, const MutedTap& muted,
			PreFaderTap* unpanned, PreFaderTap* panned, PreFaderTap* positions, uint32_t begin, uint32_t end) noexcept;

		Ramp m_volume;
		Ramp m_pan;
		Ramp m_panLeft;
		Ramp m_panRight;
		Ramp m_audible;                                       // 1 - mute
		std::array<Ramp, g_surroundFields.size()> m_surround; // the panner's and decoder's settings (g_stripEvents)
		uint8_t m_objectZones = g_objectZonesAll;             // the Object Mode's settings (p. 854), from g_stripEvents
		bool m_speakerSnap = false;
		double m_objectSize = 0.0;
		// The destination speakers' states that the gains were last worked out for: while Object Mode is on and when
		// they change, the gains glide over g_faderSmoothing frames (reference manual pp. 829, 854).
		SpeakerStates m_states;
		bool m_statesPrimed = false;
		SurroundGains m_gains{};
		SurroundGains m_gainStart{};
		SurroundGains m_gainTarget{};
		uint32_t m_gainRampLength = 0;
		uint32_t m_gainRampDone = 0;
		bool m_gainsPrimed = false;
		uint32_t m_smoothing = 0;
		double m_sampleRate = 0.0;
		// The decoder's LFE low-pass, a two-pole Butterworth at 80 Hz over the sum of the non-LFE channels.
		float m_lfeB0 = 0.0f;
		float m_lfeB1 = 0.0f;
		float m_lfeB2 = 0.0f;
		float m_lfeA1 = 0.0f;
		float m_lfeA2 = 0.0f;
		float m_lfeZ1 = 0.0f;
		float m_lfeZ2 = 0.0f;
		// The decoder's Front Focus matrix and the settings it was last worked out for, gliding from m_focusFrom to
		// m_focusTo. Worked out only when a focus setting changes, off the frame loop.
		RotationGains m_focusFrom{};
		RotationGains m_focusTo{};
		uint32_t m_focusDone = 0;
		uint32_t m_focusLength = 0;
		uint32_t m_focusRamp = 0;
		bool m_focusDirty = false;
		double m_focusAzimuth = 0.0;
		double m_focusElevation = 0.0;
		double m_focusSize = 90.0;
		double m_focusOffFocus = -6.0;
		double m_focusFollowHead = 0.0;
		double m_focusHeadYaw = 0.0;
		double m_focusHeadPitch = 0.0;
		double m_focusHeadRoll = 0.0;
		// The decoder's rotation matrix and the head tracking orientation it was last worked out for, identity before
		// the first turn, gliding from m_rotationFrom to m_rotationTo as the focus matrix does.
		RotationGains m_rotationFrom{};
		RotationGains m_rotationTo{};
		uint32_t m_rotationDone = 0;
		uint32_t m_rotationLength = 0;
		uint32_t m_rotationRamp = 0;
		bool m_rotationDirty = false;
		bool m_rotationUsed = false;
		double m_trackingYaw = 0.0;
		double m_trackingPitch = 0.0;
		double m_trackingRoll = 0.0;
	};

	// A note per MIDI channel and pitch, as channel * 128 + pitch.
	inline constexpr size_t g_midiNotes = size_t{16} * 128;

	// The latest value of each kind of MIDI event that a MIDI track's mute dropped, which unmuting sends, so that the
	// instrument ends up where the track's events left it: each MIDI channel's controllers, program, pitch bend and
	// channel pressure. Audio thread only; fixed size, so it never allocates.
	class DroppedMidi
	{
	public:
		// Keeps event's value if it is of a kind kept, as the latest of the kinds that wait.
		void drop(const graph::ProcessEvent& event) noexcept;
		// Forgets the value of event's kind: event replaces it.
		void forget(const graph::ProcessEvent& event) noexcept;
		// Sends what waits at offset into out, in the order of each kind's latest event, as a chase sends them by time
		// (a bank select before the program change that came after it); what doesn't fit waits on.
		template <typename Add> void send(uint32_t offset, Add add) noexcept;
		bool waiting() const noexcept { return m_first != g_none; }
		// Where playback jumps: forgets everything, which the jump's chase replaces.
		void clear() noexcept;

		// Per MIDI channel: 128 controllers, then program, pitch bend and channel pressure.
		static constexpr size_t g_perChannel = 131;
		static constexpr size_t g_kinds = 16 * g_perChannel;
		// The kind of event, below g_kinds, or -1 for one that isn't kept (a note, a parameter).
		static int kindOf(const graph::ProcessEvent& event) noexcept;

	private:
		static constexpr auto g_none = static_cast<uint16_t>(g_kinds); // the end of the list
		// Takes a kind that waits out of the list.
		void unlink(uint16_t kind) noexcept;

		std::array<uint32_t, g_kinds> m_values{}; // the event's value: a controller's, the program's bank...
		std::array<uint8_t, g_kinds> m_keys{};    // and key: a program's number
		std::array<bool, g_kinds> m_waiting{};    // whether the kind waits to be sent
		// The kinds that wait, in the order their latest events came, as a list through them: a kind dropped again
		// moves to its end in constant time, however often kinds alternate.
		std::array<uint16_t, g_kinds> m_previous{};
		std::array<uint16_t, g_kinds> m_next{};
		uint16_t m_first = g_none;
		uint16_t m_last = g_none;
	};

	template <typename Add> void DroppedMidi::send(uint32_t offset, Add add) noexcept
	{
		while (m_first != g_none)
		{
			const uint16_t kind = m_first;
			graph::ProcessEvent event;
			event.offset = offset;
			event.channel = static_cast<uint8_t>(kind / g_perChannel);
			const size_t slot = kind % g_perChannel;
			if (slot < 128)
			{
				event.type = graph::ProcessEvent::Type::Controller;
				event.key = static_cast<uint8_t>(slot);
			}
			else if (slot == 128)
			{
				event.type = graph::ProcessEvent::Type::Program;
				event.key = m_keys[kind];
			}
			else
			{
				event.type =
					slot == 129 ? graph::ProcessEvent::Type::PitchBend : graph::ProcessEvent::Type::ChannelPressure;
			}
			event.value = m_values[kind];
			if (!add(event))
				return;
			unlink(kind);
			m_waiting[kind] = false;
		}
	}

	// What a channel keeps across graph rebuilds: its automation, its strip's sections and its fader.
	struct ChannelState
	{
		AutomationPlayer automation;
		std::array<ParameterRamp, g_sendControls> sendLevels;
		StripSections sections;
		std::shared_ptr<ChannelFader> fader = std::make_shared<ChannelFader>();
		// Command thread: the binaural decoder's delay lines of the last graph that had any, handed to a new graph
		// when the filters have the same components and taps so that the convolution goes on without a gap.
		std::shared_ptr<BinauralState> binauralState;
		// Audio thread: an input or output bus's fader, as a linear gain. The bus node's BusStrip glides along it, and
		// it keeps across graph rebuilds, so a bus.set volume while playing ramps instead of jumping. -1 before the
		// bus's first block, which takes the volume at once (#2950).
		ParameterRamp busVolume{-1.0, -1.0, -1.0, 0, 0};
		// Command thread: once processing is used in this project, keep graph capture even after defaults return,
		// so a recording keeps the same feed while gain ramps and filter tails finish.
		bool busGraphCapture = false;
		uint64_t busProject = 0;
		float monitorGain = -1.0f; // audio thread: the input's gain after the last block, -1 before the first
		// and the output's, 0 while the channel is silent: soloed out or on a disabled track (RenderChannel::quiet;
		// the mute button mutes through the fader)
		float outputGain = -1.0f;
		// Audio thread: how far the fader's mute muted the pre-fader sends in the last block, 1 with Mute Pre-Send
		// when Mute and 0 without (MutedTap), -1 before the first block and while the channel has no pre-fader
		// sends; a new graph glides from it to its setting.
		float preSendsMuted = -1.0f;
		// Audio thread: the fader's automation events of the block, from a channel's source node to its fader node
		// when plugin slots are between them; the source node always runs first.
		graph::EventBuffer faderEvents{graph::g_maxEventsPerBlock};
		// Audio thread: what the channel's instrument played, carried with the audio from a chain that runs ahead
		// for midi.capture (#3209). No room before the channel's first such graph.
		graph::EventBuffer prefetchedPlayed;
		// Audio thread: the modulation events for the source (the instrument's own parameters) that a follower
		// hearing its own track made in the last block. The modulators that don't take the track's own audio run
		// before the source and their events for it go with this block; only such a follower's come with the next
		// one (ChannelStrip::process), a fixed delay of one block, which the device's block size fixes for the graph.

		graph::EventBuffer modulatedSource{graph::g_maxEventsPerBlock};
		// Audio thread: the automation events of the block for the plugins in the slots, from the source node to the
		// slot nodes (SlotStrip), keyed by the slot's index in the program that plays.
		graph::EventBuffer pluginEvents{graph::g_maxEventsPerBlock};
		LevelMeter meter; // where the user setting meter.position says (MeterPosition); MIDI tracks: see meterMidi
		// Audio thread: the frames the strip processed since the last note-on or controller reached it, starting far
		// beyond any hold; and whether that was within the last 100 ms, for the instrument rack's and panel's MIDI
		// activity lights (reference manual pp. 982, 987), which any thread reads.
		uint64_t midiQuiet = uint64_t{1} << 40U;
		std::atomic<bool> midiActivity{false};
		// Audio thread, MIDI tracks: each sounding note's MIDI 1.0 velocity plus 1, 0 for none, and how many notes
		// sound at each velocity, for the meter.
		std::array<uint8_t, g_midiNotes> midiVelocity{};
		std::array<uint16_t, 128> midiVelocities{};
		// Audio thread, MIDI tracks: whether mute (automation or the button) mutes the track's events, and the notes it
		// let through that haven't ended, which a mute ends; the values of the pedals that hold notes (sustain,
		// sostenuto, hold 2) on each MIDI channel, which a mute releases where it is down (above 0 in MIDI 1.0) and
		// unmuting sets again, also a continuous pedal's half pedal; and what the mute dropped, which unmuting sends.
		bool midiMuted = false;
		// Audio thread, MIDI tracks: whether the last block silenced the track because it is soloed out or disabled
		// (AutomationPlayer::quietNow), which its strip does as a mute, and per pedal the MIDI channels where that
		// released it: chased when the track is heard again after playback moved or ran.
		bool midiSilenced = false;
		std::array<uint16_t, 3> midiQuietPedals{};
		std::array<bool, g_midiNotes> midiHeld{};
		graph::EventBuffer midiRoutedHeld{g_midiNotes}; // notes on ports, retaining their output for mute's note-offs
		std::array<std::array<uint32_t, 3>, 16> midiPedals{};
		DroppedMidi midiDropped;
		// Audio thread, MIDI tracks: the project whose track the strip saw last (RenderSnapshot::opened). Channel ids
		// start at 1 in every project, so a channel's state can reach the next project's track with that id: the
		// values its mute kept are the old track's and are forgotten, and the pedals the old track held down are
		// released, as a mute releases them.
		uint64_t midiProject = 0;
		// Audio thread, MIDI tracks: the jumps the strip finds, as the track's sequencer does (MidiSequencer), so that
		// what the mute dropped before one doesn't reach the instrument after it. Kept across graphs.
		TransportJumps midiJumps;
		// The gain on its way to the listen bus after the last block (ListenStrip), written by the audio thread: the
		// command thread keeps a channel that stopped listening on the listen bus while it is above 0.
		std::atomic<float> listenGain{0.0f};
		// Whether the channel's strip processed a block, written by the audio thread: a send that gets a destination
		// after that glides in from silence (AudioEngine::attachStrips).
		std::atomic<bool> played{false};
		// The channel's format converter's filters' states (#188), across graph rebuilds, as its binaural ones, and the
		// gains it glides from one graph's to the next, which the graph that plays keeps as its own.
		std::shared_ptr<downmix::FilterStates> converter;
		std::shared_ptr<ConverterGains> converterGains;
		// Two gains per send number, so that a send that moves to another destination glides out of the old one while
		// it glides into the new one. gain: the send node's gain after the last block (SendStrip), -1 before the
		// first, written by the audio thread; the command thread keeps a node that went on gliding out while it is
		// above 0. destination, sideChainInput and preFader: the command thread's, what the node of the last graph had,
		// 0 if none.
		struct SendGain
		{
			std::atomic<float> gain{-1.0f};
			ObjectId destination = 0;
			uint32_t sideChainInput = 0; // and which of the destination's side-chain inputs, when it is a plugin (#74)
			bool preFader = false;
			bool on = false;     // audio thread: whether the last processed block's send was switched on
			bool preTap = false; // audio thread: the last audible tap, retained while this destination fades out
			bool quiet = false;  // audio thread: the last block's solo/disable gate for the unattenuated pre tap
		};
		std::array<std::array<SendGain, 2>, g_maxSends> sends;
		struct CueGain
		{
			std::atomic<float> gain{-1.0f}; // audio thread: the send's gain after the last block, -1 before the first
			PannerRamps panners;            // audio thread only, across graph rebuilds
			// The cue send's format converter's filters' states and gains (#188), across graph rebuilds, as the
			// channel's.
			std::shared_ptr<downmix::FilterStates> converter;
			std::shared_ptr<ConverterGains> converterGains;
		};
		std::array<CueGain, g_maxCueMixes> cueSends;
		struct SendPan
		{
			RenderSend settings; // command thread only; each graph copies its settings
			PannerRamps ramps;   // audio thread only, across graph rebuilds
		};
		std::array<std::array<SendPan, 2>, g_maxSends> sendPanners;
		uint64_t sendsProject = 0; // the command thread's: the project of the destinations (RenderSnapshot::opened)
		// The gains of the side-chain sources (#74) of the slots on this channel, by the slot's index times
		// g_maxSideChainSources plus the source's index in the slot; the hosted instrument slot uses the index
		// g_maxSlots. A modulator's side-chain sources (#187) come after those, by the modulator's place among the
		// channel's times g_maxSideChainSources plus the source's index, and the strip's (#3370) after them. The
		// decoder's head-locked signal (#190) has the place after them all.
		static constexpr size_t g_stripSideChain = g_maxSlots + 1 + g_maxModulators;
		static constexpr size_t g_decoderSideChain = g_stripSideChain + 1;
		std::array<SendGain, (g_decoderSideChain + 1) * g_maxSideChainSources> sideChainSends;
	};

	// A channel's audio before its fader, after the strip's sections, for its pre-fader sends: the channel's strip
	// writes it in every block, and the send nodes, which come after the channel's node, read it. Made for one graph.
	class PreFaderTap
	{
	public:
		explicit PreFaderTap(int channels) : m_channels(channels) {}

		// Command thread: room for blocks of up to maxFrames.
		void prepare(uint32_t maxFrames);

		int channels() const { return m_channels; }
		// Audio thread.
		float* channel(int c) noexcept { return m_samples.data() + (static_cast<size_t>(c) * m_maxFrames); }
		const float* channel(int c) const noexcept { return m_samples.data() + (static_cast<size_t>(c) * m_maxFrames); }

	private:
		int m_channels = 0;
		uint32_t m_maxFrames = 0;
		std::vector<float> m_samples;
	};

	// Where mixdown.export's point takes a channel's audio from inside its strip (docs/features/render-in-place.md):
	// what its source plays, before the pre section and the plugin slots; after the slots, before the strip's other
	// sections; after those, before the fader; after the fader and the mute, before the panner; or after the panner,
	// without the fader and the mute.
	enum class RenderPoint : uint8_t
	{
		Source,
		Inserts,
		Strip,
		Fader,
		Panner,
	};

	// Which part of a channel a strip runs: all of it, or, on a channel with plugin slots, what comes before them in
	// its source node or the fader after them in its channel node (graph::describe).
	enum class StripPart : uint8_t
	{
		Whole,
		Source,
		Fader,
	};

	// The user setting audio.autoMonitoring: when record-enabled tracks monitor their input.
	enum class AutoMonitoring : uint8_t
	{
		Manual,             // never: only the monitor button monitors
		WhileRecordEnabled, // always
		WhileRecording,     // while the transport records
		TapeMachine,        // while it stands or records, not while it only plays
	};

	// The mode that a value of the user setting audio.autoMonitoring names.
	AutoMonitoring autoMonitoringFromName(const std::string& name);

	// The user setting meter.position: where the channel meters measure (reference manual p. 467).
	enum class MeterPosition : uint8_t
	{
		Input,      // after the pre section (its input gain and low and high cut), before the plugin slots
		PostFader,  // after the fader and muting, without the panner
		PostPanner, // the channel's output: after the panner too
	};

	// An audio track's input monitoring (docs/features/latency-and-monitoring.md).
	struct Monitoring
	{
		bool monitor = false; // the monitor button
		bool recordEnable = false;
		AutoMonitoring mode = AutoMonitoring::TapeMachine;

		// Whether the track hears its input while the transport plays or stands and records or not.
		bool active(bool playing, bool recording) const noexcept;
	};

	// A MIDI or instrument track's notes that its drum sounds play on outputs of their own
	// (RenderChannel::soundOutputs): in each block the events with an output index, which its ChannelStrip or
	// InstrumentChannel took out of what the channel plays, for the audio engine to send to a MIDI output port or a
	// SoundTap after the graph.
	struct SoundPortEvents
	{
		graph::EventBuffer events{graph::g_maxEventsPerBlock};
	};

	// The processor of a channel node: the channel's source (a track player, a sequencer or an instrument, or
	// nothing for a group or effect channel) with the automation events added to its input, the strip's sections
	// (the pre section after the source, the others before the fader), then the fader and its panner. A new strip is
	// made for every graph, around the source and the state that the channel keeps. With monitoring, the input reaches
	// the source only while the track monitors it, gliding in and out over a block. A silent strip (solo, a disabled
	// track) glides its output to silence over a block, and back; the mute button mutes through the fader. On a channel
	// without audio, a MIDI track, the fader's mute events mute the source's events from their sample on: no notes,
	// controllers or other events pass, and the notes that sound end there.
	class ChannelStrip : public graph::Processor
	{
	public:
		// lookAhead: the strip's limiter is on or its automation plays, so its look-ahead counts in the latency (see
		// StripSections). slots: the processors of the channel's slot nodes, top to bottom, none while a plugin isn't
		// ready, so that new plugins get every automation value and modulators follow what a plugin changes itself
		// (graph::Processor::settingsSerial). slotIds: the slots' ids in the same order, those of this strip's
		// program, whose SlotStrips have their index in it.
		ChannelStrip(std::shared_ptr<ChannelState> state, std::shared_ptr<graph::Processor> source,
			Panning panning = {}, std::optional<Monitoring> monitoring = std::nullopt, bool silent = false,
			StripPart part = StripPart::Whole, bool lookAhead = false, std::vector<const graph::Processor*> slots = {},
			std::vector<ObjectId> slotIds = {});

		void process(const graph::ProcessContext& context) noexcept override;
		uint32_t latency() const override;

		// Command thread, before the graph compiles: where the strip leaves its audio before the fader in every block;
		// with followMute (Mute Pre-Send when Mute), muted as the fader mutes the channel, so that the mute button and
		// mute automation mute the pre-fader sends too, the automation from its sample on, and a handover between them
		// lets nothing through. A graph with the other setting than the one before glides to it over its first block,
		// so the sends of a muted channel glide out or in.
		void tapPreFader(std::shared_ptr<PreFaderTap> tap, bool followMute)
		{
			m_tap = std::move(tap);
			m_tapFollowsMute = followMute;
		}
		// Command thread: the post-fader sends share the meter's unpanned post-fader tap.
		std::shared_ptr<PreFaderTap> tapPostFader(int channels)
		{
			if (!m_unpanned)
				m_unpanned = std::make_shared<PreFaderTap>(channels);
			return m_unpanned;
		}
		void tapSendPans(std::shared_ptr<PreFaderTap> positions) { m_positions = std::move(positions); }
		// Command thread, before the graph compiles: the source writes automated send gains here before the send
		// nodes read them. A new tap must get values again if the old graph already consumed the automation.
		void tapSendLevels(std::shared_ptr<PreFaderTap> levels)
		{
			m_chaseSendLevels = m_chaseSendLevels || levels != m_sendLevels;
			m_sendLevels = std::move(levels);
		}
		// Command thread, before the graph compiles: where the strip leaves its audio at point in every block, for an
		// offline render. Source is for the strip that runs the source, the others for the one with the fader.
		void tapRender(std::shared_ptr<PreFaderTap> tap, RenderPoint point)
		{
			m_render = std::move(tap);
			m_renderPoint = point;
			if (m_render && point == RenderPoint::Fader)
				tapPostFader(m_render->channels());
		}
		// Command thread, before the graph compiles: where the strip measures the channel's meter; channels: the
		// channel's own, which PostFader measures.
		void meterAt(MeterPosition position, int channels)
		{
			m_meterPosition = position;
			m_unpanned = position == MeterPosition::PostFader ? std::make_shared<PreFaderTap>(channels) : nullptr;
		}
		// Command thread, before the graph compiles: a routed MIDI track's own chase, which its source (the track's
		// sequencer) fills in each block (MidiSequencer::stripChase). The strip doesn't send it on: its instrument
		// chases the track with the others. It learns from it which pedals are down; where the track is muted at the
		// position playback lands, by its button or its mute lane, its mute keeps the values for unmuting.
		void chaseFrom(std::shared_ptr<const graph::EventBuffer> chased) { m_chased = std::move(chased); }
		// Command thread, before the graph compiles, MIDI and instrument tracks: the kinds of controller events its
		// channel sends again when it is heard again after playback moved while it was silent (channelChaseKinds, as
		// chaseKindEvent), and the sequencer whose chase settings the one that chases the track has. In that block,
		// that sequencer chases those kinds after the channel's values, so the strip forgets what its mute dropped of
		// those it chases (AutomationPlayer::heardAgain).
		void chasedWhenHeard(std::vector<graph::ProcessEvent> kinds, std::shared_ptr<const MidiSequencer> chaser)
		{
			m_channelKinds = std::move(kinds);
			m_chaser = std::move(chaser);
		}
		// Command thread, once the graph compiled and before it plays, on the strip that runs the source: how late the
		// channel's audio is where its automation applies (AutomationDelays, whose frames each block sets).
		void delayAutomation(const AutomationDelays& delays);
		// Audio thread, at a chain's restart in the device's block, after it is claimed: a MIDI reset's, which a
		// prefetch thread may have taken on a block that was thrown away (#3209).
		void resetMidi() noexcept override;
		// Command thread, after prepare: what the sections before the fader add to latency.
		uint32_t sectionsLatency() const;
		// Command thread, before the graph compiles: the order of the strip's modules, and that a node of their own
		// before the slots (ModulesStrip) plays them instead of this one, which has the fader.
		void setOrder(const StripOrder& order) { m_order = order; }
		void leaveModules() { m_modules = false; }
		bool readyAhead(const graph::TransportBlock& transport) const noexcept override
		{
			return !m_source || m_source->readyAhead(transport);
		}
		// The graph brings the aligned clip audio on a separate input, independent of the monitor gain.
		void mixesClips(bool enabled) { m_mixesClips = enabled; }
		// Command thread, before the graph compiles, MIDI tracks: the project the strip's track is in
		// (RenderSnapshot::opened). The first strip of another project on the channel's state forgets what the old
		// track's mute kept and releases the pedals it had down (ChannelState::midiProject).
		void playsProject(uint64_t opened) { m_project = opened; }
		// Command thread, before the graph compiles: the strip runs a MIDI track's source, whose mute mutes the
		// track's events (muteMidi). It gets room for the values that the automation sends again in a block, which
		// only such a strip reads. output is this graph's destination channel (0 for none), so that the values go
		// out again with a new destination, also where the automation is unchanged.
		void playsMidiTrack(ObjectId output = 0)
		{
			m_midiOutput = output;
			m_sentAgain = graph::EventBuffer(graph::g_maxEventsPerBlock);
		}
		// Command thread, before the graph compiles: the strip runs an external instrument, whose MIDI leaves on this
		// output slot (MidiPorts::outputSlot). Its patch goes out again with another one.
		void playsToPort(int slot) { m_midiOutput = static_cast<ObjectId>(slot) + 1; }
		// Command thread, before the graph compiles, on the strip of a MIDI track's send to another instrument track:
		// the send's ProcessEvent::send. Silencing the track ends what the send holds there, not what others do.
		void playsSend(uint32_t send) { m_send = send; }
		// Command thread, before the graph compiles: the instrument channel of an instrument track or standalone
		// return, if it is the strip's source, whose note-ons and controllers light the channel's MIDI activity
		// (ChannelState::midiActivity).
		void playsInstrument(std::shared_ptr<const InstrumentChannel> instrument);
		// Command thread, before the graph compiles, MIDI tracks: in every block, after the mute and the meter, the
		// events of the notes in sounds' keys leave the strip's output for sounds' events.
		void playsSoundPorts(std::shared_ptr<SoundPortEvents> sounds) { m_soundPorts = std::move(sounds); }

		// Scales the block's first channels from gain to target, frame by frame, and keeps target as the gain; a gain
		// below 0 (before the first block) starts at the target.
		static void glide(const graph::ProcessContext& context, int channels, float& gain, float target) noexcept;

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		// Audio thread: the block's audio into m_render if it renders from point.
		void render(RenderPoint point, const graph::ProcessContext& context) noexcept;
		// The fader and its panner with the block's fader events, then muting.
		void fade(const graph::ProcessContext& context, const graph::EventBuffer& events) noexcept;
		// A MIDI track's mute: the block's events in out, muted as the fader's mute events say.
		void muteMidi(graph::EventBuffer& out, const graph::TransportBlock& transport) noexcept;
		// A MIDI track's meter: the velocity of the loudest note that sounds, frame by frame, 127 as 1.
		void meterMidi(const graph::ProcessContext& context) noexcept;
		// The MIDI activity of what the instrument played in the block (ChannelState::midiActivity). With meters, a
		// block that runs ahead: the value goes there to publish when the block plays (#3209).
		void noteMidiActivity(const graph::EventBuffer& played, uint32_t frames, MeterPublication* meters) noexcept;
		std::shared_ptr<ChannelState> m_state;
		std::shared_ptr<const InstrumentChannel> m_instrument; // see playsInstrument
		std::shared_ptr<graph::Processor> m_source;
		Panning m_panning;
		std::optional<Monitoring> m_monitoring;
		bool m_mixesClips = false;
		std::unique_ptr<std::array<graph::TransportSegment, TransportHistory::g_capacity>> m_instrumentSegments;
		bool m_silent = false;
		StripPart m_part = StripPart::Whole;
		bool m_lookAhead = false;
		StripOrder m_order = g_stripOrder;
		bool m_modules = true;
		std::vector<const graph::Processor*> m_plugins; // the source and the slots' plugins
		std::vector<const void*> m_processors;          // the same, for AutomationPlayer::play
		std::vector<ObjectId> m_slots;                  // the slots' ids
		uint32_t m_smoothing = 0;                       // g_faderSmoothing in frames
		double m_sampleRate = 48000.0;
		graph::EventBuffer m_sourceEvents;
		graph::EventBuffer m_faderEvents;
		graph::EventBuffer m_faderOut; // and, on a channel without audio (a MIDI track), the block's events while muted
		// The events of m_sourceEvents that the automation sent again in this block (AutomationPlayer::play), which a
		// MIDI track's mute lets go before what it kept; no room on other strips (playsMidiTrack).
		graph::EventBuffer m_sentAgain;
		AutomationDelays m_delays;          // see delayAutomation
		std::shared_ptr<PreFaderTap> m_tap; // or none, without pre-fader sends
		std::shared_ptr<PreFaderTap> m_sendLevels;
		bool m_chaseSendLevels = false;        // a new tap's first nonempty block chases only send lanes
		bool m_tapFollowsMute = false;         // the fader's mute applies to m_tap
		std::shared_ptr<PreFaderTap> m_render; // or none, while nothing renders from the channel
		RenderPoint m_renderPoint = RenderPoint::Strip;
		MeterPosition m_meterPosition = MeterPosition::PostPanner;
		std::shared_ptr<PreFaderTap> m_positions;           // the channel pan values, for linked send panners
		std::shared_ptr<PreFaderTap> m_unpanned;            // what the PostFader meter measures
		std::shared_ptr<const graph::EventBuffer> m_chased; // see chaseFrom
		std::vector<graph::ProcessEvent> m_channelKinds;    // see chasedWhenHeard
		std::shared_ptr<const MidiSequencer> m_chaser;
		uint64_t m_project = 0;                        // see playsProject
		ObjectId m_midiOutput = 0;                     // this graph's MIDI destination (playsMidiTrack, playsToPort)
		uint32_t m_send = 0;                           // see playsSend
		std::vector<float> m_midiLevel;                // a block of meterMidi's levels, on a MIDI track's strip
		std::shared_ptr<SoundPortEvents> m_soundPorts; // see playsSoundPorts
	};

	// The processor of a send node (graph::NodeKind::Send): its tap is immediately before or after the fader,
	// before the channel panner and post-fader inserts. It scales it by the send's gain, gliding from the gain
	// of the last block, which the channel's state keeps across graphs in the gain slot `slot` (0 or 1) of the send's
	// number, or from silence when fromSilence.
	class SendStrip : public graph::Processor
	{
	public:
		SendStrip(std::shared_ptr<ChannelState> state, int number, int slot, float gain,
			std::shared_ptr<PreFaderTap> tap, bool fromSilence, std::shared_ptr<PreFaderTap> levels = {},
			bool on = false);

		// Both taps and all controls exist before a newly published curve reaches this graph.
		void controls(std::shared_ptr<PreFaderTap> pre, std::shared_ptr<PreFaderTap> post,
			std::shared_ptr<PreFaderTap> values, bool audible, bool fading)
		{
			m_pre = std::move(pre);
			m_post = std::move(post);
			m_controls = std::move(values);
			m_audible = audible;
			m_fading = fading;
		}

		void pan(RenderSend settings, Panning panning, std::shared_ptr<PreFaderTap> positions)
		{
			m_settings = settings;
			m_panning = std::move(panning);
			m_positions = settings.linkPan ? std::move(positions) : nullptr;
		}
		void process(const graph::ProcessContext& context) noexcept override;

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		RenderSend m_settings;
		Panning m_panning;
		std::shared_ptr<PreFaderTap> m_positions;
		uint32_t m_smoothing = 0;
		std::shared_ptr<ChannelState> m_state;
		size_t m_number = 0; // the send's index
		size_t m_slot = 0;
		float m_gain = 0.0f;
		std::shared_ptr<PreFaderTap> m_tap;
		bool m_fromSilence = false; // audio thread: until the first block
		std::shared_ptr<PreFaderTap> m_levels;
		bool m_on = false;
		std::shared_ptr<PreFaderTap> m_pre;
		std::shared_ptr<PreFaderTap> m_post;
		std::shared_ptr<PreFaderTap> m_controls;
		bool m_audible = true;
		bool m_fading = false;
	};

	// The processor of an automated direct routing destination (graph::NodeKind::DirectRoute, reference manual
	// p. 493): the channel's or the output bus's output, which is its input, scaled by the slot's switch, which the
	// source or bus strip writes into the controls.
	class DirectRouteSwitch : public graph::Processor
	{
	public:
		DirectRouteSwitch(std::shared_ptr<PreFaderTap> controls, size_t slot)
			: m_controls(std::move(controls)), m_control(static_cast<int>(g_directRouteControls + slot))
		{
		}
		void process(const graph::ProcessContext& context) noexcept override
		{
			const float* on = m_controls->channel(m_control);
			for (int c = 0; c < context.channels; ++c)
				for (uint32_t frame = 0; frame < context.frames; ++frame)
					context.audio[c][frame] *= on[frame];
		}

	private:
		std::shared_ptr<PreFaderTap> m_controls;
		int m_control = 0;
	};

	// The processor of a cue send node (#1865, graph::NodeKind::CueSend): its tap is immediately before or after the
	// fader, before the channel panner and post-fader inserts. It scales it by the cue send's gain, gliding from the
	// gain of the last block, which the channel's state keeps across graphs by cue slot, and pans it for its cue mix's
	// format, or converts it into that one where the channel is wider than the cue mix (#188, p. 831).
	class CueSendStrip : public graph::Processor
	{
	public:
		CueSendStrip(std::shared_ptr<ChannelState> state, size_t slot, float gain, std::shared_ptr<PreFaderTap> tap,
			Panner panner, PanLaw law, double pan, SurroundPan surround, ChannelFormat output, SpeakerStates speakers,
			std::shared_ptr<const ConverterMatrix> converter = nullptr);

		void process(const graph::ProcessContext& context) noexcept override;

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		std::shared_ptr<ChannelState> m_state;
		size_t m_slot = 0;
		float m_gain = 0.0f;
		std::shared_ptr<PreFaderTap> m_tap;
		Panning m_panning;
		double m_pan = 0.0;
		SurroundPan m_surround;
		uint32_t m_smoothing = 0;
		// The cue send's format converter, where it takes the place of its panner (#188), and the filters' states.
		std::shared_ptr<const ConverterMatrix> m_converter;
		std::shared_ptr<downmix::FilterStates> m_converterState;
	};

	// The processor of a side-chain source's node (#74, graph::NodeKind::Send): a source after the channel's fader
	// gets the channel's output, one before it the channel's PreFaderTap. It scales the audio by the source's gain,
	// gliding over a block from the gain of the last block, which the slot's channel state keeps across graphs by
	// slot and source index, or from silence when fromSilence.
	class SideChainStrip : public graph::Processor
	{
	public:
		SideChainStrip(std::shared_ptr<ChannelState> state, size_t source, float gain, std::shared_ptr<PreFaderTap> tap,
			bool fromSilence);

		void process(const graph::ProcessContext& context) noexcept override;

	private:
		std::shared_ptr<ChannelState> m_state;
		size_t m_source = 0; // the slot's index in its channel times g_maxSideChainSources plus the source's index
		float m_gain = 0.0f;
		std::shared_ptr<PreFaderTap> m_tap;
		bool m_fromSilence = false; // audio thread: until the first block
	};

	// The processor of a VCA fader's meter node (graph::NodeKind::VcaMeter), which measures the sum of the outputs of
	// the channels the VCA fader controls, and of an input or output bus, which measures what goes through it: it
	// measures its node's audio into its channel state's meter and leaves the audio as it is.
	class MeterStrip : public graph::Processor
	{
	public:
		explicit MeterStrip(std::shared_ptr<ChannelState> state) : m_state(std::move(state)) {}

		void process(const graph::ProcessContext& context) noexcept override
		{
			m_state->meter.process(context.audio, context.channels, context.frames, m_sampleRate, context.meters);
		}

	protected:
		void prepare(double sampleRate, uint32_t /*maxFrames*/) override { m_sampleRate = sampleRate; }

	private:
		std::shared_ptr<ChannelState> m_state;
		double m_sampleRate = 48000.0;
	};

	// An input or output bus's sections, fader and meter (#636). The DSP, its ramps and the automation that plays the
	// sections' settings and lanes (busAutomation, #2339) stay in ChannelState, so another graph doesn't restart them.
	// The meter measures after the pre section with MeterPosition::Input, else after the fader: a bus has no panner.
	// lookAhead: the limiter's look-ahead counts in the bus's latency, while it is on or a lane could turn it on.
	// An output bus with plugin slots (#2911) has two of them, as a channel has two ChannelStrips: StripPart::Source,
	// with the slots, plays the automation and runs the pre section; StripPart::Fader the rest.
	class BusStrip : public graph::Processor
	{
	public:
		BusStrip(std::shared_ptr<ChannelState> state, bool lookAhead = false,
			MeterPosition meterPosition = MeterPosition::PostPanner, StripPart part = StripPart::Whole,
			std::vector<const void*> plugins = {}, std::vector<ObjectId> slots = {});
		void process(const graph::ProcessContext& context) noexcept override;
		uint32_t latency() const override
		{
			return m_part == StripPart::Source || !m_modules ? 0 : m_state->sections.latency(m_lookAhead);
		}
		// As ChannelStrip's.
		void setOrder(const StripOrder& order) { m_order = order; }
		void leaveModules() { m_modules = false; }
		// Command thread, once the graph compiled and before it plays: how late the audio reaches the bus's
		// sections, slots and direct routing switches, by which their automation follows the transport.
		void delayAutomation(const AutomationDelays& delays) { m_delays = delays; }
		// The bus's node measures after the post-fader slots instead (MeterStrip).
		void leaveMeter() { m_metered = false; }
		// Command thread, before the graph compiles: where the bus writes its direct routing switches in every block,
		// for the gates of its destinations (DirectRouteSwitch), which run after it. Not for StripPart::Fader, which
		// plays no automation.
		const std::shared_ptr<PreFaderTap>& tapSwitches()
		{
			if (!m_switches)
				m_switches = std::make_shared<PreFaderTap>(static_cast<int>(g_sendControls));
			return m_switches;
		}

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		std::shared_ptr<ChannelState> m_state;
		bool m_lookAhead = false;
		StripOrder m_order = g_stripOrder;
		bool m_modules = true;
		AutomationDelays m_delays; // see delayAutomation
		MeterPosition m_meterPosition = MeterPosition::PostPanner;
		StripPart m_part = StripPart::Whole;
		bool m_metered = true;
		graph::EventBuffer m_sourceEvents;     // the automation's events for a source, which a bus has none of
		std::vector<const void*> m_processors; // no source, then the slots' plugins, for the automation (ChannelStrip)
		std::vector<ObjectId> m_slots;
		double m_sampleRate = 48000.0;
		uint32_t m_smoothing = 0;
		std::shared_ptr<PreFaderTap> m_switches; // see tapSwitches; none without automated switches
		bool m_chaseSwitches = true;             // until the first block, whose tap needs the switches' values
	};

	// The processor of a channel's or bus's strip modules while they come before its insert slots
	// (graph::NodeKind::StripModules), after the node that plays its automation.
	class ModulesStrip : public graph::Processor
	{
	public:
		ModulesStrip(std::shared_ptr<ChannelState> state, bool lookAhead, const StripOrder& order)
			: m_state(std::move(state)), m_lookAhead(lookAhead), m_order(order)
		{
		}

		void process(const graph::ProcessContext& context) noexcept override
		{
			m_state->sections.processPost(m_state->faderEvents, m_lookAhead, m_order, context.audio, context.channels,
				context.frames, context.meters, context.sideChain, context.sideChainCount);
		}
		uint32_t latency() const override { return m_state->sections.latency(m_lookAhead); }

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override
		{
			m_state->sections.prepare(sampleRate, maxFrames);
		}

	private:
		std::shared_ptr<ChannelState> m_state;
		bool m_lookAhead;
		StripOrder m_order;
	};

	// The processor of a channel's listen node (graph::NodeKind::Listen): it glides the channel's output over a block
	// from the gain of the last block to 1 while the channel listens, to 0 once it stopped. With a tap (listenMode
	// pfl), it reads the channel's pre-fader tap instead of the channel's output, which the graph connects by events.
	class ListenStrip : public graph::Processor
	{
	public:
		ListenStrip(std::shared_ptr<ChannelState> state, bool listens, std::shared_ptr<PreFaderTap> tap = nullptr)
			: m_state(std::move(state)), m_listens(listens), m_tap(std::move(tap))
		{
		}

		void process(const graph::ProcessContext& context) noexcept override;

	private:
		std::shared_ptr<ChannelState> m_state;
		bool m_listens = false;
		std::shared_ptr<PreFaderTap> m_tap;
	};

	// The processor of a plugin slot node (graph::NodeKind::PluginSlot): the slot's plugin, with the
	// automation events that the channel's or bus's source node played for it in this block added to its events.
	class SlotStrip : public graph::Processor
	{
	public:
		SlotStrip(std::shared_ptr<ChannelState> state, std::shared_ptr<graph::Processor> plugin, uint8_t slot);

		void process(const graph::ProcessContext& context) noexcept override;
		uint32_t latency() const override { return m_plugin->latency(); }
		uint32_t tail() const override { return m_plugin->tail(); }
		void reset() noexcept override { (*m_plugin).reset(); } // the plugin's reset, not the pointer's

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override { m_plugin->prepareFor(sampleRate, maxFrames); }

	private:
		std::shared_ptr<ChannelState> m_state;
		std::shared_ptr<graph::Processor> m_plugin;
		uint8_t m_slot = 0; // its index in the slots of its program's source strip
		graph::EventBuffer m_events;
	};
}
