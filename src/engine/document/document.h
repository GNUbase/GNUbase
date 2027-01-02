// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/arranger.h"
#include "engine/document/channelformat.h"
#include "engine/document/formatconverter.h"
#include "engine/document/nudge.h"
#include "engine/document/snap.h"
#include "engine/document/surroundpan.h"
#include "engine/media/videostream.h"
#include "engine/metronome/metronomesettings.h"
#include "engine/midi/effects.h"
#include "engine/midi/logical.h"
#include "engine/midi/modifiers.h"
#include "engine/midi/quantizesettings.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"
#include "plugin/events.h"
#include "plugin/extensions.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

// The project document: a tree of objects with stable ids. Only the engine's command thread reads and changes it,
// through the commands in projectmodel.cpp; the audio thread gets a compiled RenderSnapshot instead.
namespace gnubase::engine
{
	class ProjectModel;

	// Identifies an object in a project. Ids are never reused within a project; 0 means none.
	using ObjectId = uint64_t;

	// A plugin id names a plugin as slot and instrument fields store it: "<format>:<id>", e.g.
	// "clap:com.example.Synth". GNUbase's built-in instruments are named by their bare id instead.
	inline bool isPluginId(const std::string& id)
	{
		const auto colon = id.find(':');
		return colon != std::string::npos && colon != 0 && colon + 1 < id.size();
	}

	// The most audio channels a media file can have: fourth-order Ambisonics'. Busses and channels have a
	// ChannelFormat.
	inline constexpr int g_maxAudioChannels = static_cast<int>(g_maxFormatSpeakers);

	// A channel has at most this many plugin slots (reference manual p. 544).
	inline constexpr size_t g_maxSlots = 16;

	enum class BusDirection : uint8_t
	{
		Input,
		Output,
	};

	enum class TrackType : uint8_t
	{
		Audio,
		Instrument,
		Midi,
		Folder,    // contains other tracks; has a channel only if its group channel is on
		Group,     // sums the channels routed to it; holds no events
		Effect,    // receives sends; holds no events
		Marker,    // holds markers; has no channel and stays at the top level
		Ruler,     // shows a ruler in a time format of its own; has no channel
		Tempo,     // shows and edits the project's tempo track; has no channel, stays at the top level, at most one
		Signature, // shows and edits the project's time signatures; has no channel, stays at the top level, at most one
		Vca,       // a VCA fader (docs/features/link-groups.md): a channel without audio that controls a link group
		Arranger,  // holds the arranger events (#167); has no channel, stays at the top level, at most one
		Transpose, // holds the transpose events (#168); has no channel, stays at the top level, at most one
		Chord,     // holds the chord and scale events (#173); has no channel, stays at the top level, at most one
		RackInstrument, // an instrument return with automation, played by separate MIDI tracks; holds no parts
		Video, // holds the video events (#198, reference manual pp. 166, 1526-1542); has no channel, at most two
	};

	inline bool hostsInstrument(TrackType type)
	{
		return type == TrackType::Instrument || type == TrackType::RackInstrument;
	}

	// The time formats of ruler tracks, as the event display's ruler names them.
	inline constexpr std::array<const char*, 5> g_rulerTimeFormats = {
		"barsBeats", "seconds", "timecode", "samples", "userFrames"};

	// A project has at most this many marker tracks.
	inline constexpr int g_maxMarkerTracks = 10;

	// A project has at most this many video tracks (reference manual p. 1528).
	inline constexpr int g_maxVideoTracks = 2;

	enum class StereoPanner : uint8_t
	{
		Balance,  // turns down the side panned away from
		Combined, // pans the left and the right channel each on its own, linked or apart
	};

	// The channel strip's sections before the fader (#107, docs/features/channel-strip.md): the pre section's gain,
	// phase and cut filters, the four-band equalizer and the strip's dynamics. All of them start off, so a new
	// channel passes its audio unchanged.
	struct CutFilter
	{
		bool on = false;
		double frequency = 20.0; // Hz: a low cut from 20 to 20000, a high cut from 50 to 20000
		int slope = 12;          // dB per octave: 6, 12, 24, 36 or 48
	};

	enum class EqBandType : uint8_t
	{
		Bell,
		LowShelf,  // band 1
		HighShelf, // band 4
		LowCut,    // band 1, 12 dB per octave
		HighCut,   // band 4, 12 dB per octave
	};

	struct EqBand
	{
		bool on = false;
		EqBandType type = EqBandType::Bell;
		double frequency = 1000.0; // Hz, 20 to 20000
		double gain = 0.0;         // dB, -24 to 24
		double q = 1.0;            // 0.1 to 12
	};

	struct StripGate
	{
		bool on = false;
		double threshold = -40.0; // dB, -80 to 0
		double range = -80.0;     // dB, -80 to 0: the gain while closed
		double attack = 0.1;      // ms, 0.01 to 100
		double release = 100.0;   // ms, 1 to 4000
	};

	struct StripCompressor
	{
		bool on = false;
		double threshold = -20.0; // dB, -60 to 0
		double ratio = 4.0;       // 1 to 20
		double attack = 10.0;     // ms, 0.1 to 100
		double release = 100.0;   // ms, 10 to 2000
		double makeup = 0.0;      // dB, 0 to 24
	};

	struct StripLimiter
	{
		bool on = false;
		double threshold = 0.0; // dB, -30 to 0: no sample leaves above it
		double release = 50.0;  // ms, 1 to 1000
	};

	// The settings of the strip's modules beside the gate, the compressor and the brickwall limiter (#3370, reference
	// manual pp. 485-488), all numbers, switches 0 or 1 and types the choice's index, with their ranges
	// (stripParameters) and keys (g_stripFields) in stripparameters.h.
	struct StripModules
	{
		double toolsOn = 0.0;
		double toolsType = 0.0;          // the de-esser or the envelope shaper
		double deEsserThreshold = -30.0; // dB
		double deEsserReduction = 50.0;  // %: how much of what is above the threshold goes
		double deEsserAuto = 0.0;        // the threshold follows the signal's level
		double deEsserRelease = 50.0;    // ms
		double deEsserLow = 5000.0;      // Hz: the band's edges
		double deEsserHigh = 12000.0;    // Hz
		double deEsserSolo = 0.0;        // plays the band only
		double deEsserDiff = 0.0;        // plays what the de-esser takes away
		double shaperAttack = 0.0;       // dB
		double shaperLength = 20.0;      // ms, of the attack
		double shaperRelease = 0.0;      // dB
		double shaperOutput = 0.0;       // dB
		double saturationOn = 0.0;
		double saturationType = 0.0;     // tape, tube or the tape machine, whose settings are its own
		double saturationDrive = 6.0;    // dB
		double saturationLow = 0.0;      // dB, of a low shelf
		double saturationHigh = 20000.0; // Hz, of a high cut, off at the highest
		double saturationDual = 0.0;     // tape: two machines, one after the other
		double saturationAutoGain = 1.0; // tape: takes half of the drive back
		double saturationOutput = 0.0;   // dB
		double limiterType = 0.0;        // the brickwall limiter, the maximizer or the standard limiter
		double maximizerOptimize = 0.0;  // dB: the gain into the limiting
		double maximizerMix = 100.0;     // %
		double maximizerOutput = 0.0;    // dB: the highest level
		double maximizerSoftClip = 0.0;
		double maximizerMode = 0.0;     // classic or modern, which has the release and the recovery
		double maximizerRelease = 50.0; // ms
		double maximizerRecover = 50.0; // %
		double limiterAutoRelease = 0.0;
		double standardInput = 0.0;    // dB, the standard limiter's from here on
		double standardOutput = 0.0;   // dB: the highest level
		double standardRelease = 50.0; // ms
		double standardAutoRelease = 0.0;
		double gateAutoRelease = 0.0;
		double gateFilter = 0.0;            // the gate hears a band of its input only
		double gateFilterFrequency = 500.0; // Hz
		double gateFilterQ = 1.0;
		double gateListen = 0.0;    // plays what the filter lets the gate hear
		double gateSideChain = 0.0; // the gate hears its side-chain sources (Channel::stripSideChain), and so on
		double compressorSideChain = 0.0;
		double toolsSideChain = 0.0;
		double compressorType = 0.0; // the standard, the tube or the vintage compressor
		double compressorAutoRelease = 0.0;
		double compressorAutoMakeup = 0.0;
		double compressorSoftKnee = 1.0;  // the curve bends over 6 dB around the threshold, not at it
		double compressorHighRatio = 0.0; // 20:1 instead of the ratio
		double compressorHold = 0.0;      // ms: how long the reduction stays before the release begins
		double compressorAnalysis = 0.0;  // %: what it detects, from the peaks at 0 to the RMS level at 100
		double compressorDryMix = 0.0;    // %: how much of its input is added to what it plays
		double tubeInput = 0.0;           // dB: pushes the signal over the fixed threshold
		double tubeDrive = 1.0;           // dB
		double tubeOutput = 0.0;          // dB
		double tubeAttack = 1.0;          // ms
		double tubeRelease = 500.0;
		double tubeAutoRelease = 0.0;
		double tubeMix = 50.0;       // %
		double tubeCharacter = 0.0;  // %
		double tubeRatio = 0.0;      // low or high
		double tubeFilter = 0.0;     // as the gate's
		double tubeFilterType = 1.0; // low-pass, band-pass or high-pass
		double tubeFilterFrequency = 500.0;
		double tubeFilterQ = 1.0;
		double tubeListen = 0.0;
		double vintageInput = 0.0; // as the tube compressor's
		double vintageOutput = 0.0;
		double vintageAttack = 1.0;
		double vintageRelease = 500.0;
		double vintageAutoRelease = 0.0;
		double vintagePunch = 0.0; // the start of a sound passes even with a short attack
		double vintageMix = 100.0;
		double vintageRatio = 0.0;    // 2:1, 4:1, 8:1 or 20:1
		double tapeSaturation = 25.0; // %
		double tapeLow = 20.0;        // Hz: the edges of the band that is saturated
		double tapeHigh = 20000.0;    // Hz
		double tapeHighAdjust = 0.0;  // dB: a high shelf on the saturated band
		double tapeHighAdjustOn = 1.0;
		double tapeSolo = 0.0;   // plays the band only
		double tapeOutput = 0.0; // dB
	};

	// The strip's modules that hear their side-chain sources (Channel::stripSideChain), as SideChainSource::input
	// (reference manual pp. 482-486): the compressor of whatever type, and the de-esser or the envelope shaper.
	struct StripSideChain
	{
		enum Input : uint8_t
		{
			Gate,
			Compressor,
			Tools,
		};
	};
	inline constexpr std::array<const char*, 3> g_stripSideChains = {"gate", "compressor", "tools"};
	// The side-chain input of an output, a direct route or a send says from here on that it goes into the strip of the
	// channel that is its destination: this plus StripSideChain's. A plugin has fewer inputs.
	inline constexpr uint32_t g_stripSideChainInput = 1000;

	// The strip's modules in the order the signal passes them, which the user can change (pp. 481, 504). The equalizer
	// is one of them, though its settings are a section of their own.
	enum class StripPlace : uint8_t
	{
		Gate,
		Compressor,
		Equalizer,
		Tools,
		Saturation,
		Limiter,
	};
	inline constexpr std::array<const char*, 6> g_stripPlaces = {
		"gate", "compressor", "equalizer", "tools", "saturation", "limiter"};
	using StripOrder = std::array<StripPlace, g_stripPlaces.size()>;
	inline constexpr StripOrder g_stripOrder = {StripPlace::Gate, StripPlace::Compressor, StripPlace::Equalizer,
		StripPlace::Tools, StripPlace::Saturation, StripPlace::Limiter};

	// Whether the signal passes a module after the limiter, whose look-ahead has delayed it there.
	inline bool isAfterLimiter(const StripOrder& order, StripPlace place)
	{
		for (const StripPlace each : order)
			if (each == place || each == StripPlace::Limiter)
				return each != place;
		return false;
	}

	struct ChannelSections
	{
		double gain = 0.0;  // the pre gain, dB, -24 to 24
		bool phase = false; // inverts the polarity
		CutFilter lowCut{false, 20.0, 12};
		CutFilter highCut{false, 20000.0, 12};
		bool eqBypass = false;
		std::array<EqBand, 4> eq = {
			{{false, EqBandType::LowShelf, 100.0, 0.0, 0.71}, {false, EqBandType::Bell, 500.0, 0.0, 1.0},
				{false, EqBandType::Bell, 2000.0, 0.0, 1.0}, {false, EqBandType::HighShelf, 8000.0, 0.0, 0.71}}};
		StripGate gate;
		StripCompressor compressor;
		StripLimiter limiter;
		StripModules modules;
		StripOrder stripOrder = g_stripOrder;
		bool stripPreInserts = false; // the modules are before the insert slots instead of after the pre-fader ones
		SurroundPan surround;         // an audio channel's; busses have no panner
		SpeakerStates speakers;       // its destination speakers' solo, mute and disable (p. 829); no panner, none
		// The format converter that takes the place of the panner where the channel is wider than its destination
		// (#188, reference manual p. 835). Busses have none.
		FormatConverter converter;
	};

	// One of a plugin's side-chain sources (#74, reference manual pp. 558-561, 996-997): a send from another channel
	// into one of the plugin's side-chain inputs, at a level, before or after the source channel's fader.
	struct SideChainSource
	{
		uint32_t input = 0;    // the plugin's side-chain input, 0 for its first
		ObjectId channel = 0;  // the channel its audio comes from
		double level = 0.0;    // dB, from g_minChannelVolume (silence) to the project's maximum volume
		bool preFader = false; // from before the channel's fader
		bool enabled = true;

		bool operator==(const SideChainSource& other) const
		{
			return input == other.input && channel == other.channel && level == other.level &&
				preFader == other.preFader && enabled == other.enabled;
		}
	};

	// An output bus's extra hardware mapping. Slot 1 uses the bus's existing format and ports.
	struct HardwareRoute
	{
		ChannelFormat format = ChannelFormat::Stereo;
		std::vector<std::string> ports;
		bool operator==(const HardwareRoute& other) const { return format == other.format && ports == other.ports; }
	};

	struct HardwareRouting
	{
		std::array<HardwareRoute, 7> destinations = {};
		uint8_t actives = 1;
		bool summing = false;
		bool operator==(const HardwareRouting& other) const
		{
			return destinations == other.destinations && actives == other.actives && summing == other.summing;
		}
	};

	// A connection to the audio hardware, e.g. "Stereo Out" (docs/features/busses.md).
	struct Bus
	{
		ObjectId id = 0;
		std::string name;
		BusDirection direction = BusDirection::Output;
		ChannelFormat format = ChannelFormat::Stereo;
		// The device port each channel uses, by name; empty for none. No ports at all: the bus takes consecutive
		// device ports in bus order. Child busses have none: they use their parent's.
		std::vector<std::string> ports;
		ObjectId parent = 0;             // child busses: a top-level bus, or a group/effect channel (output direction)
		std::vector<int> parentChannels; // child busses: the parent's channel each of its channels is
		bool mainMix = false;            // the default output; exactly one top-level output bus has it
		double volume = 0.0;             // the fader, in dB from g_minChannelVolume to the project's maximum volume
		ChannelSections sections = {};
		HardwareRouting directRouting = {};
		// Write Automation (W): every section parameter of the bus writes, as a track's does (#2339).
		bool writeAutomation = false;
		// Top-level busses: the insert slots (master effects and input effects, reference manual p. 545), as
		// Channel::slots.
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::vector<ObjectId> slots = {};
		size_t preFaderSlots = g_maxSlots; // as Channel::preFaderSlots
		// As Channel::stripSideChain. NOLINTNEXTLINE(readability-redundant-member-init): as above
		std::vector<SideChainSource> stripSideChain = {};
	};

	// Whether the bus has direct routing slots to hardware ports (changeHardwareRouting): a top-level output bus.
	inline bool hasHardwareRouting(const Bus& bus)
	{
		return bus.parent == 0 && bus.direction == BusDirection::Output;
	}

	inline bool operator==(const CutFilter& a, const CutFilter& b)
	{
		return std::tie(a.on, a.frequency, a.slope) == std::tie(b.on, b.frequency, b.slope);
	}

	inline bool operator==(const EqBand& a, const EqBand& b)
	{
		return std::tie(a.on, a.type, a.frequency, a.gain, a.q) == std::tie(b.on, b.type, b.frequency, b.gain, b.q);
	}

	inline bool operator==(const StripGate& a, const StripGate& b)
	{
		return std::tie(a.on, a.threshold, a.range, a.attack, a.release) ==
			std::tie(b.on, b.threshold, b.range, b.attack, b.release);
	}

	inline bool operator==(const StripCompressor& a, const StripCompressor& b)
	{
		return std::tie(a.on, a.threshold, a.ratio, a.attack, a.release, a.makeup) ==
			std::tie(b.on, b.threshold, b.ratio, b.attack, b.release, b.makeup);
	}

	inline bool operator==(const StripLimiter& a, const StripLimiter& b)
	{
		return std::tie(a.on, a.threshold, a.release) == std::tie(b.on, b.threshold, b.release);
	}

	inline bool operator==(const StripModules& a, const StripModules& b)
	{
		return std::tie(a.toolsOn, a.toolsType, a.deEsserThreshold, a.deEsserReduction, a.deEsserAuto, a.deEsserRelease,
				   a.deEsserLow, a.deEsserHigh, a.deEsserSolo, a.deEsserDiff, a.shaperAttack, a.shaperLength,
				   a.shaperRelease, a.shaperOutput, a.saturationOn, a.saturationType, a.saturationDrive,
				   a.saturationLow, a.saturationHigh, a.saturationDual, a.saturationAutoGain, a.saturationOutput,
				   a.limiterType, a.maximizerOptimize, a.maximizerMix, a.maximizerOutput, a.maximizerSoftClip,
				   a.maximizerMode, a.maximizerRelease, a.maximizerRecover, a.limiterAutoRelease, a.standardInput,
				   a.standardOutput, a.standardRelease, a.standardAutoRelease, a.gateAutoRelease, a.gateFilter,
				   a.gateFilterFrequency, a.gateFilterQ, a.gateListen, a.gateSideChain, a.compressorSideChain,
				   a.toolsSideChain, a.compressorType, a.compressorAutoRelease, a.compressorAutoMakeup, a.tubeInput,
				   a.tubeDrive, a.tubeOutput, a.tubeAttack, a.tubeRelease, a.tubeAutoRelease, a.tubeMix,
				   a.tubeCharacter, a.tubeRatio, a.tubeFilter, a.tubeFilterType, a.tubeFilterFrequency, a.tubeFilterQ,
				   a.tubeListen, a.vintageInput, a.vintageOutput, a.vintageAttack, a.vintageRelease,
				   a.vintageAutoRelease, a.vintagePunch, a.vintageMix, a.vintageRatio, a.compressorSoftKnee,
				   a.compressorHighRatio, a.compressorHold, a.compressorAnalysis, a.compressorDryMix, a.tapeSaturation,
				   a.tapeLow, a.tapeHigh, a.tapeHighAdjust, a.tapeHighAdjustOn, a.tapeSolo, a.tapeOutput) ==
			std::tie(b.toolsOn, b.toolsType, b.deEsserThreshold, b.deEsserReduction, b.deEsserAuto, b.deEsserRelease,
				b.deEsserLow, b.deEsserHigh, b.deEsserSolo, b.deEsserDiff, b.shaperAttack, b.shaperLength,
				b.shaperRelease, b.shaperOutput, b.saturationOn, b.saturationType, b.saturationDrive, b.saturationLow,
				b.saturationHigh, b.saturationDual, b.saturationAutoGain, b.saturationOutput, b.limiterType,
				b.maximizerOptimize, b.maximizerMix, b.maximizerOutput, b.maximizerSoftClip, b.maximizerMode,
				b.maximizerRelease, b.maximizerRecover, b.limiterAutoRelease, b.standardInput, b.standardOutput,
				b.standardRelease, b.standardAutoRelease, b.gateAutoRelease, b.gateFilter, b.gateFilterFrequency,
				b.gateFilterQ, b.gateListen, b.gateSideChain, b.compressorSideChain, b.toolsSideChain, b.compressorType,
				b.compressorAutoRelease, b.compressorAutoMakeup, b.tubeInput, b.tubeDrive, b.tubeOutput, b.tubeAttack,
				b.tubeRelease, b.tubeAutoRelease, b.tubeMix, b.tubeCharacter, b.tubeRatio, b.tubeFilter,
				b.tubeFilterType, b.tubeFilterFrequency, b.tubeFilterQ, b.tubeListen, b.vintageInput, b.vintageOutput,
				b.vintageAttack, b.vintageRelease, b.vintageAutoRelease, b.vintagePunch, b.vintageMix, b.vintageRatio,
				b.compressorSoftKnee, b.compressorHighRatio, b.compressorHold, b.compressorAnalysis, b.compressorDryMix,
				b.tapeSaturation, b.tapeLow, b.tapeHigh, b.tapeHighAdjust, b.tapeHighAdjustOn, b.tapeSolo,
				b.tapeOutput);
	}

	inline bool operator==(const ChannelSections& a, const ChannelSections& b)
	{
		return std::tie(a.gain, a.phase, a.lowCut, a.highCut, a.eqBypass, a.eq, a.gate, a.compressor, a.limiter,
				   a.modules, a.stripOrder, a.stripPreInserts, a.surround, a.speakers, a.converter) ==
			std::tie(b.gain, b.phase, b.lowCut, b.highCut, b.eqBypass, b.eq, b.gate, b.compressor, b.limiter, b.modules,
				b.stripOrder, b.stripPreInserts, b.surround, b.speakers, b.converter);
	}

	// One of an audio channel's sends (reference manual pp. 552-557): a share of its audio, before or after its fader,
	// for a group or effect channel.
	struct Send
	{
		ObjectId destination =
			0; // a group or effect channel, a plugin's or strip's side-chain input (isSideChainDestination), or 0
		bool on = false;
		double level = 0.0;    // dB, from g_minChannelVolume (silence) to the project's maximum volume
		bool preFader = false; // before the fader, so it doesn't follow the fader or the mute button
		double pan = 0.0;
		double panLeft = -1.0;
		double panRight = 1.0;
		StereoPanner panner = StereoPanner::Balance;
		bool linkPan = false;        // follows the channel's pan values instead of this send's
		SurroundPan surround = {};   // its surround panner, when its destination is wider than stereo
		SpeakerStates speakers = {}; // that panner's destination speakers' solo, mute and disable (p. 829)
		uint32_t sideChainInput = 0; // which of the plugin's side-chain inputs, when its destination is one (#74)
	};

	inline bool operator==(const Send& a, const Send& b)
	{
		return std::tie(a.destination, a.on, a.level, a.preFader, a.pan, a.panLeft, a.panRight, a.panner, a.linkPan,
				   a.surround, a.speakers, a.sideChainInput) ==
			std::tie(b.destination, b.on, b.level, b.preFader, b.pan, b.panLeft, b.panRight, b.panner, b.linkPan,
				b.surround, b.speakers, b.sideChainInput);
	}

	// An audio channel has this many sends: the reference has eight (reference manual p. 542), GNUbase sixteen (#1864).
	inline constexpr size_t g_maxSends = 16;

	// One of an audio channel's eight cue sends (#1865, docs/features/control-room.md): a share of its audio for a cue
	// mix, before or after its fader, at a level and pan.
	struct CueSend
	{
		bool on = false;
		double level = 0.0;          // dB, from g_minChannelVolume (silence) to the project's maximum volume
		double pan = 0.0;            // -1 left, 0 center, 1 right
		bool preFader = false;       // before the fader, so it doesn't follow the fader or the mute button
		SurroundPan surround = {};   // its surround panner, when its cue mix is wider than stereo
		SpeakerStates speakers = {}; // that panner's destination speakers' solo, mute and disable (p. 829)
		// The format converter that takes the place of its panner where the channel is wider than its cue mix
		// (#188, reference manual p. 831).
		FormatConverter converter;
	};

	inline bool operator==(const CueSend& a, const CueSend& b)
	{
		return std::tie(a.on, a.level, a.pan, a.preFader, a.surround, a.speakers, a.converter) ==
			std::tie(b.on, b.level, b.pan, b.preFader, b.surround, b.speakers, b.converter);
	}

	// A project has at most this many cue mixes (#1865).
	inline constexpr size_t g_maxCueMixes = 8;

	// A cue mix: one of up to eight cue channels that play cue sends to its device ports (#1865).
	struct CueMix
	{
		ObjectId id = 0;
		uint8_t slot = 0; // 1 to g_maxCueMixes, its number, which its cue sends are keyed by
		std::string name;
		ChannelFormat format = ChannelFormat::Stereo;
		std::vector<std::string> ports; // the device port of each channel by name; empty for none
	};

	inline bool operator==(const CueMix& a, const CueMix& b)
	{
		return std::tie(a.id, a.slot, a.name, a.format, a.ports) == std::tie(b.id, b.slot, b.name, b.format, b.ports);
	}

	// An audio channel has this many direct routing slots (reference manual p. 492).
	inline constexpr size_t g_maxDirectRoutes = 8;

	// An audio channel's direct routing (reference manual pp. 492-494): up to eight destinations after the fader and
	// panner. The first slot mirrors Channel::output; the other slots are in destinations. actives has a bit for each
	// active slot, and unless summing only one slot is active.
	struct DirectRouting
	{
		std::array<ObjectId, g_maxDirectRoutes - 1> destinations = {};
		uint8_t actives = 1;
		bool summing = false;
		// Per slot, the first one's for Channel::output: which of the plugin's side-chain inputs it plays into, 0 for
		// the first, when its destination is one (#74), else 0.
		std::array<uint32_t, g_maxDirectRoutes> sideChainInputs = {};
	};

	inline bool operator==(const DirectRouting& a, const DirectRouting& b)
	{
		return a.destinations == b.destinations && a.actives == b.actives && a.summing == b.summing &&
			a.sideChainInputs == b.sideChainInputs;
	}

	inline bool operator!=(const DirectRouting& a, const DirectRouting& b)
	{
		return !(a == b);
	}

	// A pad of a drum track's drum machine (#182): its name, or empty for its sample's or a General MIDI sound's, the
	// pool clip it plays, or 0, and the note whose General MIDI sound names it without either: a copy's goes by the
	// sound of the pad it was copied from (drum.copyPad, #1567), -1 by its own note's. And its color, "#rrggbb" or
	// empty for none (Set Color, reference manual pp. 942-943).
	struct DrumPad
	{
		std::string name;
		ObjectId sample = 0;
		int sound = -1;
		std::string color;

		bool operator==(const DrumPad& other) const
		{
			return name == other.name && sample == other.sample && sound == other.sound && color == other.color;
		}
		bool operator!=(const DrumPad& other) const { return !(*this == other); }
	};

	// A note's expression type: a common expression or MIDI kind (below g_pointExpressionCount, named by
	// g_pointExpressionNames), or a plugin's own expression, id from plugin::g_firstPluginExpression on, named
	// "plugin<id>" (#1516). Values of a plugin's own expression are in the plugin's unit, which only the plugin knows.
	inline constexpr size_t g_pointExpressionCount =
		static_cast<size_t>(plugin::expressionId(plugin::NoteExpression::MidiControlLast)) + 1;

	constexpr bool isKnownExpression(uint32_t type)
	{
		return type < g_pointExpressionCount;
	}

	constexpr bool isPluginExpression(uint32_t type)
	{
		return type >= plugin::g_firstPluginExpression;
	}

	constexpr bool isValidExpression(uint32_t type)
	{
		return isKnownExpression(type) || isPluginExpression(type);
	}

	// The name a note's expression point has in JSON and project files: a known expression's name, or "plugin<id>".
	std::string expressionTypeName(uint32_t type);
	// The type a name denotes, or none for one that is no expression's name or plugin id.
	std::optional<uint32_t> expressionFromName(std::string_view name);

	// The range of an expression's values in its unit: volume a linear gain 0-4, tuning semitones from -120 to 120,
	// the others 0-1. A plugin's own expressions have only the range the plugin reports.
	constexpr std::pair<double, double> expressionRange(uint32_t type)
	{
		if (type == plugin::expressionId(plugin::NoteExpression::Tuning))
			return {-120.0, 120.0};
		return {0.0, type == plugin::expressionId(plugin::NoteExpression::Volume) ? 4.0 : 1.0};
	}

	constexpr std::pair<double, double> expressionRange(plugin::NoteExpression type)
	{
		return expressionRange(plugin::expressionId(type));
	}

	// A MIDI or instrument track's input assignment of an expression (#1513, reference manual p. 1301): the MIDI
	// Message mapped to it, as midi::MpeSetup::messages has them (a controller, pitch bend or aftertouch), or none,
	// and the range of the expression's values, in its unit, that the message's values go over.
	struct ExpressionInput
	{
		// In addition to MpeSetup's controller, pitch bend and aftertouch message numbers.
		static constexpr uint8_t g_polyPressure = 130;
		std::optional<uint8_t> message = std::nullopt;
		double min = 0.0;
		double max = 1.0;

		bool operator==(const ExpressionInput& other) const
		{
			return message == other.message && min == other.min && max == other.max;
		}
		bool operator!=(const ExpressionInput& other) const { return !(*this == other); }

		// No message and the expression's whole range.
		static ExpressionInput none(plugin::NoteExpression type)
		{
			const auto [min, max] = expressionRange(type);
			return {std::nullopt, min, max};
		}
	};

	// A MIDI or instrument track's note expression setup (#1513, pp. 1300-1302,
	// docs/features/note-expression-setup.md): bypass plays its notes without their expression, inputs has the
	// expressions' input assignments other than ExpressionInput::none, and hidden the expressions the inspector's
	// visibility hides from the note expression editor and the note display (#2120, p. 1301), and colors the
	// expressions' Parameter Colors, "#rrggbb", which the key editor draws them in (p. 1301); the others have the
	// theme's. recordMidi, overdub and latchBuffer are the Global section's Record MIDI as Note Exp., Overdub Note
	// Exp. and Latch Buffer (#1515, pp. 1302, 1307).
	struct NoteExpressionSetup
	{
		bool bypass = false;
		bool recordMidi = false;
		bool overdub = false;
		bool latchBuffer = false;
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::map<plugin::NoteExpression, ExpressionInput> inputs = {};
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::set<plugin::NoteExpression> hidden = {};
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::map<plugin::NoteExpression, std::string> colors = {};

		bool operator==(const NoteExpressionSetup& other) const
		{
			return bypass == other.bypass && recordMidi == other.recordMidi && overdub == other.overdub &&
				latchBuffer == other.latchBuffer && inputs == other.inputs && hidden == other.hidden &&
				colors == other.colors;
		}
	};

	// A plugin or hosted instrument has at most this many side-chain sources (#74).
	inline constexpr size_t g_maxSideChainSources = 8;

	// The most side-chain input buses a plugin can have (#74).
	inline constexpr uint32_t g_maxSideChainInputs = 64;

	// The side-chain input of a channel's Ambisonics decoder (pp. 861, 865, #190): its port among a channel node's
	// side-chain buses, after the hosted instrument's and the modulators' (g_maxModulators of them, which
	// rendersnapshot.cpp holds this to).
	inline constexpr uint32_t g_decoderSideChainInput = g_maxSideChainInputs + 8;

	// The further output of a hosted instrument that a rack return plays (#73, Activate Outputs, reference manual pp.
	// 74, 987): an audio output port of the plugin on another channel.
	struct InstrumentOutput
	{
		ObjectId channel = 0; // the instrument's channel, or 0 for none
		uint32_t output = 0;  // the plugin's output port

		bool operator==(const InstrumentOutput& other) const
		{
			return channel == other.channel && output == other.output;
		}
	};

	// The mixer channel of a track. MIDI tracks have a MIDI channel: no audio channels, and their output is an
	// instrument track's or standalone rack instrument's channel.
	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct Channel
	{
		ObjectId id = 0;
		ObjectId track = 0;
		ChannelFormat format = ChannelFormat::Stereo; // the speaker arrangement; None for MIDI
		ObjectId input = 0;     // audio tracks: an input bus, an output bus, a group or an effect channel, or 0
		ObjectId output = 0;    // an output bus or a group channel; MIDI: an instrument channel; or 0
		std::string instrument; // instrument tracks and rack returns: the built-in instrument or a plugin id, or empty
		double volume = 0.0;    // the fader, in dB from g_minChannelVolume to g_maxChannelVolume
		double pan = 0.0;       // mono channels' position, stereo channels' balance: -1 left, 0 center, 1 right
		StereoPanner panner = StereoPanner::Balance; // stereo channels
		double panLeft = -1.0; // the combined panner's positions of the left and the right channel, -1 to 1
		double panRight = 1.0;
		bool panBypass = false; // mono channels play at the center, stereo ones hard left and right
		// Ambisonics channels: the channel whose post-fader audio goes into its decoder's side-chain input, which the
		// decoder adds to its output unturned by the head tracking (reference manual pp. 861, 865, #190): the
		// head-locked signal, e.g. background music. 0 for none.
		ObjectId decoderSideChain = 0;
		// Mono audio tracks: the one channel of their input bus that they take (reference manual p. 472), counted from
		// 0, or none: the whole input. singleInputChannel says whether it applies.
		std::optional<int> inputChannel = std::nullopt;
		// MIDI channels: the MIDI volume (CC 7) and pan (CC 10, 64 is the center) sent to the instrument, 0 to 127;
		// none sends nothing, which leaves the instrument's own.
		std::optional<int> midiVolume = std::nullopt;
		std::optional<int> midiPan = std::nullopt;
		// MIDI channels: the program (0 to 127) and bank (0 to 16383) sent to the instrument, none: nothing, and the
		// installed MIDI device (user setting midi.devices) whose patches choose them, by name, or empty
		// (docs/features/midi-devices.md). A channel that plays an external instrument has a program and bank too,
		// for the instrument's own MIDI device.
		std::optional<int> program = std::nullopt;
		std::optional<int> bank = std::nullopt;
		// MIDI channels: the MIDI channel (0 to 15) that the program, bank, MIDI volume and pan go out on, or none:
		// Any, which sends them on channel 1 (docs/features/mixer.md).
		std::optional<int> midiChannel = std::nullopt;
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::string device = {};
		// MIDI channels: the MIDI output port they play to instead of output, by its key in midi.portSettings
		// (backend/out/id), or empty (docs/features/midi-output.md).
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::string midiPort = {};
		// MIDI and instrument tracks: the MIDI modifiers, which change how the track's notes play
		// (docs/features/midi-modifiers.md).
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		midi::Modifiers modifiers = {};
		// MIDI and instrument tracks: the MIDI inserts and sends, the built-in MIDI effects that play the track's
		// events (docs/features/midi-effects.md). NOLINTNEXTLINE(readability-redundant-member-init): see
		// instrumentParameters
		midi::EffectRack midiInserts = {};
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		midi::EffectRack midiSends = {};
		// MIDI and instrument tracks: the input transformer, which changes what their MIDI input plays
		// (docs/features/midi-rules.md). NOLINTNEXTLINE(readability-redundant-member-init): see
		// instrumentParameters
		midi::InputTransformer inputTransformer = {};
		// MIDI and instrument tracks: the note expression setup.
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		NoteExpressionSetup noteExpression = {};
		// The values set for the instrument's parameters (parameter.set), by parameter id; the others are at their
		// defaults. A new instrument starts with none.
		// The initializer lets Channel{...} leave it out without GCC's and Clang's -Wmissing-field-initializers, like
		// the members above with default values.
		// NOLINTNEXTLINE(readability-redundant-member-init): see above
		std::map<uint32_t, double> instrumentParameters = {};
		// The sources of the hosted instrument's side-chain inputs (#74), each a send from a channel, summed in this
		// order.
		// NOLINTNEXTLINE(readability-redundant-member-init): see above
		std::vector<SideChainSource> instrumentSideChain = {};
		std::optional<bool> instrumentSideChainEnabled = std::nullopt;
		// The sources of the strip's dynamics, whose inputs are StripSideChain's (#3370).
		// NOLINTNEXTLINE(readability-redundant-member-init): see above
		std::vector<SideChainSource> stripSideChain = {};

		void clearInstrumentSideChain()
		{
			instrumentSideChain.clear();
			instrumentSideChainEnabled.reset();
		}
		// Rack returns without an instrument of their own: the further output of another channel's instrument they
		// play. NOLINTNEXTLINE(readability-redundant-member-init): see above
		InstrumentOutput instrumentOutput = {};
		// A hosted plugin instrument's own state from a file (#73), loaded before instrumentParameters; none: its
		// defaults. Shared, since copies of the project (undo, render snapshots) don't change it.
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::shared_ptr<const std::vector<uint8_t>> instrumentState = {};
		// Sampler tracks, instrument tracks that play the built-in sampler (#180): the pool clip whose media file the
		// sampler plays, or 0 for none (docs/features/sampler-track.md).
		ObjectId sample = 0;
		// Instrument A/B Settings (reference manual pp. 713, 982). While settingsB, instrumentParameters
		// are the B settings and otherParameters the A ones, else the other way round; none until the first switch,
		// which starts B as a copy of A.
		bool settingsB = false;
		std::optional<std::map<uint32_t, double>> otherParameters = std::nullopt;
		// The inactive bank's plugin state. Built-in instruments only keep their parameter values.
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::shared_ptr<const std::vector<uint8_t>> otherInstrumentState = {};
		// Drum tracks, instrument tracks that play the built-in drum machine (#182): the pads with a name or a
		// sample, by pad, which is the MIDI note that plays it (docs/features/drum-track.md).
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::map<int, DrumPad> pads = {};
		// Audio, MIDI and instrument tracks: the monitor and record enable buttons
		// (docs/features/latency-and-monitoring.md, docs/features/midi-recording.md).
		bool monitor = false;
		bool recordEnable = false;
		// Whether the track is record-enabled because it is selected (recording.followSelection,
		// docs/features/midi-recording.md). Not saved and not compared (operator==), so that no undo step has it.
		bool recordFollows = false;
		bool armed() const { return recordEnable || recordFollows; }
		// MIDI and instrument tracks: where their MIDI input comes from, "all" (all MIDI inputs), "chordPads" (only
		// the chord pads, reference manual p. 1367), "none", or a single MIDI input port, by its midi.portSettings key
		// such as "dummy/in/Keys" (p. 348, #641).
		std::string midiInput = "all";
		// MIDI and instrument tracks: move recorded notes and controllers later by the live playback latency
		// (docs/features/midi-recording.md).
		bool latencyCompensation = false;
		// Audio, MIDI and instrument tracks: Delay (reference manual p. 171), in ms from -g_maxTrackDelay to
		// g_maxTrackDelay: the track's events play that much later, or earlier if negative, without moving
		// (docs/features/playback.md).
		double delay = 0.0;
		// The mute and solo buttons (docs/features/solo-mute-listen.md): a muted channel is silent, unless mute
		// automation plays (docs/features/automation.md); while any channel is soloed, only soloed ones, where they
		// play through and what plays into them are heard, and channels with solo defeat, with where they play through.
		// A listening channel also plays on the monitoring bus.
		bool mute = false;
		bool solo = false;
		bool soloDefeat = false;
		bool listen = false;
		// Audio channels: the plugin slots, from top to bottom. The first preFaderSlots pass the audio before the
		// fader; the others pass it after the fader (reference manual pp. 477, 544).
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::vector<ObjectId> slots = {};
		// Audio channels: how many of the slots, from the top, are before the fader; the rest are after it
		// (reference manual pp. 477, 544). 0 to g_maxSlots; every slot is before the fader by default.
		size_t preFaderSlots = g_maxSlots;
		// The notepad (reference manual p. 168): the user's notes on the channel, in the inspector and the mixer.
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::string notes = {};
		// Audio channels: the strip's sections before the fader. Pre runs before the plugin slots, the equalizer and
		// the dynamics after them.
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		ChannelSections sections = {};
		// Audio channels: the sends, in the order of their numbers 1 to 16.
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::array<Send, g_maxSends> sends = {};
		// Audio channels: the sends to the cue mixes, by their slot numbers 1 to 8.
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		std::array<CueSend, g_maxCueMixes> cueSends = {};
		// Audio channels: while this is on, none of the channel's cue sends plays (Cue Sends Bypass, reference
		// manual p. 512).
		bool cueSendsBypass = false;
		// Audio channels: direct routing, after the fader and panner.
		// NOLINTNEXTLINE(readability-redundant-member-init): see instrumentParameters
		DirectRouting directRouting = {};
		// The loaded instrument stays in the document while its live source is inactive.
		bool instrumentActive = true;
		// An external instrument's returns are silent, while its hardware still gets the MIDI (#1867).
		bool instrumentBypass = false;
	};

	// A reported plugin parameter's value and whether the plugin itself or the host set it, as an inactive A/B bank
	// keeps them.
	struct SlotParameterValue
	{
		double value = 0.0;
		bool fromPlugin = true;
	};

	inline bool operator==(const SlotParameterValue& a, const SlotParameterValue& b)
	{
		return std::tie(a.value, a.fromPlugin) == std::tie(b.value, b.fromPlugin);
	}

	// A plugin in one of a channel's or an output bus's slots (#282, #2911). The plugin itself lives in the engine, a
	// built-in one in the engine's process and any other in a plugin host process; the document keeps what makes it
	// again. NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct Slot
	{
		ObjectId id = 0;
		ObjectId channel = 0; // the channel or the output bus it is on
		std::string plugin;   // "<format>:<id>", e.g. "builtin:eq"; one this build doesn't know stays and passes audio
		std::string name;     // the plugin's name when it was inserted, for plugins this build doesn't know
		bool bypass = false;  // the plugin keeps processing, but the audio passes it unchanged
		bool active = true;   // off: the plugin stays in its slot, deactivated, and the audio passes it unchanged
		// The values set for its parameters (parameter.set), by parameter id, on top of its state.
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::map<uint32_t, double> parameters = {};
		// The plugin's own state from a file, loaded before the parameters; none: its defaults. Shared, since copies
		// of the project (undo, render snapshots) don't change it.
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::shared_ptr<const std::vector<uint8_t>> state = {};
		// A stereo output of the plugin treated as two mono ones (#638): the left and right side of its main output
		// each routed to a mono channel, whose track then has its own inserts, routing and pan for that side. While
		// both are set, the slot's own channel gets no audio from it. 0 for both: off, the slot's stereo output plays
		// on its own channel as before.
		ObjectId splitLeft = 0;
		ObjectId splitRight = 0;
		// The sources of its side-chain inputs (#74), each a send from a channel, summed in this order.
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::vector<SideChainSource> sideChain = {};
		std::optional<bool> sideChainEnabled = std::nullopt;

		void clearSideChain()
		{
			sideChain.clear();
			sideChainEnabled.reset();
		}
		// A/B settings (reference manual pp. 565-566): while settingsB, state and parameters are the B settings
		// and otherState and otherParameters the A ones, else the other way round; none until the first switch,
		// which starts B as a copy of A, or plugin.applyCompare, which makes both from the current settings.
		bool settingsB = false;
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::shared_ptr<const std::vector<uint8_t>> otherState = {};
		std::optional<std::map<uint32_t, double>> otherParameters = std::nullopt;
		// The inactive bank's reported parameter values, kept so that a switch shows them before the plugin reports
		// again (not part of the project's meaning, but saved so that a loaded project switches alike).
		std::map<uint32_t, SlotParameterValue> otherValues;
	};

	// The keys a plugin instrument names (NoteNames), as it reported them (plugin.parameters).
	struct InstrumentNoteNames
	{
		std::string plugin; // whose they are: names of an instrument the channel no longer plays don't count
		std::map<int, std::string> names; // by key, 0-127
	};

	// The note expressions a plugin instrument lists (NoteExpressions), as it reported them (plugin.parameters): its
	// own, with their names and ranges (#1516). Not part of the project file or undo.
	struct InstrumentNoteExpressions
	{
		std::string plugin; // whose they are
		std::vector<plugin::NoteExpressionInfo> expressions;
	};

	// A parameter of a plugin in a slot, as the plugin reported it when the engine made it (docs/plugin-api.md,
	// "Parameters and automation"). The document learns them with the engine's plugin.parameters command, so that
	// parameter.list, automation lanes and their texts reach plugins that aren't built in; not part of the project file
	// or the undo history.
	struct PluginParameter
	{
		uint32_t id = 0;
		std::string name;
		std::string module; // the group it belongs to, as a path: "Oscillators/Osc 1"
		std::string unit;   // the unit of its values, e.g. "dB"; empty for plain numbers
		double minimum = 0.0;
		double maximum = 1.0;
		double defaultValue = 0.0;
		uint32_t stepCount = 0;
		bool stepped = false;
		bool automatable = true;
		bool hidden = false;
		bool readOnly = false;
		bool file = false;  // a file: the value is the hash of its path, the text is the path (ParamInfo::File)
		double value = 0.0; // the plugin's value, as it reported it, at the last change or when it was made
		// Whether value is the plugin's own report or the host's parameter.set: a reported value must not be sent back
		// to the plugin it came from (#70).
		bool fromPlugin = true;
		// Whether the plugin interpolates between consecutive parameter changes (Params::paramChangesInterpolated).
		bool interpolates = false;
	};

	inline bool operator==(const PluginParameter& a, const PluginParameter& b)
	{
		return std::tie(a.id, a.name, a.module, a.minimum, a.maximum, a.defaultValue, a.stepCount, a.stepped,
				   a.automatable, a.hidden, a.readOnly, a.file, a.value, a.fromPlugin) ==
			std::tie(b.id, b.name, b.module, b.minimum, b.maximum, b.defaultValue, b.stepCount, b.stepped,
				b.automatable, b.hidden, b.readOnly, b.file, b.value, b.fromPlugin);
	}

	inline bool operator!=(const PluginParameter& a, const PluginParameter& b)
	{
		return !(a == b);
	}

	// The fader's range: its bottom is silence, its top the project's maximum volume, at most this.
	inline constexpr double g_minChannelVolume = -144.0;
	inline constexpr double g_maxChannelVolume = 12.0;
	inline constexpr double g_maxTrackDelay = 2000.0; // ms, either way (Channel::delay)

	// An audio file on disk.
	struct MediaFile
	{
		ObjectId id = 0;
		std::string path;
		double sampleRate = 48000.0;
		int channels = 2;
		time::Samples length = 0; // in the file's sample frames
		// The file's video stream, when it has one (#198): a video file's audio plays as usual, and its video events
		// play this. Read from the file's headers, so a media file knows its video without decoding it.
		std::optional<VideoStream> video;
	};

	// The curve of a fade in, from silence at 0 to full volume at 1 (src/engine/audio/fades.h has the formulas). A
	// fade out plays it backwards.
	enum class FadeShape : uint8_t
	{
		Linear,
		Exponential, // starts slowly, rises fast: about -15 dB half way
		Logarithmic, // rises fast, then slowly: the mirror image of exponential, about -1.7 dB half way
		SCurve,      // half a cosine: slow at both ends, -6 dB half way
		EqualPower,  // a quarter sine, -3 dB half way: a fade out and a fade in keep the power constant
	};

	// A point drawn into a fade's curve (reference manual p. 386): position from the fade's start (0) to its end (1),
	// gain from silence (0) to full volume (1), as for a fade in.
	struct FadePoint
	{
		double position = 0.0;
		double gain = 0.0;
	};
	inline constexpr size_t g_maxFadePoints = 64;

	// How a curve drawn with points goes from point to point (the Curve Type buttons, p. 386): a spline through
	// them, a damped spline that never rises above or falls below the points on either side, or straight lines.
	enum class FadeInterpolation : uint8_t
	{
		Spline,
		DampedSpline,
		Linear,
	};

	// A fade in or out. Its length is in the clip's sample frames; 0 means none. Its curve is its shape, or, with
	// points (by position, each strictly between 0 and 1), the curve from silence at 0 through the points to full
	// volume at 1 that interpolation draws.
	struct Fade
	{
		time::Samples length = 0;
		FadeShape shape = FadeShape::Linear;
		std::vector<FadePoint> points;
		FadeInterpolation interpolation = FadeInterpolation::Spline;
	};

	enum class CrossfadeMode : uint8_t
	{
		EqualGain,  // the fade out mirrors the fade in, so their gains add up to 1
		EqualPower, // both are quarter sines, so their power adds up to 1
		Custom,     // the fade in and the fade out have shapes of their own
	};

	// A crossfade from the event before (from) into this one, where the two overlap. Both play there: from fades out
	// over outLength up to its end, this event fades in over length from its start. A length of 0 is the whole
	// overlap, so equal lengths make the crossfade symmetric. Each fade's curve is its shape, or its points with their
	// interpolation, as a Fade's: equal power crossfades have no points, equal gain ones mirror the fade in's.
	struct Crossfade
	{
		ObjectId from = 0; // 0: no crossfade
		CrossfadeMode mode = CrossfadeMode::EqualGain;
		FadeShape shape = FadeShape::Linear;    // the fade in
		FadeShape outShape = FadeShape::Linear; // the fade out; for equal gain and equal power, derived from shape
		time::Samples length = 0;               // in this event's clip frames
		time::Samples outLength = 0;            // in from's clip frames
		std::vector<FadePoint> points;          // the fade in's
		FadeInterpolation interpolation = FadeInterpolation::Spline;
		std::vector<FadePoint> outPoints; // the fade out's; for equal gain, mirroredPoints(points)
		FadeInterpolation outInterpolation = FadeInterpolation::Spline;
		// The splice points (reference manual pp. 390, 392), where each fade's curve is halfway: the middle handle of
		// the fade in's curve, and of the fade out's, as a fraction of the fade's stretch from above 0 to below 1. The
		// editor shows where they land in its crossfade area as the Overlap controls, and the distance between them as
		// the Splice Point Offset. 0.5 for both at first: halfway, the middle of the overlap where the fades are that
		// long, as a crossfade without splice points plays.
		double splicePoint = 0.5;    // the fade in's
		double outSplicePoint = 0.5; // the fade out's
	};

	inline constexpr double g_minAutoFadeLength = 1.0; // milliseconds
	inline constexpr double g_maxAutoFadeLength = 500.0;

	// Short fades and crossfades applied automatically to the events of audio tracks, against clicks. Auto fades go
	// where an event has no fade of its own at that end, never on top of one; auto crossfades where an event starts on
	// top of another or ends above one that goes on, unless the two have a crossfade of their own. Where the event in
	// front has a fade of its own at that end, its fade is the auto crossfade's, and the one behind fades with the
	// mirror image over the same stretch.
	struct AutoFades
	{
		bool fadeIn = false;
		bool fadeOut = false;
		bool crossfades = false;
		double length = 10.0; // milliseconds, g_minAutoFadeLength to g_maxAutoFadeLength
		FadeShape fadeInShape = FadeShape::Linear;
		FadeShape fadeOutShape = FadeShape::Linear;
		CrossfadeMode crossfadeMode = CrossfadeMode::EqualGain;
		FadeShape crossfadeShape = FadeShape::Linear; // the fade in, as in Crossfade
	};

	// A named section of a clip that marks something in its audio (#140, reference manual pp. 624-626): its start and
	// end in the clip's sample frames, start before end.
	struct ClipRegion
	{
		ObjectId id = 0;
		std::string name;
		time::Samples start = 0;
		time::Samples end = 0;
	};

	// A position in a clip where a sound starts (#143, reference manual pp. 636-641): its clip frame, the peak level
	// of the sound there in dBFS and its intensity, how sharply its level rises (0 to 1, 1 for the sharpest of the
	// clip's detected ones), as clip.detectHitpoints finds them; whether it is locked, so that the filters keep it,
	// as hitpoints inserted or moved by hand are; and whether it is disabled, so that it counts for nothing.
	struct Hitpoint
	{
		time::Samples position = 0;
		double peak = 0.0;
		double intensity = 0.0;
		bool locked = false;
		bool disabled = false;
	};

	inline constexpr double g_minHitpointThreshold = -60.0; // dBFS

	// The Hitpoints section's filters (p. 638): the hitpoints that count are those that aren't disabled and are
	// locked, or have a peak of threshold dBFS or more and an intensity of intensity (0 to 1) or more, start
	// minimumLength clip frames or more after the one before that counts, and are within beatsTolerance percent of a
	// chosen beat value of their musical position (#753); without beats (off) that last filter is off.
	struct HitpointFilter
	{
		double threshold = g_minHitpointThreshold; // g_minHitpointThreshold to 0
		double intensity = 0.0;
		time::Samples minimumLength = 0;
		std::optional<midi::NoteValue> beats; // none: off
		double beatsTolerance = 25.0;         // percent of the beat value, 1 to 50
	};

	// A beat of a clip's definition grid that isn't where the clip's tempo puts it (#144, Auto Adjust and Manual
	// Adjust, reference manual pp. 651-654): the clip frame it is at. Beats count in quarter notes from the grid start.
	struct BeatEdit
	{
		int64_t beat = 0;
		time::Samples frame = 0;
	};

	// A free warp marker (#144, reference manual pp. 654-656): the audio at the clip frame position plays where the
	// clip frame target would without it. The audio between markers, and between them and the clip's ends, is
	// stretched to fit.
	struct WarpMarker
	{
		time::Samples position = 0;
		time::Samples target = 0;
	};

	// The warp markers a clip had before warp quantizing (#145) first changed them, and what it made of them.
	// While the clip still has those, quantizing starts from the original ones and resetting puts them back.
	struct WarpQuantizeOrigin
	{
		std::vector<WarpMarker> original;
		std::vector<WarpMarker> quantized;
	};

	// How a clip's audio is warped in real time (#144, docs/features/warp.md). Its definition is its tempo (BPM of
	// quarter notes; 0 until one is set or musical mode is turned on), beats per bar, the clip frame of its first beat
	// and the beats edited from there. In musical mode its beats follow the project's tempo. Its warp markers move
	// sections of its audio in time. stretch is how many times as long all of it plays, on top of the others: sizing an
	// event applies it (#2872). preset is the time stretch algorithm (dsp::stretchPresetNames()).
	struct ClipWarp
	{
		bool musical = false;
		double tempo = 0.0;
		int beatsPerBar = 4;
		time::Samples gridStart = 0;
		std::vector<BeatEdit> beats;     // by beat, frames increasing
		std::vector<WarpMarker> markers; // by position, targets increasing
		double stretch = 1.0;            // within the real-time range of the preset (dsp::stretchLimits)
		std::string preset = "quality";
		double window = 100.0;     // the spectral presets' window in ms (dsp::SpectralSettings)
		double smear = 50.0;       // the smear preset's, in percent
		double formantShift = 0.0; // semitones (dsp::StretchAlgorithm)
		std::optional<WarpQuantizeOrigin> quantizeOrigin;
		// The positions of the markers that quantize.createWarpMarkers made (#1579), for the Reset of the Warp Marker
		// Creation Rules to remove (reference manual p. 380).
		std::vector<time::Samples> created;
	};

	// A place in a clip's audio: a frame of the source file, possibly between two frames where the audio is
	// stretched, or a frame in the silence that an Insert Silence process inserts.
	struct OfflinePosition
	{
		double frame = 0.0;
		ObjectId silence = 0; // the Insert Silence process whose silence it is in; 0: the source audio
		double offset = 0.0;  // frames into that silence
	};

	// One built-in audio process of a clip's offline processing (#141, docs/features/offline-processing.md, reference
	// manual pp. 575-598): its type (gain, normalize, reverse, silence, fadeIn, fadeOut, invertPhase, dcOffset,
	// envelope, stereoFlip, pitchShift, resample, timeStretch, cut, delete, insertSilence, paste or draw), whether it
	// is bypassed, the section it works on, and its own settings as JSON text, as the commands checked them. The
	// section, and an envelope's points, are in frames of the source file, so that they stay on the same audio while
	// processes before it change the clip's length; they can be between two frames where the audio is stretched, or
	// in an inserted silence (OfflineFrames).
	struct OfflineProcess
	{
		ObjectId id = 0;
		std::string type;
		bool bypass = false;
		OfflinePosition start;
		OfflinePosition end;
		std::string settings = "{}";
	};

	// A note of a clip's monophonic audio, and how it plays instead (#183, docs/features/pitch-editing.md, reference
	// manual pp. 659-689): from clip frame start to end, its audio's pitch as a MIDI note with fractions, and curve,
	// how far the audio's pitch is from that in cents, evenly spaced from start to end. It plays shift semitones
	// higher, with straighten, 0 to 1, of that part of the curve in straightenFrom to straightenTo (fractions of the
	// segment) taken out. Tilt and rotate add tiltStart and tiltEnd semitones to the curve at the segment's start and
	// end, zero at anchor, its place along the segment from 0 to 1 (pp. 679-682). formant shifts its formants by
	// percent, 100 an octave up (pp. 684-685), volume changes its level in dB (-24 to 24), and muted silences it
	// (p. 685).
	struct ClipPitchSegment
	{
		time::Samples start = 0;
		time::Samples end = 0;
		double pitch = 0.0;
		std::vector<int> curve;
		double shift = 0.0;
		double straighten = 0.0;
		double tiltStart = 0.0;
		double tiltEnd = 0.0;
		double anchor = 0.5;
		double straightenFrom = 0.0;
		double straightenTo = 1.0;
		double formant = 0.0;
		double volume = 0.0;
		bool muted = false;
	};

	// What audio events play: for now, a whole media file. Its fades apply to every event that plays it, at the
	// file's start and end.
	struct Clip
	{
		ObjectId id = 0;
		std::string name;
		ObjectId media = 0;
		Fade fadeIn;
		Fade fadeOut;
		ObjectId folder = 0; // the pool folder it is in; 0: the pool's Audio folder itself
		// Where in the clip (its sample frames) it snaps when inserted (reference manual p. 627); none: its start.
		std::optional<time::Samples> snapPoint;
		std::vector<ClipRegion> regions; // by start, then id
		std::vector<Hitpoint> hitpoints; // by position, one at most at each
		HitpointFilter hitpointFilter;
		ClipWarp warp;
		// Offline processing: the processes run in this order on the media file sourceMedia, which no process changes,
		// and media is the file they render. Without processes, sourceMedia is 0 and media is the original.
		ObjectId sourceMedia = 0;
		std::vector<OfflineProcess> processes;
		bool trash = false; // in the pool's Trash folder, whose files media.emptyTrash deletes (#2890)
		// Whether its file has the fades at its start and its end already, as a bounced one does (#2871): an event
		// gets no auto fade where it plays from the clip's start, or up to its end.
		bool fadedIn = false;
		bool fadedOut = false;
		std::vector<ClipPitchSegment> pitchSegments; // by start; they don't overlap
		// Bypasses the clip's pitch, formant and volume changes, playing its audio as it is (reference manual p. 660).
		bool pitchBypass = false;
	};

	struct Project;

	// Which of a clip's hitpoints count, as its filters leave them (hitpoints.cpp): one for each of them. The beats
	// filter needs the project's tempo and signature, or the clip's warp grid.
	std::vector<bool> activeHitpoints(const Project& project, const Clip& clip);

	// A folder of the pool that clips are organized in (#93, reference manual p. 757). It only organizes the pool:
	// the files stay where they are.
	struct PoolFolder
	{
		ObjectId id = 0;
		std::string name;
		ObjectId parent = 0; // 0: in the pool's Audio folder
	};

	// A point of an audio event's volume curve (#139): where in the clip it is (its sample frames, so the curve moves
	// with the event and stays with the audio when the event is resized or split), the volume there in dB
	// (g_minEventVolume to g_maxEventVolume), and how the curve bends on its way to the next point (-1 to 1, as
	// AutomationShape::Curve bends).
	struct VolumePoint
	{
		time::Samples position = 0;
		double volume = 0.0;
		double curve = 0.0;
	};

	// What quantizing and the quantize panel's length changes make of an audio event (#910): where it plays, the
	// section of its clip it plays, and the crossfade into it from the event before. As a note's timing, so that
	// resetting can put all of it back.
	struct EventTiming
	{
		time::Position position; // in the track's time base
		time::Samples offset = 0;
		time::Samples length = 0;
		Crossfade crossfade;
	};

	// An audio event's original and quantized timings (#145), while its quantized position has not been changed again.
	struct EventQuantizeOrigin
	{
		EventTiming original;
		EventTiming quantized;
	};

	// What an audio event was before quantize.slice first cut it (#1579): the Reset of the Slice Rules puts it back
	// (reference manual p. 378).
	struct SliceOrigin
	{
		EventTiming timing;
		std::optional<time::Samples> snapPoint;
		Fade fadeOut; // event.split gives it to the last slice
	};

	// Plays a section of a clip on an audio track.
	struct AudioEvent
	{
		ObjectId id = 0;
		ObjectId track = 0;
		time::Position position; // in the track's time base
		ObjectId clip = 0;
		std::string name;         // its own name (#1313), or empty: it shows its clip's
		time::Samples offset = 0; // where in the clip playback starts, in the clip's sample frames
		time::Samples length = 0; // in the clip's sample frames
		double volume = 0.0;      // dB, from g_minEventVolume to g_maxEventVolume
		bool mute = false;
		bool lock = false; // event.* commands don't move, resize, split, glue or remove it
		// Its phase inverted (reference manual pp. 276-277, #2178): playback multiplies its samples by -1, so a fade
		// or a volume curve keeps the sign.
		bool invertPhase = false;
		Fade fadeIn;         // from the event's start
		Fade fadeOut;        // up to the event's end
		Crossfade crossfade; // from the event before; replaces the fade in, and from's fade out
		// Where in the clip (its sample frames) the event snaps (reference manual p. 105); none, or outside the
		// event: its start.
		std::optional<time::Samples> snapPoint;
		std::string color; // "#rrggbb", or empty to follow the track's color
		// Its volume curve by position, on top of volume: level with the first point before it and with the last one
		// after it; without points, 0 dB. Points at the same position make a jump.
		std::vector<VolumePoint> volumeCurve;
		// The audio part it is in, on the same track, or 0 for none. It keeps its position on the track: it plays
		// only where the part is, and moves, splits and goes with the part.
		ObjectId part = 0;
		int lane = 0; // the track's lane it is on, from 0: cycle recordings put their takes on lanes (#98)
		// Where it is in the stack of its track's events (#99): where events overlap, the one whose frontOf is highest
		// plays. 0 orders it by its id, so an event added later is in front; event.toFront gives it a new id here,
		// event.toBack the place of the one furthest back.
		ObjectId front = 0;
		// Where it is among the events at its place (frontOf), higher in front: the pieces of a split share their
		// event's place, each right in front of the piece it was split from (#1281), and event.toBack ranks an event
		// below the one furthest back, so it can be negative. Only events at the same place
		// compare it, and a split renumbers its place's events.
		int64_t rank = 0;
		// Where it was before quantizing (#145) first moved it, and where quantizing and the quantize panel's
		// length changes (#910) left it. While it is there, quantizing starts from the original position and
		// resetting puts it back; moved by other means, it is where it is.
		std::optional<EventQuantizeOrigin> quantizeOrigin;
		// An event that quantize.slice cut keeps what it was before (#1579), and its slices, also those split from
		// them since, the event's id in slicedFrom, so that the Reset of the Slice Rules puts them back together.
		std::optional<SliceOrigin> sliceOrigin;
		ObjectId slicedFrom = 0;
		// Global transposition (#1368, reference manual pp. 414-421), as a MIDI part's: its root key (-1 for none, 0 C
		// to 11 B) and Global Transpose Independent. Playback shifts its pitch in real time (dsp::WarpReader).
		int rootKey = -1;
		bool independent = false;
		// Its own Transpose on the info line (#1555, p. 420), in semitones from -24 to 24, the stretcher's real-time
		// range: it adds to global transposition as a MIDI part's transpose does, also while it is Independent.
		int transpose = 0;
		// Its group (#2908, reference manual p. 274), or 0 for none: the events and parts with the same id are edited
		// together. An event in an audio part has none; the part does.
		ObjectId group = 0;
	};

	inline ObjectId frontOf(const AudioEvent& event)
	{
		return event.front != 0 ? event.front : event.id;
	}

	// Its place in the stack with its rank and id, to order events by: of events at the same place and rank, such as
	// the pieces of an event split before #1189, the one with the higher id is in front, as in playback (makePlaylist).
	inline std::tuple<ObjectId, int64_t, ObjectId> stackKey(const AudioEvent& event)
	{
		return {frontOf(event), event.rank, event.id};
	}

	// Points a copy of an audio event at the copies of the events it names: the event its crossfade comes from, also
	// in its quantize and slice origins (#2136), and, for a slice, the event it was cut from (`slicedFrom`, #1668).
	// copies maps the copied events' ids to their copies'; an event it doesn't map isn't copied, and the copy names
	// none (0).
	inline void remapCopiedEvent(AudioEvent& event, const std::map<ObjectId, ObjectId>& copies)
	{
		const auto remap = [&copies](ObjectId& id)
		{
			const auto copy = copies.find(id);
			id = copy == copies.end() ? 0 : copy->second;
		};
		remap(event.crossfade.from);
		remap(event.slicedFrom);
		if (event.quantizeOrigin)
		{
			remap(event.quantizeOrigin->original.crossfade.from);
			remap(event.quantizeOrigin->quantized.crossfade.from);
		}
		if (event.sliceOrigin)
			remap(event.sliceOrigin->timing.crossfade.from);
	}

	// A container of audio events on an audio track (#471, reference manual p. 250). Its events are the audio events
	// whose part it is; they play only within it.
	struct AudioPart
	{
		ObjectId id = 0;
		ObjectId track = 0;
		std::string name;
		time::Position position; // in the track's time base
		int64_t length = 0;      // in the unit of the position's time base: ticks or samples
		bool mute = false;       // its events don't play
		bool lock = false;       // event.* commands don't move, resize, split, glue or remove it
		std::string color;       // "#rrggbb", or empty to follow the track's color
		int lane = 0;            // the track's lane it is on, from 0
		// Shared copies (docs/features/parts-and-events.md) have the same id here: an edit of one's events goes to
		// the others. 0: not shared.
		ObjectId shared = 0;
		ObjectId group = 0; // as an audio event's
	};

	inline constexpr double g_minEventVolume = -144.0;
	inline constexpr double g_maxEventVolume = 6.0;

	// What quantizing changes in a note.
	struct NoteTiming
	{
		time::Ticks position = 0;
		time::Ticks length = 0;
		uint16_t velocity = 0;
	};

	// A quantized note's timing before it was first quantized, and what quantizing made of it (#132). Resetting puts
	// the original back. A note whose position no longer is the quantized one was moved by other means, such as by
	// hand: its original no longer counts. A velocity or length changed by other means stays (midi/quantize.h).
	struct QuantizeOrigin
	{
		NoteTiming original;
		NoteTiming quantized;
	};

	// A note's release velocity unless it has one of its own: MIDI 1.0's 64, the center.
	inline constexpr uint16_t g_defaultReleaseVelocity = 0x8000;

	// A point of a note's per-note expression (#176): the value of one of the plugin API's common expressions or the
	// plugin's own from its position on, in ticks from the note's start, so that it moves with the note. Values are
	// in the expression's unit: volume a linear gain 0-4, pan 0-1 (0.5 the center), tuning semitones from -120 to
	// 120, the others 0-1. MIDI kinds also use this storage: controller, bend and pressure values are normalized to
	// 0-1. A plugin's own expression has its id from plugin::g_firstPluginExpression on (#1516).
	struct ExpressionPoint
	{
		uint32_t type = plugin::expressionId(plugin::NoteExpression::Volume);
		time::Ticks position = 0;
		double value = 0.0;

		bool operator==(const ExpressionPoint& other) const
		{
			return type == other.type && position == other.position && value == other.value;
		}
	};

	// What a note plays of an expression that it has no point of at its start: unity gain, the center, no tuning and
	// no pressure, and brightness at the center, MPE's initial values of the last three, which playback sends before
	// a note that doesn't start with its own (#176). Vibrato, expression and a plugin's own expressions have none:
	// the plugin decides.
	constexpr std::optional<double> defaultExpression(uint32_t type)
	{
		if (type == plugin::expressionId(plugin::NoteExpression::Volume))
			return 1.0;
		if (type == plugin::expressionId(plugin::NoteExpression::Pan) ||
			type == plugin::expressionId(plugin::NoteExpression::Brightness))
			return 0.5;
		if (type == plugin::expressionId(plugin::NoteExpression::Tuning) ||
			type == plugin::expressionId(plugin::NoteExpression::Pressure))
			return 0.0;
		return std::nullopt;
	}

	constexpr std::optional<double> defaultExpression(plugin::NoteExpression type)
	{
		return defaultExpression(plugin::expressionId(type));
	}

	// The expressions' names, by plugin::NoteExpression.
	inline constexpr std::array<const char*, 7> g_expressionNames = {
		"volume", "pan", "tuning", "vibrato", "expression", "brightness", "pressure"};

	// Every kind a note can carry, including MIDI messages in their normalized 0-1 range (#2207). The common
	// expressions above remain the input setup and editor list until their MIDI expression support lands.
	inline constexpr std::array<const char*, g_pointExpressionCount> g_pointExpressionNames = {g_expressionNames.at(0),
		g_expressionNames.at(1), g_expressionNames.at(2), g_expressionNames.at(3), g_expressionNames.at(4),
		g_expressionNames.at(5), g_expressionNames.at(6), "pitchBend", "aftertouch", "polyPressure", "cc0", "cc1",
		"cc2", "cc3", "cc4", "cc5", "cc6", "cc7", "cc8", "cc9", "cc10", "cc11", "cc12", "cc13", "cc14", "cc15", "cc16",
		"cc17", "cc18", "cc19", "cc20", "cc21", "cc22", "cc23", "cc24", "cc25", "cc26", "cc27", "cc28", "cc29", "cc30",
		"cc31", "cc32", "cc33", "cc34", "cc35", "cc36", "cc37", "cc38", "cc39", "cc40", "cc41", "cc42", "cc43", "cc44",
		"cc45", "cc46", "cc47", "cc48", "cc49", "cc50", "cc51", "cc52", "cc53", "cc54", "cc55", "cc56", "cc57", "cc58",
		"cc59", "cc60", "cc61", "cc62", "cc63", "cc64", "cc65", "cc66", "cc67", "cc68", "cc69", "cc70", "cc71", "cc72",
		"cc73", "cc74", "cc75", "cc76", "cc77", "cc78", "cc79", "cc80", "cc81", "cc82", "cc83", "cc84", "cc85", "cc86",
		"cc87", "cc88", "cc89", "cc90", "cc91", "cc92", "cc93", "cc94", "cc95", "cc96", "cc97", "cc98", "cc99", "cc100",
		"cc101", "cc102", "cc103", "cc104", "cc105", "cc106", "cc107", "cc108", "cc109", "cc110", "cc111", "cc112",
		"cc113", "cc114", "cc115", "cc116", "cc117", "cc118", "cc119", "cc120", "cc121", "cc122", "cc123", "cc124",
		"cc125", "cc126", "cc127"};

	// Whether two plugin note expressions describe the same expression with the same range and flags.
	inline bool sameNoteExpression(const plugin::NoteExpressionInfo& a, const plugin::NoteExpressionInfo& b)
	{
		return a.id == b.id && a.name == b.name && a.shortName == b.shortName && a.unit == b.unit &&
			a.minValue == b.minValue && a.maxValue == b.maxValue && a.defaultValue == b.defaultValue &&
			a.stepCount == b.stepCount && a.flags == b.flags;
	}

	// The lyrics a note carries (#1860): one syllable, as it is typed and as a MIDI file's lyric event has it, with
	// language and pronunciation for a vocal synthesis instrument. text is the syllable without its hyphen; hyphen
	// joins it to the next syllable of the same word (typed "hel-"); extender holds the syllable of an earlier note
	// over this one (typed "_"; text is empty then). A note has none while all of it is empty.
	struct NoteLyric
	{
		std::string text;
		bool hyphen = false;
		bool extender = false;
		std::string language; // such as "en", or empty for the project's
		std::string phonemes; // its pronunciation, as the instrument takes it, or empty to look the text up

		bool empty() const { return text.empty() && !hyphen && !extender && language.empty() && phonemes.empty(); }
	};

	// A syllable typed as it appears in a lyrics lane and in a MIDI file: a trailing "-" is the hyphen, "_" alone the
	// extender. language and phonemes are kept from before. lyricTyped is the opposite.
	NoteLyric lyricFromTyped(const std::string& typed, const NoteLyric& before = {});
	std::string lyricTyped(const NoteLyric& lyric);

	// Note and controller values have the resolution of MIDI 2.0 (#19): MIDI 1.0 values fit without loss.
	struct Note
	{
		ObjectId id = 0;
		time::Ticks position = 0; // from the start of the part
		time::Ticks length = 0;
		uint8_t pitch = 60;                                  // 0-127
		uint16_t velocity = 0;                               // 0-65535
		uint8_t channel = 0;                                 // 0-15
		uint16_t releaseVelocity = g_defaultReleaseVelocity; // 0-65535, the note-off velocity
		std::optional<QuantizeOrigin> origin;                // set while the note is quantized
		double probability = 1.0;                            // 0-1, the chance that it plays (#128)
		double velocityVariance = 0.0; // -1 to 1, how far playback varies the velocity, up or down (#128)
		int8_t voice = -1; // -1: none assigned; else 0 soprano to 3 bass, as midi::voiceNames (#553, p. 1342)
		bool mute = false; // doesn't play (#679, reference manual p. 1139)
		// The attributes of the track's articulation map that the note has, by name (#175)
		std::vector<std::string> articulations;
		// Those of its attributes that are muted (#1684, reference manual p. 1289): they select no sound slot.
		std::vector<std::string> mutedArticulations;
		std::vector<ExpressionPoint> expressions; // its per-note expression (#176), sorted by position
		// Its release phase (#1515, reference manual p. 1313): for so long after its end its expression still plays.
		time::Ticks releaseLength = 0;
		NoteLyric lyric; // its syllable (#1860)
	};

	// A note's expression points measured from from instead of its start, for a note whose start moves there and
	// whose expression stays where it is: the value each expression has at from, or at the start for a from before
	// it, becomes a point at 0, and the later points move back by from.
	std::vector<ExpressionPoint> expressionsFrom(const std::vector<ExpressionPoint>& points, time::Ticks from);

	// Cuts a note at ticks from its start, inside it: the note keeps what comes before the cut, its expression points
	// too, and the rest, which this returns without an id, starts at the cut with the expression from there on
	// (expressionsFrom). Both lose their quantize origin.
	Note splitNote(Note& note, time::Ticks at);

	// The MIDI events besides notes, all held as controller events.
	enum class ControllerType : uint8_t
	{
		Control,         // a control change: number is the controller
		PitchBend,       // value: midi::g_pitchBendCenter is no bend
		ChannelPressure, // value
		PolyPressure,    // number is the pitch; value
		Program,         // number is the program; value is the bank, or g_noBank
		SysEx,           // data is the whole message, from 0xF0 to 0xF7
		// A direction of the track's articulation map (#175): articulation is its name; value 1 makes it a reset
		// event, which ends the directions of its group. Plays nothing itself.
		Articulation,
		// MIDI 2.0's registered (RPN) and assignable (NRPN) controllers (#177, reference manual p. 1165): number is
		// the controller, 0 to g_maxParameterNumber (bank * 128 + index); value. They play as MIDI 1.0's parameter
		// number and data entry control changes (midi::parameterControls).
		Registered,
		Assignable,
		// A MIDI file's meta events (#719, reference manual pp. 1251-1253), which play nothing: a text event and a
		// lyrics event, data their text as UTF-8, and any other, an SMF event, number its meta type (0-127, not the
		// end of track) and data its bytes.
		Text,
		Lyrics,
		Smf,
		// A dynamics symbol (#737, reference manual pp. 1177-1179): number is the symbol, pppp (0) to ffff
		// (g_dynamicsSymbols - 1). It holds until the part's next one, and plays as the track's dynamics mapping says.
		Dynamics,
	};

	inline constexpr uint32_t g_noBank = 0xFFFFFFFFU;
	inline constexpr uint32_t g_maxBank = 16383; // MIDI's bank select: 14 bits
	inline constexpr uint16_t g_maxParameterNumber = 16383;

	// Whether events of the type have a number: the controller, the pitch or the program.
	constexpr bool hasNumber(ControllerType type)
	{
		return type == ControllerType::Control || type == ControllerType::PolyPressure ||
			type == ControllerType::Program || type == ControllerType::Registered || type == ControllerType::Assignable;
	}

	// Whether events of the type are a MIDI file's meta events.
	constexpr bool isMeta(ControllerType type)
	{
		return type == ControllerType::Text || type == ControllerType::Lyrics || type == ControllerType::Smf;
	}

	// Whether events of the type have a MIDI channel: all but SysEx, directions, dynamics and meta events.
	constexpr bool hasChannel(ControllerType type)
	{
		return type != ControllerType::SysEx && type != ControllerType::Articulation &&
			type != ControllerType::Dynamics && !isMeta(type);
	}

	// Whether a controller lane of the type shows the events of one number: all but a program change lane, whose
	// number is the value it shows.
	constexpr bool lanePerNumber(ControllerType type)
	{
		return hasNumber(type) && type != ControllerType::Program;
	}

	// How a controller event changes from the event before it on its lane (reference manual pp. 1159, 1181-1182):
	// Step keeps the previous value until the event, Ramp interpolates from the previous value to its own.
	enum class ControllerCurve : uint8_t
	{
		Step,
		Ramp,
	};

	// Whether events of the type can ramp: a control change, pitch bend, channel pressure, poly pressure, or a
	// registered or assignable controller, which are continuous. A program change, SysEx, an articulation and meta
	// events are discrete.
	constexpr bool canCurve(ControllerType type)
	{
		return type == ControllerType::Control || type == ControllerType::PitchBend ||
			type == ControllerType::ChannelPressure || type == ControllerType::PolyPressure ||
			type == ControllerType::Registered || type == ControllerType::Assignable;
	}

	// Where a controller event was before quantizing moved it with a note (#2812), where quantizing put it, and the
	// note it followed.
	struct ControllerQuantizeOrigin
	{
		time::Ticks position = 0;
		time::Ticks movedTo = 0;
		ObjectId note = 0;
	};

	inline bool operator==(const ControllerQuantizeOrigin& a, const ControllerQuantizeOrigin& b)
	{
		return std::tie(a.position, a.movedTo, a.note) == std::tie(b.position, b.movedTo, b.note);
	}

	struct Controller
	{
		ObjectId id = 0;
		time::Ticks position = 0; // from the start of the part
		ControllerType type = ControllerType::Control;
		uint16_t number = 0;                           // 0-127; Registered and Assignable: 0-g_maxParameterNumber
		uint32_t value = 0;                            // 0-4294967295
		uint8_t channel = 0;                           // 0-15
		std::vector<uint8_t> data;                     // SysEx, and meta events
		std::string articulation;                      // Articulation
		bool muted = false;                            // Articulation: muted (#1684, p. 1289), it selects no sound slot
		ControllerCurve curve = ControllerCurve::Step; // canCurve types: how it changes from the event before it
		double bend = 0.0; // canCurve types: -1 to 1, a ramp's curve, 0 straight (p. 1182); positive bulges up
		std::optional<ControllerQuantizeOrigin> quantizeOrigin; // set while quantizing moved it with a note
	};

	// Holds notes and controllers on an instrument or MIDI track. Notes and controllers outside it are not played.
	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct MidiPart
	{
		ObjectId id = 0;
		ObjectId track = 0;
		std::string name;
		time::Position position; // in the track's time base
		int64_t length = 0;      // in the unit of the position's time base: ticks or samples
		bool mute = false;       // doesn't play
		bool lock = false;       // event.* commands don't move, resize, split, glue or remove it
		// Shared copies (docs/features/parts-and-events.md) have the same id here and the same notes and controllers,
		// with the same ids: a change to one goes to the others. 0: not shared.
		ObjectId shared = 0;
		std::string color; // "#rrggbb", or empty to follow the track's color
		int lane = 0;      // the track's lane it is on, from 0: cycle recordings put their takes on lanes (#98)
		std::map<ObjectId, Note> notes;
		std::map<ObjectId, Controller> controllers;
		// The notes and controllers that start before the part, since its start was sized later (#2958): at negative
		// positions, apart from the others, so that nothing plays, exports or edits them. A start sized back shows
		// them again.
		std::map<ObjectId, Note> hiddenNotes;
		std::map<ObjectId, Controller> hiddenControllers;
		// Added to the track's MIDI modifiers' transpose and velocity shift as it plays (reference manual p. 1107),
		// -127 to 127: the info line's Transpose and Velocity.
		int transpose = 0;
		int velocity = 0;
		// Global transposition (#168, reference manual pp. 414-421): the part's root key (-1 for none, 0 C to 11 B),
		// which the project root key transposes to, and Global Transpose Independent, which keeps the part out of the
		// project root key's and the transpose track's transposition.
		int rootKey = -1;
		bool independent = false;
		// A pattern event (#181): the pattern it plays from its start, over and over, instead of its notes; 0 for an
		// ordinary part.
		ObjectId pattern = 0;
		// Where in its pattern a pattern event starts, in ticks: how far the pattern went before it, after a split or
		// a start sized later (earlier: below 0), so that it continues the pattern.
		time::Ticks patternOffset = 0;
		// Made by Convert Hitpoints to MIDI Notes, which replaces it when it converts to its track again (#753).
		bool fromHitpoints = false;
		// Made by Extract MIDI (clip.extractMidi), which replaces it when it extracts to its track again (#183).
		bool fromPitchSegments = false;
		ObjectId group = 0; // as an audio event's
	};

	// A frozen track's rendered audio (#116, reference manual pp. 219-220): a file of the project's media folder's
	// Freeze folder that plays from the project's start instead of the track's events, instrument and plugin slots.
	struct Freeze
	{
		std::string path;
		double sampleRate = 48000.0;
		int channels = 2;
		time::Samples length = 0; // in the file's sample frames
		// Whether the file holds the pre section and the plugin slots. Without them (an instrument track frozen
		// without Include Inserts for Instrument Tracks, p. 992) it holds the instrument, and the track plays its pre
		// section and slots on it.
		bool inserts = true;
		// Whether it holds the strip's modules too, which were before the slots (ChannelSections::stripPreInserts).
		bool strip = false;
	};

	inline bool operator==(const Freeze& a, const Freeze& b)
	{
		return std::tie(a.path, a.sampleRate, a.channels, a.length, a.inserts, a.strip) ==
			std::tie(b.path, b.sampleRate, b.channels, b.length, b.inserts, b.strip);
	}

	// A track version (#165, reference manual pp. 230-237): one of the sets of events and parts an audio, instrument
	// or MIDI track can switch between. The active version's events and parts are the project's; another version
	// holds its own here, as they were when it was last active, so playback, editing and the event display only ever
	// see the active one.
	struct TrackVersion
	{
		int id = 1;              // the version ID: versions made together on several tracks share it
		std::string name = "v1"; // the version name
		std::vector<AudioEvent> audioEvents;
		std::vector<AudioPart> audioParts;
		std::vector<MidiPart> midiParts;
	};

	bool operator==(const TrackVersion& a, const TrackVersion& b);

	// What an automation lane changes.
	enum class AutomationTargetType : uint8_t
	{
		Volume,          // the channel's fader, in dB
		Pan,             // the channel's pan, -1 to 1
		PanLeft,         // the combined panner's position of the left channel, -1 to 1
		PanRight,        // and of the right channel
		Mute,            // the channel's mute button: 0 off, 1 on; a step curve
		Instrument,      // a parameter of the channel's built-in instrument, in its range
		Plugin,          // a parameter of the plugin in one of the channel's slots, in its range: slot and parameter
		Strip,           // a parameter of the channel strip's sections (StripParameter), in its range
		Controller,      // a MIDI control change: number and channel; 0 to 1
		PitchBend,       // channel; 0 to 1, 0.5 is no bend
		ChannelPressure, // channel; 0 to 1
		MidiEffect,      // a parameter of the MIDI effect in one of the channel's MIDI slots, in its range: number and
						 // parameter
		PolyPressure,    // number (the pitch) and channel; 0 to 1
		SendLevel,       // number: audio send 1-16; level in dB
		SendOn,          // number: audio send 1-16; 0 off, 1 on
		SendPreFader,    // number: audio send 1-16; 0 post-fader, 1 pre-fader
		DirectRoute,     // number: direct routing slot 1-8; 0 off, 1 on
	};

	inline bool isSendAutomation(AutomationTargetType type)
	{
		return type == AutomationTargetType::SendLevel || type == AutomationTargetType::SendOn ||
			type == AutomationTargetType::SendPreFader;
	}

	// The channel's on/off switches, whose lanes have step curves.
	inline bool isSwitchAutomation(AutomationTargetType type)
	{
		return type == AutomationTargetType::Mute || type == AutomationTargetType::SendOn ||
			type == AutomationTargetType::SendPreFader || type == AutomationTargetType::DirectRoute;
	}

	struct AutomationTarget
	{
		AutomationTargetType type = AutomationTargetType::Volume;
		uint32_t parameter = 0; // Instrument, Plugin, Strip and MidiEffect: the parameter's id
		uint8_t number = 0;     // Controller: 0-127; PolyPressure: the pitch; MidiEffect: the slot, 0-7
		uint8_t channel = 0;    // the MIDI types: 0-15
		ObjectId slot = 0;      // Plugin: the slot
	};

	inline bool operator==(const AutomationTarget& a, const AutomationTarget& b)
	{
		return std::tie(a.type, a.parameter, a.slot, a.number, a.channel) ==
			std::tie(b.type, b.parameter, b.slot, b.number, b.channel);
	}

	// A track has at most this many quick controls (reference manual p. 1007).
	inline constexpr size_t g_maxQuickControls = 8;

	// A MIDI or instrument track's pitchbend controller lane's semitones grid (#737, reference manual pp.
	// 1173-1176), saved with the project. The grid settings only affect their track, so each track has its own.
	struct PitchbendGrid
	{
		bool show = false; // Show Semitones Grid: the lane shows the semitone lines
		bool snap = false; // Snap Pitchbend Events: pitchbend events snap to the grid
		int up = 2;        // Pitchbend Range: Up, 1-96 semitones
		int down = -2;     // Pitchbend Range: Down, -96 to -1 semitones
		bool link = true;  // Link: a range set alone sets the other to its opposite
	};

	inline bool operator==(const PitchbendGrid& a, const PitchbendGrid& b)
	{
		return std::tie(a.show, a.snap, a.up, a.down, a.link) == std::tie(b.show, b.snap, b.up, b.down, b.link);
	}

	// The dynamics symbols, pppp, ppp, pp, p, mp, mf, f, ff, fff and ffff (#737, reference manual pp. 1177-1179).
	inline constexpr size_t g_dynamicsSymbols = 10;
	inline constexpr int g_maxDynamicsVelocity = 200; // percent

	// What a dynamics symbol plays as: the share of their velocities that the notes play with, in percent, the volume
	// it sends and the value of the controller it sends, both 0-127.
	struct DynamicsLevel
	{
		int velocity = 100;
		int volume = 0;
		int controller = 0;
	};

	inline bool operator==(const DynamicsLevel& a, const DynamicsLevel& b)
	{
		return std::tie(a.velocity, a.volume, a.controller) == std::tie(b.velocity, b.volume, b.controller);
	}

	using DynamicsLevels = std::array<DynamicsLevel, g_dynamicsSymbols>;

	// What Initialize Dynamic Mapping sets (p. 1178): the levels in even steps over the whole dynamic range, or over pp
	// to ff alone, with pppp and ppp as pp and fff and ffff as ff. mf keeps the velocities as they are.
	constexpr DynamicsLevels initialDynamicsLevels(bool wholeRange)
	{
		constexpr int mezzoForte = 5;
		const int first = wholeRange ? 0 : 2;
		const int last = wholeRange ? 9 : 7;
		DynamicsLevels levels;
		for (int i = 0; i < static_cast<int>(levels.size()); ++i)
		{
			const int symbol = std::clamp(i, first, last);
			const int value = 127 * (symbol - first + 1) / (last - first + 1);
			levels[static_cast<size_t>(i)] = {100 + ((symbol - mezzoForte) * (wholeRange ? 10 : 15)), value, value};
		}
		return levels;
	}

	// How a dynamics mapping sends the volume (p. 1179): not at all, as CC 11 (Expression) or CC 7 (Main Volume), or
	// as the notes' volume expression, for a track that plays an instrument.
	enum class DynamicsVolume : uint8_t
	{
		Off,
		Expression,
		MainVolume,
		NoteVolume,
	};

	// How the dynamics symbols of a MIDI or instrument track play (#737, pp. 1178-1179), saved with the project.
	struct DynamicsMapping
	{
		bool active = false;          // the track plays its dynamics
		bool changeVelocities = true; // Change Velocities
		DynamicsVolume volume = DynamicsVolume::Off;
		int controller = -1; // Send Controller: the controller, 0-127, or -1 for none
		DynamicsLevels levels = initialDynamicsLevels(true);
	};

	inline bool operator==(const DynamicsMapping& a, const DynamicsMapping& b)
	{
		return std::tie(a.active, a.changeVelocities, a.volume, a.controller, a.levels) ==
			std::tie(b.active, b.changeVelocities, b.volume, b.controller, b.levels);
	}

	// An audio track's extension (docs/features/extensions.md, reference manual p. 706): the plugin's id and name, or
	// empty for none.
	struct TrackExtension
	{
		std::string plugin;
		std::string name;
	};

	inline bool operator==(const TrackExtension& a, const TrackExtension& b)
	{
		return a.plugin == b.plugin && a.name == b.name;
	}

	struct Track
	{
		ObjectId id = 0;
		TrackType type = TrackType::Audio;
		std::string name;
		std::string color; // "#rrggbb", or empty for the default color
		time::TimeBase timeBase = time::TimeBase::Musical;
		ObjectId parent = 0;                // a folder track, or 0 at the top level
		ObjectId channel = 0;               // 0 for folders without a group channel
		std::vector<ObjectId> children;     // folders: the tracks inside, from top to bottom
		std::optional<AutoFades> autoFades; // audio tracks: settings of their own instead of the project's
		std::string timeFormat;             // ruler tracks: one of g_rulerTimeFormats
		bool enabled = true; // audio, instrument and MIDI tracks: a disabled one plays nothing and is silent
		// An image file that the mixer shows on the track's channel (#106), or empty. The initializer lets Track{...}
		// leave it out, as for Channel::instrumentParameters.
		// NOLINTNEXTLINE(readability-redundant-member-init): see above
		std::string picture = {};
		// Ruler tracks (reference manual p. 159): where their ruler counts from while timeOffsetOn, in the track's time
		// base (ticks or samples); while it is off, the ruler follows the project setup's start time and bar offset.
		int64_t timeOffset = 0;
		bool timeOffsetOn = false;
		// Audio and instrument tracks: what plays while the track is frozen, or none. Initialized like picture.
		// NOLINTNEXTLINE(readability-redundant-member-init): see above
		std::optional<Freeze> frozen = {};
		ObjectId drumMap = 0;         // MIDI and instrument tracks: the drum map their notes play through, or 0 (#129)
		ObjectId articulationMap = 0; // MIDI and instrument tracks: their articulation map, or 0 (#175)
		// MIDI and instrument tracks: the name list that names their pitches as drum sounds without a drum map
		// (reference manual p. 1239): "none" for No Names, "gm" for GM Default, General MIDI's percussion names,
		// "pads" for the names of the pads of the drum machine they play or of the keys their plugin instrument names
		// (#1838), or "device" for the patches of the MIDI device they play through (#1838).
		std::string nameList = "none";
		// MIDI and instrument tracks: their pitchbend controller lane's semitones grid (#737, reference manual pp.
		// 1173-1176). Initialized like picture, so that Track{...} can leave it out.
		// NOLINTNEXTLINE(readability-redundant-member-init): see picture
		PitchbendGrid pitchbendGrid = {};
		DynamicsMapping dynamicsMapping = {}; // MIDI and instrument tracks
		// Audio, instrument and MIDI tracks: their versions in the order they were made; none for a track that has
		// only its first one, v1 with ID 1 (versionsOf). Initialized like picture.
		// NOLINTNEXTLINE(readability-redundant-member-init): see above
		std::vector<TrackVersion> versions = {};
		int activeVersion = 1; // the ID of the active version
		// Folders: Group Editing mode (reference manual p. 274, #1579). Last, so that Track{...} can leave it out.
		bool groupEditing = false;
		// Tracks that canLock allows: Lock (reference manual pp. 162-163, 171-180), while no command changes the
		// track's events and parts, the tempo track's events or the time signature events.
		bool lock = false;
		// The signature track: Show Click Patterns (p. 163), while the lane shows each event's click pattern.
		bool showClickPatterns = false;
		// Video tracks (reference manual p. 166): Show Thumbnails, while their events show the video's frames, and
		// Show Frame Numbers, while each thumbnail shows its frame number.
		bool showThumbnails = true;
		bool showFrameNumbers = false;
		// The track's quick controls (#195, reference manual pp. 1007-1013): the automatable parameter of the track's
		// channel that each slot is assigned, by its automation target, or none for an empty slot. Saved with the
		// project. Initialized like picture, so that Track{...} can leave it out.
		// NOLINTNEXTLINE(readability-redundant-member-init): see picture
		std::array<std::optional<AutomationTarget>, g_maxQuickControls> quickControls = {};
		// The track whose channel each slot's parameter is on, 0 for the track's own: a quick control can be assigned
		// any track's automatable parameter (p. 1012). Initialized like picture.
		// NOLINTNEXTLINE(readability-redundant-member-init): see picture
		std::array<ObjectId, g_maxQuickControls> quickControlTracks = {};
		// Tracks with a channel: Write Automation, the track's W (#122, reference manual pp. 870-871). While it is on,
		// every parameter of the channel writes as its lane's write enable does, and a parameter without a lane gets
		// one (reading) when it is first written. Saved with the project.
		bool writeAutomation = false;
		// Tracks with a channel: trim mode of the track's own (#122, reference manual pp. 888, 894). While it or the
		// automation panel's Trim is on, write passes on the track's volume lanes trim them. Saved with the project.
		bool trimAutomation = false;
		// MIDI and instrument tracks: their Event Type (reference manual pp. 142-149, 173-178, #1122) is Pattern
		// Event, so the parts drawn on them are pattern events (midiPart.add byEventType), rather than MIDI Part.
		bool patternEvents = false;
		// Folders without a group channel (#2726, reference manual p. 221): their own mute and solo buttons, which
		// mute and solo every track inside them as the tracks' own buttons would, without changing those. A folder
		// with a group channel uses the channel's buttons instead.
		bool mute = false;
		bool solo = false;
		// Audio tracks: the extension that each of their events has (#185). Initialized like picture.
		// NOLINTNEXTLINE(readability-redundant-member-init): see picture
		TrackExtension extension = {};
		// Tracks with lanes: the lanes whose Solo is on, ascending (reference manual p. 227). While one of them is on,
		// only what lies on them plays (laneSilent). Initialized like picture.
		// NOLINTNEXTLINE(readability-redundant-member-init): see picture
		std::vector<int> soloLanes = {};
		// Tracks with lanes: the numbers their lanes' heights are kept under (TrackLayout::laneHeights), from the first
		// lane, so that a height goes with its lane when the lanes are reordered, and back when that is undone. Lanes
		// past its end have their own number (laneKey). Not saved: a file has the heights by lane.
		// Initialized like picture.
		// NOLINTNEXTLINE(readability-redundant-member-init): see picture
		std::vector<int> laneOrder = {};
		// Audio tracks: the folder that recordings of the track go into (#3373, reference manual p. 343), relative to
		// the project's folder while it is inside that, or empty for the project's. Initialized like picture.
		// NOLINTNEXTLINE(readability-redundant-member-init): see picture
		std::string recordFolder = {};
	};

	// The highest lane there is (event.set's lane); the takes of a cycle recording beyond it share it.
	inline constexpr int g_lastLane = 1000;

	inline int laneKey(const Track& track, int lane)
	{
		const auto index = static_cast<size_t>(lane);
		return index < track.laneOrder.size() ? track.laneOrder[index] : lane;
	}

	// Whether tracks of a type have versions: audio, instrument and MIDI tracks.
	inline bool hasVersions(TrackType type)
	{
		return type == TrackType::Audio || type == TrackType::Instrument || type == TrackType::Midi;
	}

	// Whether tracks of a type have lanes (#99): the same.
	inline bool hasLanes(TrackType type)
	{
		return hasVersions(type);
	}

	// Whether tracks of a type have a Lock: those with events, group and effect tracks (reference manual pp. 162-163,
	// 171-180, #2929). The transpose track's is TransposeTrack::lock.
	inline bool canLock(TrackType type)
	{
		return hasVersions(type) || type == TrackType::Group || type == TrackType::Effect ||
			type == TrackType::Signature || type == TrackType::Tempo || type == TrackType::Video;
	}

	// A track's versions, with its first one if it has none of its own yet.
	std::vector<TrackVersion> versionsOf(const Track& track);

	// Calls the three visitors with every audio event, audio part and MIDI part of the project: those that play, and
	// those that inactive track versions hold. Each visitor gets its item and whether it plays, so that a rewrite
	// across the whole project reaches the inactive versions too, and still announces only what is there to see.
	// Project may be const.
	template <typename P, typename AudioEvents, typename AudioParts, typename MidiParts>
	void forEveryEventAndPart(P& project, AudioEvents audioEvents, AudioParts audioParts, MidiParts midiParts)
	{
		for (auto& entry : project.audioEvents)
			audioEvents(entry.second, true);
		for (auto& entry : project.audioParts)
			audioParts(entry.second, true);
		for (auto& entry : project.midiParts)
			midiParts(entry.second, true);
		for (auto& track : project.trackById)
			for (auto& version : track.second.versions)
			{
				for (auto& event : version.audioEvents)
					audioEvents(event, false);
				for (auto& part : version.audioParts)
					audioParts(part, false);
				for (auto& part : version.midiParts)
					midiParts(part, false);
			}
	}

	// Calls visit with every audio event of the project, those that inactive track versions hold too: their clips are
	// in use. Project may be const.
	template <typename P, typename Visit> void forEveryAudioEvent(P& project, Visit visit)
	{
		forEveryEventAndPart(
			project, [&visit](auto& event, bool) { visit(event); }, [](const auto&, bool) {}, [](const auto&, bool) {});
	}

	// Calls visit with the pool clips a channel's instrument plays: a sampler's (#180), a drum machine's pads' (#182).
	// Channel may be const.
	template <typename C, typename Visit> void forEveryInstrumentClip(C& channel, Visit visit)
	{
		if (channel.sample != 0)
			visit(channel.sample);
		for (auto& entry : channel.pads)
			if (entry.second.sample != 0)
				visit(entry.second.sample);
	}

	// Calls visit with the pool clip of every sampler track (#180) and drum track pad (#182): their clips are in use
	// too. Project may be const.
	template <typename P, typename Visit> void forEverySamplerClip(P& project, Visit visit)
	{
		for (auto& entry : project.channels)
			forEveryInstrumentClip(entry.second, visit);
	}

	// How many audio events, those of inactive track versions included, sampler tracks and drum pads play a clip.
	template <typename P> size_t clipUsers(const P& project, ObjectId clip)
	{
		size_t users = 0;
		forEveryAudioEvent(project, [&](const auto& event) { users += event.clip == clip ? 1 : 0; });
		forEverySamplerClip(project, [&](ObjectId id) { users += id == clip ? 1 : 0; });
		return users;
	}

	// Whether tracks of a type can be disabled (reference manual p. 219): audio, instrument and MIDI tracks.
	inline bool canDisable(TrackType type)
	{
		return type == TrackType::Audio || type == TrackType::Instrument || type == TrackType::Midi;
	}

	enum class MarkerType : uint8_t
	{
		Position, // a position on the timeline
		Cycle,    // a range, e.g. a section of a song, that can become the locators
	};

	// A marker on a marker track. Position and cycle markers are numbered separately on each track, from 1; key
	// commands use the numbers.
	struct Marker
	{
		ObjectId id = 0;
		ObjectId track = 0;
		MarkerType type = MarkerType::Position;
		int number = 1;
		time::Position position; // in the track's time base; a cycle marker's start
		time::Position end;      // cycle markers: at least one sample after the position; position markers: the same
		std::string name;
		std::string color; // "#rrggbb", or empty for the default color
	};

	// A video event on a video track (#198, reference manual pp. 166, 1534): it plays its media file's video from its
	// position to its end, starting offset frames into the video. Position and end are in the track's time base, the
	// end at least one sample after the position.
	struct VideoEvent
	{
		ObjectId id = 0;
		ObjectId track = 0;
		time::Position position; // in the track's time base
		time::Position end;      // at least one sample after the position
		ObjectId media = 0;      // the media file whose video it plays
		int64_t offset = 0;      // frames into the video where the event starts
		bool lock = false;       // videoEvent.* commands don't move, resize or remove it
	};

	inline bool operator==(const VideoEvent& a, const VideoEvent& b)
	{
		return std::tie(a.id, a.track, a.position, a.end, a.media, a.offset, a.lock) ==
			std::tie(b.id, b.track, b.position, b.end, b.media, b.offset, b.lock);
	}

	// An arranger event (#167, reference manual p. 404): a section of the project on the arranger track, in its time
	// base, at least one sample long.
	struct ArrangerEvent
	{
		ObjectId id = 0;
		std::string name;
		time::Position position;
		time::Position end;
	};

	// A step of an arranger chain: an arranger event, played repeats times.
	struct ArrangerStep
	{
		ObjectId event = 0;
		int repeats = 1;
		ArrangerRepeat mode = ArrangerRepeat::Normal;
	};

	// An arranger chain: the order in which arranger mode plays the arranger events.
	struct ArrangerChain
	{
		ObjectId id = 0;
		std::string name;
		std::vector<ArrangerStep> steps;
	};

	// The arranger track's events and chains (#167). A project with an arranger track has at least one chain.
	struct Arranger
	{
		std::vector<ArrangerEvent> events; // in the order they were added
		std::vector<ArrangerChain> chains; // in the order they were added
	};

	// A transpose event (#168, reference manual p. 418): from its position, in the transpose track's time base, to the
	// next one, what follows global transpose plays value semitones (-24 to 24) higher.
	struct TransposeEvent
	{
		ObjectId id = 0;
		time::Position position;
		int value = 0;
	};

	// The transpose track's events and controls (reference manual pp. 165, 418-419).
	struct TransposeTrack
	{
		std::vector<TransposeEvent> events; // in timeline order
		bool mute = false;                  // Mute Transpose Events: the events don't play
		bool keepInOctave = false;          // Keep Transpose in Octave Range: never more than 7 semitones either way
		bool lock = false;                  // the events can't be added, changed or removed
	};

	// A chord track event (#173, reference manual pp. 1320, 1330), in the chord track's time base: a chord event's text
	// is its chord's name (midi::chordName, "X" for an undefined chord), a scale event's its scale's (midi::scaleName,
	// such as "D dorian"). Each plays from its position to the next of its kind.
	struct ChordEvent
	{
		ObjectId id = 0;
		time::Position position;
		std::string text;
		// A chord event made from an audio event (reference manual pp. 1327, 1343-1344): the audio event, and the
		// chords detected there, the most likely first; none for other events.
		ObjectId audioEvent = 0;
		std::vector<std::string> detected;
		// A chord event's own voicing (p. 1333): the inversion of its voicing in the chord track's library, -12 to 12.
		// With Adaptive Voicings only the first chord's counts, as the others take the inversion nearest to theirs.
		int voicing = 0;
	};

	// The harmony a track's notes were played in when it began to follow the chord track (reference manual p. 1341):
	// chords by position in ticks, each until the next.
	struct ChordSource
	{
		time::Ticks position = 0;
		std::string chord;
		int voicing = 0; // the chord event's own (ChordEvent::voicing)
	};

	// How a track follows the chord track (reference manual p. 1340): a mode of midi::followModeNames(), and the
	// harmony its notes are mapped from.
	struct ChordFollow
	{
		std::string mode = "off";
		std::vector<ChordSource> source;
		// This Track's Voicings (p. 1338): "chordTrack" (the chord track's voicings) or a library, "basic", "piano"
		// or "guitar"; the voice of Single Voice, 0 soprano to 3 bass; and the track whose voicings a Single Voice
		// track takes as its master, 0 for its own.
		std::string voicings = "chordTrack";
		int voice = 0;
		ObjectId master = 0;
		// Live Input (p. 1338): "off", "chords" or "scales", what the notes played into the track move to.
		std::string liveInput = "off";
		// Start Voicing (p. 1335), with the mode voicings: the inversion of the first chord's voicing, -12 to 12.
		int startVoicing = 0;
	};

	// The chord track's voicing library (reference manual pp. 1333-1335), as midi::VoicingStyle has it.
	struct ChordVoicing
	{
		std::string library = "basic";
		std::string style;
		bool addRoot = true;
		bool duplicateRoot = false;
		bool fattenUp = false;
		int lowestRoot = 36;
		int lowest = 52;
		int highest = 84;
	};

	// The chord track's events and settings (reference manual pp. 1319-1345).
	struct ChordTrack
	{
		std::vector<ChordEvent> events;         // chord events, in timeline order
		std::vector<ChordEvent> scales;         // scale events, in timeline order
		int octaveOffset = 0;                   // the basic voicings' Octave Offset from C3, -3 to 3
		bool adaptiveVoicings = true;           // voicings that move the voices the least
		bool automaticScales = true;            // each chord event's scale is its chord's, not the scale events'
		std::map<ObjectId, ChordFollow> follow; // by MIDI or instrument track
		ChordVoicing voicing;                   // the voicing library; basic uses octaveOffset only
		time::Ticks shiftChords = 0;            // Shift Chords: where the chord events take effect, from them
		bool mute = false;                      // Mute Chord Track: no track follows it and nothing auditions
		bool showScales = false;                // Show Scales: the scale lane shows
		bool recordEnable = false;              // recorded MIDI notes become chord events
		ObjectId audition = 0;                  // Select Track for Auditioning: a MIDI or instrument track, or 0
		bool acousticFeedback = false;          // the chord events play on the audition track
		bool resolveDisplayConflicts = false;   // the lane stacks chord events whose names would overlap
	};

	// A chord pad (#174, reference manual pp. 1352-1353): its chord's name (midi::chordName), empty while unassigned;
	// its voicing, the inversion of its basic voicing it plays; adaptive voicing; and whether it is locked.
	struct ChordPad
	{
		std::string chord;
		// Per player (ChordPads::players), the inversion of its voicing, -12 to 12; a player beyond the list has 0.
		// Changing the voicing changes the selected player's only (reference manual p. 1378).
		std::vector<int> voicings;
		bool adaptive = true;
		bool locked = false;
	};

	// A chord pads player (reference manual pp. 1376-1377): the voicings the pads play. A basic player has an octave
	// offset, a piano or guitar player a voicing style of its library (midi::voicingStyles).
	struct ChordPlayer
	{
		std::string name = "Basic Player";
		std::string library = "basic"; // basic, piano or guitar
		std::string style;             // of the library: empty for its first
		int octaveOffset = 0;          // basic: -3 to 3
		bool muted = false;            // Select/Mute Player (p. 1389): a muted player plays nothing
		// The MIDI or instrument track the player plays (p. 1377): it gets this player's voicings, the other tracks
		// the selected player's; 0 for none.
		ObjectId track = 0;
	};

	// The chord pads' pattern (reference manual pp. 1379-1380): notes on the voices of the chord, from the lowest (0,
	// the bass) up, that repeat every length ticks while a pad plays.
	struct PadPatternNote
	{
		time::Ticks position = 0; // from the pattern's start
		time::Ticks length = 0;
		int voice = 0;
		int velocity = 100; // 1 to 127
	};

	struct PadPattern
	{
		std::string name;
		time::Ticks length = 0; // 0: none
		int voices = 0;         // 3 to 5
		std::vector<PadPatternNote> notes;
	};

	// The chord pads (#174, reference manual pp. 1346-1391), saved with the project. A new project has twelve pads with
	// the major preset on C.
	struct ChordPads
	{
		std::vector<ChordPad> pads = {{"C", {}, true, false}, {"Dm", {}, true, false}, {"Em", {}, true, false},
			{"F", {}, true, false}, {"G", {}, true, false}, {"Am", {}, true, false}, {"Bdim", {}, true, false},
			{"", {}, true, false}, {"", {}, true, false}, {"", {}, true, false}, {"", {}, true, false},
			{"", {}, true, false}};
		int rootKey = 0;                                    // 0 C to 11 B
		int reference = -1;                                 // the adaptive voicing reference pad, or -1
		std::vector<ChordPlayer> players = {ChordPlayer()}; // at least one
		int player = 0;                                     // the selected player, whose voicings the pads play
		int velocity = 100;                                 // of pads triggered with the mouse
		bool remote = false;          // notes from MIDI inputs on the remote keys trigger the pads
		int remoteStart = 36;         // C1: the first pad's remote key
		int remoteEnd = 47;           // B1: the last remote key
		std::string preset = "major"; // the preset loaded last, a scale-based one or the user's (chordPads.presets)
		std::string scale = "major";  // its scale, which the degrees and the assistant's levels are in
		bool stepInput = false;       // triggered pads become chord events (chordPads.step)
		bool moveInsert = false;
		time::Ticks stepPosition = 0;
		// Chord Pad Output Mode (reference manual p. 1347): on, the pads play into every MIDI and instrument track
		// that monitors or is record-enabled; off, only into those whose MIDI input is the chord pads.
		bool outputMode = true;
		bool latch = false;                 // Latch Chords (p. 1386): a pad plays until it is triggered again
		std::string overlaps = "holdFirst"; // holdFirst, legato or stopFirst (p. 1379)
		bool filterNotes = false;           // Filter Notes From MIDI Thru: remote keys without a chord play nothing
		// The chord modifiers' remote keys (p. 1387) and whether they are active: previous and next voicing, fewer
		// and more tensions, transpose down and up, by default C2 to F2, above the pads' range.
		bool modifiers = false;
		std::array<int, 6> modifierKeys = {48, 49, 50, 51, 52, 53};
		std::string remotePort;    // the MIDI input the remote keys come from (midi.portSettings key), empty for all
		bool snapPlayback = false; // Snap Playback to Musical Grid (p. 1349): to the quantize grid while playing
		// The player mode (p. 1378): plainChords or pattern, which plays the pattern with the chord's notes, with the
		// velocities of the pattern or of the MIDI keyboard (velocityFromKeyboard).
		std::string mode = "plainChords";
		PadPattern pattern;
		bool velocityFromKeyboard = false;
		bool flats = false; // Enh. Shift (p. 1363): the pads spell their notes with flats, such as Db for C#
		// The sections player mode (mode "sections", pp. 1381-1385) and the Player Remote Control tab (p. 1389): the
		// remote keys of the five sections (-1 for none), from the chord's lowest note up, and of five subsections,
		// each a section moved by an offset in semitones; sectionPlay sections (a pad key and a section key),
		// chordPads (a section key plays the section of the pad triggered last) or combination (either first);
		// latchPads (Latch Chord Pads: the sections go on after the pad key goes up); spread (Chord Note
		// Distribution: a chord of more notes than sections spreads them over the sections, else the top section
		// takes the rest); the muted sections; and the remote keys that select the previous and the next player and
		// mute the selected one.
		std::array<int, 5> sectionKeys = {55, 56, 57, 58, 59}; // G2 to B2
		std::array<int, 5> subsectionKeys = {-1, -1, -1, -1, -1};
		std::array<int, 5> subsectionSections = {0, 1, 2, 3, 4};
		std::array<int, 5> subsectionOffsets = {12, 12, 12, 12, 12};
		std::string sectionPlay = "sections";
		bool latchPads = false;
		bool spread = false;
		std::array<bool, 5> mutedSections = {false, false, false, false, false};
		std::array<int, 3> playerKeys = {-1, -1, -1}; // previous, next, mute
		// Modify All Pad Voicings, Modify All Pad Tensions and Transpose All Pads (p. 1387): what moves them, none,
		// aftertouch (channel pressure), pitchBend or controller, with its number.
		std::array<std::string, 3> controlSources = {"none", "none", "none"};
		std::array<int, 3> controlNumbers = {1, 1, 1};
	};

	// The shape of the curve from an automation point to the next one.
	enum class AutomationShape : uint8_t
	{
		Step,   // keeps the point's value until the next point
		Linear, // a straight ramp to the next point
		Curve,  // a bent ramp: see AutomationPoint::curve
	};

	struct AutomationPoint
	{
		ObjectId id = 0;
		time::Position position; // in the track's time base, like the track's events
		double value = 0.0;      // in the target's unit
		AutomationShape shape = AutomationShape::Linear;
		double curve = 0.0; // Curve: -1 to 1; above 0 the value moves fast at first, below 0 slowly at first
		// Ends its curve (reference manual p. 881): from here to the next point is a gap, where the parameter has its
		// static value.
		bool terminator = false;
	};

	// How a write pass ends when the control is released or writing is punched out (reference manual pp. 885-887).
	enum class AutomationWriteMode : uint8_t
	{
		Touch,     // writes while the control is touched; on punch out the parameter returns to the previous value
		Latch,     // keeps writing; the last value is kept until the pass ends
		Crossover, // like Latch, but the pass ends when a re-touched control crosses the previous curve
	};

	// The automation of one parameter on a track. Points at the same position make a jump; before the first point the
	// curve has its value, after the last point the last one's, unless the project uses virgin territory
	// (Project::virginTerritory). read: the curve plays; without it, or without points, the parameter keeps its static
	// value. write: parameter changes while playback runs are written as points of a pass (write modes come with
	// #122). suspendRead and suspendWrite suspend the reading and the writing of this lane (reference manual
	// pp. 892-893).
	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct AutomationLane
	{
		ObjectId id = 0;
		ObjectId track = 0;
		// Input and output busses have no track: their lanes (the strip's sections and an output bus's direct
		// routing switches) are on the bus, with track 0 (#2339, #108). Exactly one of them is not 0.
		ObjectId bus = 0;
		AutomationTarget target;
		bool read = true;
		bool write = false;
		bool suspendRead = false;
		bool suspendWrite = false;
		std::map<ObjectId, AutomationPoint> points;
		// Volume lanes: the trim curve that write passes in trim mode wrote, kept apart from the points until it is
		// frozen (#122, reference manual pp. 888-889). The lane plays its points with the trim curve's values added
		// (trimmedCurve); its values are changes in dB.
		std::map<ObjectId, AutomationPoint> trim;
	};

	// Linked channels (reference manual pp. 457-461, docs/features/link-groups.md): a change to one of them goes to the
	// others, for the settings the group links. A channel is in one link group at most. A VCA fader that controls the
	// group (pp. 515-519) adds its volume to theirs and passes its mute, solo, listen, monitor and record buttons on.
	struct LinkGroup
	{
		ObjectId id = 0;
		std::string name;
		// NOLINTNEXTLINE(readability-redundant-member-init): see Channel::instrumentParameters
		std::vector<ObjectId> channels = {}; // in the order they were linked
		bool volume = true;                  // relative changes of the fader; never with a VCA fader
		bool pan = false;                    // relative changes of the pan
		bool mute = false;                   // the mute, solo and listen buttons
		bool record = false;                 // the record enable and monitor buttons
		bool eq = false;                     // the equalizer's changes (channel.set eq)
		bool dynamics = false;               // the strip's changes: gate, compressor, limiter (channel.set strip)
		bool sends = true;                   // the sends' changes (channel.set sends)
		bool inserts = false;                // the inserts' settings, at the slot level (p. 460)
		bool automation = false;             // the automation lanes' read/write states
		bool routing = true;                 // the routing, on by default (p. 458)
		bool selection = true;               // the selection, on by default (p. 458)
		ObjectId vca = 0;                    // the channel of the VCA track that controls the group, or 0
	};

	inline bool operator==(const LinkGroup& a, const LinkGroup& b)
	{
		return std::tie(a.id, a.name, a.channels, a.volume, a.pan, a.mute, a.record, a.eq, a.dynamics, a.sends,
				   a.inserts, a.automation, a.routing, a.selection, a.vca) ==
			std::tie(b.id, b.name, b.channels, b.volume, b.pan, b.mute, b.record, b.eq, b.dynamics, b.sends, b.inserts,
				b.automation, b.routing, b.selection, b.vca);
	}

	// How the notation shows a drum sound's notes (reference manual p. 1237, docs/features/drum-editor.md), its choices
	// by the names in midi::g_drumNoteheads, g_drumVoices, g_drumInstrumentTypes and g_drumTechniques.
	struct DrumScore
	{
		uint8_t displayNote = 0;             // the pitch whose place on the treble staff the notes have
		std::string notehead = "default";    // the notehead set
		std::string voice = "up1";           // whose stems the notes share, and their direction
		std::string instrumentType = "none"; // the percussion instrument; none: the notation leaves the notes out
		std::string technique = "none";      // the playing technique
	};

	inline bool operator==(const DrumScore& a, const DrumScore& b)
	{
		return std::tie(a.displayNote, a.notehead, a.voice, a.instrumentType, a.technique) ==
			std::tie(b.displayNote, b.notehead, b.voice, b.instrumentType, b.technique);
	}

	// A drum sound of a drum map (#129, reference manual pp. 1235-1240, docs/features/drum-editor.md): the sound of
	// the pitch that is its index in the map.
	struct DrumSound
	{
		std::string name;
		midi::NoteValue snap; // the drum editor's grid and length for the sound
		bool mute = false;    // doesn't play
		uint8_t iNote = 0;    // the note played in that becomes this pitch
		uint8_t oNote = 0;    // the note that plays
		int channel = -1;     // 0-15, the MIDI channel it plays on; -1: Any, the note's
		std::string output;   // what it plays on instead of the track's output; empty: the track's (Default)
		DrumScore score;
	};

	inline bool operator==(const DrumSound& a, const DrumSound& b)
	{
		return std::tie(a.name, a.snap, a.mute, a.iNote, a.oNote, a.channel, a.output, a.score) ==
			std::tie(b.name, b.snap, b.mute, b.iNote, b.oNote, b.channel, b.output, b.score);
	}

	// Whether a drum sound's output names a MIDI output port: its key in midi.portSettings (backend/out/id), which
	// always has "/out/", rather than an instrument.
	inline bool isPortSoundOutput(const std::string& output)
	{
		return output.find("/out/") != std::string::npos;
	}

	// The instrument track's channel that a drum sound's output names, as its decimal id (the reference's Output
	// choices include instruments, p. 1238); 0 for a MIDI output port or Default.
	inline ObjectId instrumentSoundOutput(const std::string& output)
	{
		if (output.empty() || isPortSoundOutput(output))
			return 0;
		try
		{
			const unsigned long long id = std::stoull(output);
			return id <= std::numeric_limits<ObjectId>::max() ? static_cast<ObjectId>(id) : 0;
		}
		catch (const std::exception&)
		{
			return 0;
		}
	}

	inline constexpr int g_drumSounds = 128;

	// Settings for each of the 128 pitches that change how the notes of the tracks using the map play and come in,
	// and how the drum editor shows them.
	struct DrumMap
	{
		ObjectId id = 0;
		std::string name;
		std::array<DrumSound, g_drumSounds> sounds;
		std::array<uint8_t, g_drumSounds> order{}; // the drum sound list's order, from the top: each pitch once
	};

	inline bool operator==(const DrumMap& a, const DrumMap& b)
	{
		return std::tie(a.id, a.name, a.sounds, a.order) == std::tie(b.id, b.name, b.sounds, b.order);
	}

	// Articulation maps (#175, reference manual pp. 1262-1292, docs/features/articulation-maps.md).
	enum class ArticulationType : uint8_t
	{
		Attribute, // valid for single notes: notes have them
		Direction, // valid from its position to the next direction of its group: articulation controller events
	};

	struct Articulation
	{
		std::string name; // unique in its map
		ArticulationType type = ArticulationType::Direction;
		int group = 0; // its mutual exclusion group: an index into the map's groups
	};

	inline bool operator==(const Articulation& a, const Articulation& b)
	{
		return std::tie(a.name, a.type, a.group) == std::tie(b.name, b.type, b.group);
	}

	// What an output mapping sends: a note (a key switch), a control change, a program change or a MIDI 2.0 note-on
	// attribute (#1862).
	enum class OutputStatus : uint8_t
	{
		Note,
		Controller,
		Program,
		Attribute,
	};

	struct OutputEvent
	{
		OutputStatus status = OutputStatus::Note;
		uint8_t data1 = 0;  // the pitch, the controller number, the program or an attribute's type (0x10-0x1F)
		uint16_t data2 = 0; // the velocity, the controller value or an attribute's 16-bit data
		bool off = false;   // sent when the slot ends instead of when it starts
	};

	inline bool operator==(const OutputEvent& a, const OutputEvent& b)
	{
		return std::tie(a.status, a.data1, a.data2, a.off) == std::tie(b.status, b.data1, b.data2, b.off);
	}

	// A sound slot: the sound that notes with its articulations play, the output events that switch the instrument
	// to it and the MIDI modifiers it applies to the notes.
	struct SoundSlot
	{
		std::string name;
		std::string color;                      // "#rrggbb", or empty
		std::vector<std::string> articulations; // by name, at most one of each group
		int trigger = -1;                       // the remote trigger: a key or a program, 0-127; -1 for none
		std::vector<OutputEvent> outputs;
		int channel = -1;   // 0-15, the channel the notes play on; -1: their own
		int length = 100;   // percent of the notes' length
		int velocity = 100; // percent of the notes' velocity
		int transpose = 0;  // semitones
		bool addOn = false; // its output events add to the slot of the other groups (pp. 1272, 1281)
		int attack = 0;     // Attack Compensation: ms the notes start earlier (p. 1271)
		int separation = 0; // ms its key switches go before the notes, 0 for one sample (p. 1271)
		int minPitch = 0;   // the notes' pitch and velocity (MIDI 1) are kept in these ranges (pp. 1271-1272)
		int maxPitch = 127;
		int minVelocity = 1;
		int maxVelocity = 127;
	};

	inline bool operator==(const SoundSlot& a, const SoundSlot& b)
	{
		const auto tie = [](const SoundSlot& slot)
		{
			return std::tie(slot.name, slot.color, slot.articulations, slot.trigger, slot.outputs, slot.channel,
				slot.length, slot.velocity, slot.transpose, slot.addOn, slot.attack, slot.separation, slot.minPitch,
				slot.maxPitch, slot.minVelocity, slot.maxVelocity);
		};
		return tie(a) == tie(b);
	}

	struct ArticulationMap
	{
		ObjectId id = 0;
		std::string name;
		std::vector<std::string> groups; // the mutual exclusion groups, the first the most important; at least one
		std::vector<Articulation> articulations;
		std::vector<SoundSlot> slots; // the first is the default slot
		bool programTriggers = false; // remote triggers are program changes instead of key switches
		bool latch = true;            // a key switch's slot stays after its key's release
	};

	inline bool operator==(const ArticulationMap& a, const ArticulationMap& b)
	{
		return std::tie(a.id, a.name, a.groups, a.articulations, a.slots, a.programTriggers, a.latch) ==
			std::tie(b.id, b.name, b.groups, b.articulations, b.slots, b.programTriggers, b.latch);
	}

	// Patterns of the pattern editor (#181, reference manual pp. 895-937, docs/features/pattern-editor.md).
	enum class PatternMode : uint8_t
	{
		Drum, // a lane per drum sound
		Mono, // melodic: a lane per pitch, one step at a time
		Poly, // melodic: chords
	};

	enum class PlayDirection : uint8_t
	{
		Forward,
		Backward,
		Alternating, // forward, then backward, and so on
	};

	// A step of a step lane, with its parameters (the parameter lane, p. 929).
	struct PatternStep
	{
		int index = 0;                 // its position on the lane, from 0
		int length = 1;                // in steps: more than 1 ties the steps after it to it
		int velocity = 100;            // 1-127
		int repeats = 1;               // 1-10: it plays as that many sub-steps
		double offset = 0.0;           // -0.5 to 0.5 steps: micro-timing
		double probability = 1.0;      // 0-1: the chance that it plays, each time the lane plays
		double velocityVariance = 0.0; // 0-1: how far playback varies the velocity, up or down
		double gate = 1.0;             // 0.01-1: how much of its length the note lasts
	};

	inline bool operator==(const PatternStep& a, const PatternStep& b)
	{
		return std::tie(
				   a.index, a.length, a.velocity, a.repeats, a.offset, a.probability, a.velocityVariance, a.gate) ==
			std::tie(b.index, b.length, b.velocity, b.repeats, b.offset, b.probability, b.velocityVariance, b.gate);
	}

	// A row of the step display: the steps of one pitch.
	struct PatternLane
	{
		int pitch = 36;
		std::string name; // drum mode: the lane's name
		bool mute = false;
		bool solo = false;
		int length = 0;                                   // steps, 1-128; 0: the pattern's
		std::optional<midi::NoteValue> resolution;        // none: the pattern's
		PlayDirection direction = PlayDirection::Forward; // forward: the pattern's
		double swing = 0.0;                               // -1 to 1: added to the pattern's
		double offset = 0.0;                              // -1 to 1 steps: the whole lane earlier or later
		std::vector<PatternStep> steps;                   // by index, at most one starting at each
	};

	inline bool operator==(const PatternLane& a, const PatternLane& b)
	{
		return std::tie(
				   a.pitch, a.name, a.mute, a.solo, a.length, a.resolution, a.direction, a.swing, a.offset, a.steps) ==
			std::tie(b.pitch, b.name, b.mute, b.solo, b.length, b.resolution, b.direction, b.swing, b.offset, b.steps);
	}

	// A pattern of a track, which its pattern events (MidiPart::pattern) play over and over.
	struct Pattern
	{
		ObjectId id = 0;
		ObjectId track = 0; // the track whose pattern management lists it
		std::string name;
		PatternMode mode = PatternMode::Drum;
		int length = 16;            // Number of Steps, 1-128
		midi::NoteValue resolution; // Step Resolution, up to 1/64
		PlayDirection direction = PlayDirection::Forward;
		double swing = 0.0; // -1 to 1: how far every second step moves, in half steps
		std::vector<PatternLane> lanes;
		// The pattern of another track that midi::adoptPatterns made it a copy of, 0 for none. Not saved: in a loaded
		// project no pattern is a copy.
		ObjectId copiedFrom = 0;
	};

	inline bool operator==(const Pattern& a, const Pattern& b)
	{
		return std::tie(a.id, a.track, a.name, a.mode, a.length, a.resolution, a.direction, a.swing, a.lanes,
				   a.copiedFrom) ==
			std::tie(
				b.id, b.track, b.name, b.mode, b.length, b.resolution, b.direction, b.swing, b.lanes, b.copiedFrom);
	}

	// A color of the project's color set (reference manual pp. 115-118), which colors are picked from.
	struct ProjectColor
	{
		std::string name;
		std::string color; // "#rrggbb"
	};

	// The color set of new projects.
	std::vector<ProjectColor> factoryColors();

	// Whether text is a color as "#rrggbb".
	bool isColor(const std::string& text);

	// The channel types a mixer's filter shows or hides (reference manual p. 454): input and output busses, and the
	// channels of audio, instrument, MIDI, group, effect and VCA tracks; folders' group channels are group channels.
	inline constexpr std::array<const char*, 8> g_mixerChannelTypes = {
		"input", "audio", "instrument", "midi", "group", "effect", "vca", "output"};

	// The steps of a mixer's zoom palette (reference manual p. 448), from 1, and the default step.
	inline constexpr int g_mixerZoomSteps = 5;
	inline constexpr int g_mixerMaxChannelCount = 64; // Set Number of Channels' largest (reference manual p. 448)
	inline constexpr int g_mixerZoomDefault = 2;

	// What a mixer hides (#106, docs/features/mixer-window.md): channels and busses by id, and channel types; and its
	// zoom palette's channel width and section height (#542), steps from 1 to g_mixerZoomSteps.
	struct MixerView
	{
		std::vector<ObjectId> hidden;
		std::vector<std::string> hiddenTypes; // from g_mixerChannelTypes
		int channelWidth = g_mixerZoomDefault;
		int sectionHeight = g_mixerZoomDefault;
		// Set Number of Channels (reference manual p. 448): the strips the fader section fits, each its width divided
		// by the number, in place of channelWidth's step; 0 for none.
		int channelCount = 0;
		// The Zones tab's channels locked to the left or right of the fader section (reference manual pp. 436-437,
		// 443): always shown, and left out of the scrolling.
		std::vector<ObjectId> lockedLeft;
		std::vector<ObjectId> lockedRight;
		// Link Mixer Windows (reference manual p. 462, mixer-window.md): the linked mixer windows share what they
		// hide, their filter and their fader section's zoom, and scroll as one. The lower zone's mixer is never
		// linked.
		bool linked = false;

		bool operator==(const MixerView& other) const
		{
			return hidden == other.hidden && hiddenTypes == other.hiddenTypes && channelWidth == other.channelWidth &&
				sectionHeight == other.sectionHeight && channelCount == other.channelCount &&
				lockedLeft == other.lockedLeft && lockedRight == other.lockedRight && linked == other.linked;
		}
	};

	// A channel's or bus's settings in a mixer snapshot (#542, docs/features/mixer-snapshots.md): its id, fader, pan,
	// strip sections, sends and inserts. Busses keep no pan or sends, VCA channels only their fader.
	struct SnapshotChannel
	{
		ObjectId id = 0;
		double volume = 0.0;
		double pan = 0.0;
		StereoPanner panner = StereoPanner::Balance;
		double panLeft = -1.0;
		double panRight = 1.0;
		bool panBypass = false;
		ChannelSections sections = {};
		std::array<Send, g_maxSends> sends = {};
		std::vector<Slot> slots;           // the inserts, from top to bottom, with the ids they had
		size_t preFaderSlots = g_maxSlots; // how many of the inserts are before the fader

		bool operator==(const SnapshotChannel& other) const
		{
			return id == other.id && volume == other.volume && pan == other.pan && panner == other.panner &&
				panLeft == other.panLeft && panRight == other.panRight && panBypass == other.panBypass &&
				sections == other.sections && sends == other.sends && slots == other.slots &&
				preFaderSlots == other.preFaderSlots;
		}
	};

	// A mixer snapshot (reference manual pp. 444, 451-454): a name, notes and the settings of the channels and busses.
	struct MixerSnapshot
	{
		std::string name;
		std::string notes;
		std::vector<SnapshotChannel> channels;

		bool operator==(const MixerSnapshot& other) const
		{
			return name == other.name && notes == other.notes && channels == other.channels;
		}
	};

	inline constexpr size_t g_maxMixerSnapshots = 10;

	// A track visibility configuration (#166, reference manual p. 58): a name for a set of hidden tracks.
	struct VisibilityConfiguration
	{
		std::string name;
		std::vector<ObjectId> hidden; // stored like TrackVisibility::hidden

		bool operator==(const VisibilityConfiguration& other) const
		{
			return name == other.name && hidden == other.hidden;
		}
	};

	// What the project window's track list hides (#166, docs/features/track-visibility.md, reference manual pp. 80-82).
	struct TrackVisibility
	{
		// The hidden tracks, sorted, as stored: a hidden folder without the tracks inside it that it hides, unless
		// they were hidden on their own (#1533). Read them with hiddenTracks or trackVisibility.get, which add them.
		std::vector<ObjectId> hidden;
		// The mixer window whose channel visibility follows the tracks' (window1 to window4), or empty; the lower
		// zone's mixer always does.
		std::string sync;
		std::vector<VisibilityConfiguration> configurations;
		std::string configuration; // the active configuration's name, or empty
		// The track types the track list hides (Set Track Type Filter, reference manual pp. 67-68), sorted, as
		// trackTypeName writes them. A filter of its own, not part of a configuration.
		std::vector<std::string> hiddenTypes;

		bool operator==(const TrackVisibility& other) const
		{
			return hidden == other.hidden && sync == other.sync && configurations == other.configurations &&
				configuration == other.configuration && hiddenTypes == other.hiddenTypes;
		}
	};

	// One item of the ADM object structure (#189, docs/features/object-audio.md, reference manual pp. 837-838, 848):
	// the bed or an object, with its source track, object group and object ID.
	struct AdmObject
	{
		ObjectId id = 0;  // the item's id in the project
		bool bed = false; // the bed, or an object
		std::string name;
		ObjectId track = 0; // the source track, or 0 for none
		std::string group;  // the object group, or empty for none
		int objectId = 0;   // the ID the renderer uses, from 1 to 128
	};

	// One downmix configuration's trim and balance of the ADM renderer (#189, docs/features/object-audio.md, reference
	// manual pp. 845-846, 850): automatic uses the renderer's default trim and balance values; surroundTrim and
	// heightTrim lower the surround and height channels, in dB from -12 to 0; overheadBalance and listenerBalance
	// move the overhead or listener-plane content towards the front (1) or the rear (-1) when it is folded down.
	struct AdmTrimBalance
	{
		bool automatic = true;
		double surroundTrim = 0.0;
		double heightTrim = 0.0;
		double overheadBalance = 0.0;
		double listenerBalance = 0.0;

		bool operator==(const AdmTrimBalance& other) const
		{
			return automatic == other.automatic && surroundTrim == other.surroundTrim &&
				heightTrim == other.heightTrim && overheadBalance == other.overheadBalance &&
				listenerBalance == other.listenerBalance;
		}
	};

	// The ADM renderer's static trim and downmix settings (#189, reference manual pp. 845-846, 850): the downmixes are
	// those of the Trim and Balance Settings, Stereo Direct, 5.1/Stereo, 5.1.2, 5.1.4 and 7.1; stereoMode is the
	// rendering mode for stereo downmixes from 5.1 ("loro" for Lo/Ro, "ltrt" for Lt/Rt or "direct", rendered to stereo
	// directly) and surround51Mode that for downmixes to 5.1 ("standard", a 7.1 render whose side and rear surrounds
	// are added, "matrix", the same with matrix coefficients, or "direct", rendered to 5.1 directly).
	struct AdmTrimDownmix
	{
		AdmTrimBalance stereoDirect;
		AdmTrimBalance surround51Stereo;
		AdmTrimBalance surround512;
		AdmTrimBalance surround514;
		AdmTrimBalance surround71;
		std::string stereoMode = "loro";
		std::string surround51Mode = "standard";

		bool operator==(const AdmTrimDownmix& other) const
		{
			return stereoDirect == other.stereoDirect && surround51Stereo == other.surround51Stereo &&
				surround512 == other.surround512 && surround514 == other.surround514 &&
				surround71 == other.surround71 && stereoMode == other.stereoMode &&
				surround51Mode == other.surround51Mode;
		}
	};

	// The object structure of an ADM project (#189): the bed and objects in the order they were added, the object
	// groups available to them and the renderer's trim and downmix settings.
	struct AdmStructure
	{
		std::vector<AdmObject> objects;
		std::vector<std::string> groups = {"Dialog", "Music", "Effects", "Narration"};
		AdmTrimDownmix trimDownmix;

		bool operator==(const AdmStructure& other) const
		{
			return objects == other.objects && groups == other.groups && trimDownmix == other.trimDownmix;
		}
	};

	inline bool operator==(const AdmObject& a, const AdmObject& b)
	{
		return std::tie(a.id, a.bed, a.name, a.track, a.group, a.objectId) ==
			std::tie(b.id, b.bed, b.name, b.track, b.group, b.objectId);
	}

	// The track list's track heights and folded folders (#491, docs/features/track-list.md, reference manual pp. 217,
	// 225), saved with the project.
	struct TrackLayout
	{
		std::map<ObjectId, double> heights; // in dp, before vertical zoom; tracks without one have the default
		// The heights that lanes have of their own, by track and laneKey; the others are as high as their track.
		std::map<ObjectId, std::map<int, double>> laneHeights;
		std::vector<ObjectId> folded; // folder tracks, sorted

		bool operator==(const TrackLayout& other) const
		{
			return heights == other.heights && laneHeights == other.laneHeights && folded == other.folded;
		}
	};

	// A workspace (#163, docs/features/workspaces.md, reference manual pp. 1576-1578): a name for a window layout, the
	// user setting ui.layout as JSON text, with the windows that are open and where they are.
	struct Workspace
	{
		std::string name;
		std::string layout;
	};

	// The project's workspaces and the workspace the project was last shown in.
	struct ProjectWorkspaces
	{
		std::vector<Workspace> workspaces; // the project workspaces, in the user's order
		std::string activeType;            // global or project; empty for none
		std::string active;                // the active workspace's name
	};

	// The record file types and bit depths of the project setup (reference manual pp. 129-130), as the engine API
	// names them. Recording (#96) writes its files in them.
	inline constexpr std::array<const char*, 4> g_recordFileTypes = {"wav", "broadcastWav", "aiff", "flac"};
	inline constexpr std::array<const char*, 5> g_recordBitDepths = {"int16", "int24", "int32", "float32", "float64"};

	// The project setup's settings that only clients and recording read (#78, docs/features/project-setup.md); the
	// sample rate, pan law and maximum volume are the project's own.
	struct ProjectSetup
	{
		std::string recordFileType = "wav";   // one of g_recordFileTypes
		std::string recordBitDepth = "int24"; // one of g_recordBitDepths
		time::FrameRate frameRate = time::g_fps25;
		double startTime = 0.0;               // the time shown at the project start, in seconds
		double length = 600.0;                // in seconds
		int barOffset = 0;                    // added to the bar numbers shown
		std::string timeFormat = "barsBeats"; // the primary time format: one of g_rulerTimeFormats
		std::string hmtType = "none";         // Hermode tuning's type: one of midi::g_hmtTypes
		int hmtDepth = 100;                   // Hermode tuning's depth, 0 to 100 percent
	};

	// The longest a project can be, in seconds: 24 hours, which its start time stays under too (reference manual
	// p. 128).
	inline constexpr double g_maxProjectLength = 86400.0;

	// The sample rates a project can have, in Hz: from the lowest common one to the highest that export writes. Far
	// outside them the conversions between ticks and samples leave a time::Ticks or a time::Samples.
	inline constexpr double g_lowestSampleRate = 8000.0;
	inline constexpr double g_highestSampleRate = 768000.0;

	// The automation panel's Settings page (reference manual pp. 893-894, docs/features/automation-panel.md), which
	// automation.get and automation.set carry: settings saved with the project, not part of undo.
	struct AutomationSettings
	{
		bool showDataOnTracks = true;             // events shown on automation tracks
		bool continueOnTransportJump = false;     // writing isn't blocked when locating
		bool revealOnWrite = false;               // the automation track reveals on writing
		std::string lastTouchedParameter = "off"; // off, atTop, nextAutomationTrack
		double returnTime = 0.0;                  // seconds, 0 to 10
		double reductionLevel = 50.0;             // percent, 0 to 100
		double spikeDetectionRange = 0.0;         // milliseconds, 0 to 200
		std::string freezeTrim = "manually";      // manually, onPassEnd, onLeavingTrimMode
		// The Operations page's Suspend Read and Suspend Write (pp. 892-893): the parameter groups (g_automationGroups)
		// whose lanes don't play, or aren't written, whatever the lanes' own flags say.
		std::set<std::string> suspendRead;
		std::set<std::string> suspendWrite;
	};

	// The automation panel's parameter groups (reference manual pp. 892-893).
	inline constexpr std::array<const char*, 8> g_automationGroups = {
		"volume", "pan", "eq", "dynamics", "sends", "inserts", "mute", "others"};

	// The group of a target: the equalizer's and the channel strip's (dynamics) sections, the audio sends, the
	// plugins in insert slots; others: the pre section, the direct routing switches, instruments, MIDI effects and
	// MIDI controllers.
	const char* automationGroup(const AutomationTarget& target);

	// Whether a lane's curve plays: read on, and neither the lane's nor its group's reading suspended.
	inline bool readsAutomation(const AutomationLane& lane, const AutomationSettings& settings)
	{
		return lane.read && !lane.suspendRead &&
			(settings.suspendRead.empty() || settings.suspendRead.count(automationGroup(lane.target)) == 0);
	}

	// Where MIDI controller data that a record-enabled track receives while it writes automation goes (reference
	// manual p. 1184): into its MIDI part or onto an automation track of the controller.
	enum class CcRecordDestination : uint8_t
	{
		MidiPart,
		AutomationTrack,
	};

	// How a controller's automation track and its MIDI part data combine on playback (reference manual p. 1185).
	// UseGlobalSettings is only an individual controller's: it takes the global mode.
	enum class CcAutomationMergeMode : uint8_t
	{
		UseGlobalSettings,
		Replace1PartRange,
		Replace2LastValueContinues,
		Average,
		Modulation,
	};

	// One controller's own destination and merge mode (reference manual p. 1184).
	struct CcAutomationController
	{
		CcRecordDestination recordDestination = CcRecordDestination::MidiPart;
		CcAutomationMergeMode mergeMode = CcAutomationMergeMode::UseGlobalSettings;

		bool operator==(const CcAutomationController& other) const
		{
			return recordDestination == other.recordDestination && mergeMode == other.mergeMode;
		}
	};

	// The CC Automation Setup dialog (reference manual pp. 1183-1185): global settings and individual controller
	// settings, saved with the project, not part of undo. Playback combines a controller's part and track data by
	// the merge modes (rendersnapshot.cpp, mergeControllerAutomation).
	struct CcAutomationSettings
	{
		CcRecordDestination recordDestinationOnConflict = CcRecordDestination::MidiPart;
		CcAutomationMergeMode globalMergeMode = CcAutomationMergeMode::Replace1PartRange;
		std::map<uint8_t, CcAutomationController> controllers; // individual settings, by controller number 0-127

		// Where a controller's data goes while a track records and writes automation: its own setting, or the global
		// one.
		CcRecordDestination recordDestination(uint8_t controller) const
		{
			const auto found = controllers.find(controller);
			return found != controllers.end() ? found->second.recordDestination : recordDestinationOnConflict;
		}
		// The merge mode that applies to a controller: its own unless that says UseGlobalSettings.
		CcAutomationMergeMode mergeMode(uint8_t controller) const
		{
			const auto found = controllers.find(controller);
			if (found == controllers.end() || found->second.mergeMode == CcAutomationMergeMode::UseGlobalSettings)
				return globalMergeMode;
			return found->second.mergeMode;
		}
	};

	// One layer of a layered instrument (#1854, docs/features/layered-instruments.md): an instrument track that plays
	// the notes of the layered instrument's source that this filter lets through, as it receives them from the source.
	struct InstrumentLayer
	{
		ObjectId track = 0;
		int keyLow = 0; // the note range that passes, MIDI keys 0 to 127
		int keyHigh = 127;
		int velocityLow = 1; // the velocity range that passes, MIDI 1.0 velocities 1 to 127
		int velocityHigh = 127;
		int transpose = 0;          // semitones added to a note that passes, which plays nothing beyond 0 to 127
		uint16_t channels = 0xFFFF; // the MIDI channels that pass: bit n is channel n + 1

		bool operator==(const InstrumentLayer& other) const
		{
			return std::tie(track, keyLow, keyHigh, velocityLow, velocityHigh, transpose, channels) ==
				std::tie(other.track, other.keyLow, other.keyHigh, other.velocityLow, other.velocityHigh,
					other.transpose, other.channels);
		}
	};

	// Several instruments played from one track: the MIDI track source holds the parts, the instrument tracks of the
	// layers play them, in the folder track with a group channel that sums them. Identified by its folder's id.
	struct LayeredInstrument
	{
		ObjectId folder = 0;
		ObjectId source = 0;
		std::vector<InstrumentLayer> layers;

		bool operator==(const LayeredInstrument& other) const
		{
			return folder == other.folder && source == other.source && layers == other.layers;
		}
	};

	// A node of a shaper's envelope (ModulatorType::Shaper): curve, -1 to 1, bends the segment after it.
	struct ModulatorNode
	{
		double position = 0.0; // 0 to 1
		double value = 0.0;    // 0 to 1
		double curve = 0.0;

		bool operator==(const ModulatorNode& other) const
		{
			return std::tie(position, value, curve) == std::tie(other.position, other.value, other.curve);
		}
	};

	// What a modulator moves: a parameter of its track's channel, or with modulator one of that modulator of the track,
	// target's parameter (a ModulatorParameter) alone.
	struct ModulatorConnection
	{
		ObjectId id = 0;
		AutomationTarget target;
		ObjectId modulator = 0;
		double depth = 0.0;   // -1 to 1, of the parameter's range
		bool bipolar = false; // the signal goes from -1 to 1 instead of 0 to 1
		bool bypass = false;

		bool operator==(const ModulatorConnection& other) const
		{
			return target == other.target &&
				std::tie(id, modulator, depth, bipolar, bypass) ==
				std::tie(other.id, other.modulator, other.depth, other.bipolar, other.bypass);
		}
	};

	// A modulator (#187, docs/features/modulators.md) of a track with an audio channel.
	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct Modulator
	{
		ObjectId id = 0;
		ObjectId track = 0;
		std::string type; // modulatorTypes()
		std::string name;
		bool bypass = false;
		std::map<uint32_t, double>
			parameters;                   // the values set, by ModulatorParameter; the others are at their defaults
		std::vector<ModulatorNode> nodes; // a shaper's, by position
		ObjectId trigger = 0; // the MIDI or instrument track whose notes retrigger it, or 0 for its own track
		// The side-chain sources of an Envelope Follower's or Sample & Hold's input (reference manual pp. 1075-1076):
		// each a send from a channel, summed in this order. Empty: the track's own audio (Envelope Follower) or the
		// Input parameter (Sample & Hold).
		std::vector<SideChainSource> sideChain;
		std::vector<ModulatorConnection> connections;
		// A/B settings (reference manual pp. 1066, 1069): while settingsB, parameters and nodes are the B settings
		// and otherParameters and otherNodes the A ones, else the other way round; no otherParameters until the
		// first switch, which starts B as a copy of A, or modulator.applyCompare, which makes both from the current
		// settings.
		bool settingsB = false;
		std::optional<std::map<uint32_t, double>> otherParameters;
		std::vector<ModulatorNode> otherNodes;

		bool operator==(const Modulator& other) const
		{
			return std::tie(id, track, type, name, bypass, parameters, nodes, trigger, sideChain, connections,
					   settingsB, otherParameters, otherNodes) ==
				std::tie(other.id, other.track, other.type, other.name, other.bypass, other.parameters, other.nodes,
					other.trigger, other.sideChain, other.connections, other.settingsB, other.otherParameters,
					other.otherNodes);
		}
	};

	// The independent track loop of an editor: its MIDI parts, whose events from start to end, project ticks, play
	// again and again (#719).
	struct TrackLoop
	{
		std::vector<ObjectId> parts;
		time::Ticks start = 0;
		time::Ticks end = 0;
	};

	inline bool operator==(const TrackLoop& a, const TrackLoop& b)
	{
		return std::tie(a.parts, a.start, a.end) == std::tie(b.parts, b.start, b.end);
	}

	// What a project file keeps of the transport (#2881, reference manual pp. 313-319): the project cursor, the
	// locators and the punch points as musical positions, which a tempo change doesn't move.
	struct TransportState
	{
		time::Ticks cursor = 0;
		time::Ticks left = 0;
		time::Ticks right = 0;
		bool cycle = false;
		bool lockPunchToLocators = true;
		time::Ticks punchInPosition = 0;
		time::Ticks punchOutPosition = 0;
		bool punchIn = false;
		bool punchOut = false;
		bool preRoll = false;
		double preRollSeconds = 0.0;
		bool postRoll = false;
		double postRollSeconds = 0.0;
	};

	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct Project
	{
		std::string name = "Untitled";
		double sampleRate = 48000.0;
		// The tempo the project plays: the tempo track's tempo events while it is active (tempo track mode), the fixed
		// tempo otherwise (#155, reference manual p. 1446).
		time::TempoMap tempo{120.0};
		bool tempoTrackActive = false;
		// The tempo of the mode not in use: the tempo track's events in fixed tempo mode, the fixed tempo (one point)
		// in tempo track mode. Switching modes swaps it with tempo; tempoTrack() and fixedTempo() read either.
		time::TempoMap otherTempo{120.0};
		time::SignatureMap signatures;
		AutoFades autoFades; // for audio tracks without settings of their own
		PanLaw panLaw = PanLaw::Minus3;
		double maxVolume = 6.0;                             // the top of the faders, in dB: 6 or 12
		std::vector<ProjectColor> colors = factoryColors(); // at least one
		ProjectSetup setup;
		ObjectId nextId = 1;

		std::vector<Bus> busses;      // in the order they are shown
		std::vector<CueMix> cueMixes; // in slot order, at most g_maxCueMixes
		std::vector<ObjectId> tracks; // top-level tracks, from top to bottom
		std::map<ObjectId, Track> trackById;
		std::map<ObjectId, Channel> channels;
		std::map<ObjectId, Slot> slots;
		std::map<ObjectId, MediaFile> media;
		// The media files that an edit of their audio has taken a clip off (#2831). Not part of undo or the file.
		std::set<ObjectId> replacedMedia;
		std::map<ObjectId, Clip> clips;
		std::map<ObjectId, PoolFolder> poolFolders;
		std::map<ObjectId, AudioEvent> audioEvents;
		std::map<ObjectId, AudioPart> audioParts;
		std::map<ObjectId, MidiPart> midiParts;
		std::map<ObjectId, Marker> markers;
		std::map<ObjectId, VideoEvent> videoEvents; // on video tracks (#198)
		ObjectId activeMarkerTrack = 0;             // the marker track that marker commands use by default, or 0
		std::map<ObjectId, AutomationLane> automation;
		// The parameters the plugins in the slots reported, by slot. Filled by the engine as plugins are made and as
		// they change values (plugin.parameters, automation.pluginChanges); not part of the file, while undo of the
		// commands that change them puts them back.
		std::map<ObjectId, std::vector<PluginParameter>> pluginParameters;
		// The keys the plugin instruments name, by their channel's id (plugin.parameters): the sounds their pads play
		// (reference manual p. 1234). Neither in the file nor part of undo; the revision counts their changes.
		std::map<ObjectId, InstrumentNoteNames> instrumentNoteNames;
		uint64_t noteNamesRevision = 0;
		// The note expressions the plugin instruments list, by their channel's id (plugin.parameters), with the
		// revision that counts their changes. Not part of the file or undo.
		std::map<ObjectId, InstrumentNoteExpressions> instrumentNoteExpressions;
		uint64_t noteExpressionsRevision = 0;
		// The names of the plugin instruments by their ids, as a file has them, for those that aren't installed here
		// (#2933); a channel has only the id. Not part of undo.
		std::map<std::string, std::string> instrumentNames;
		std::map<ObjectId, LinkGroup> linkGroups;
		Arranger arranger;
		// Arranger mode, its jump mode and the active chain (0: the first one): settings saved with the project, not
		// part of undo.
		bool arrangerMode = false;
		ArrangerJump arrangerJump = ArrangerJump::None;
		ObjectId arrangerChain = 0;
		int rootKey = -1;                     // the Project Root Key (#168): -1 for none, 0 C to 11 B
		TransposeTrack transpose;             // the transpose track's events and controls; reset when the track goes
		ChordTrack chords;                    // the chord track's (#173); reset when the track goes
		ChordPads chordPads;                  // the chord pads (#174)
		std::map<ObjectId, DrumMap> drumMaps; // a new project has the GM Map (#129)
		std::map<ObjectId, ArticulationMap> articulationMaps; // (#175)
		std::map<ObjectId, Pattern> patterns;                 // the pattern editor's (#181)
		std::vector<LayeredInstrument> layered;               // the layered instruments (#1854)
		std::vector<Modulator> modulators;                    // the tracks', each track's in their order (#187)
		// The project input transformer's modules, which the MIDI and instrument tracks whose input transformer is in
		// project mode share (#178).
		midi::InputTransformerModules inputTransformer;
		// Virgin territory instead of initial values (reference manual p. 881): automation lanes have gaps before their
		// first and after their last point too, where their parameters have their static values. A setting saved with
		// the project, not part of undo.
		bool virginTerritory = false;
		AutomationSettings automationSettings; // the automation panel's Settings page, Suspend Read and Suspend Write
		CcAutomationSettings ccAutomation;     // the CC Automation Setup dialog (MIDI > CC Automation Setup)
		// A track preset's (track.savePreset keep): which of their MIDI channel and patch (program and bank) its MIDI
		// tracks keep, "channel" or "patch", the other left at its default, which loading the preset leaves as the
		// track has it (reference manual p. 238); empty: both, and in projects.
		std::string presetKeeps;

		// The quantize settings that apply when none are given, and whether recording quantizes (#132). Settings,
		// not part of undo.
		midi::QuantizeSettings quantize;
		bool autoQuantize = false;
		// The preset last chosen with quantize.set, saved or renamed while the quantize settings are its own, which
		// quantize.get reports among presets with equal settings (#770); empty once the settings change. A setting,
		// not part of undo.
		std::string quantizePreset;
		// Snap and grid (#87): settings, not part of undo.
		SnapSettings snap;
		// The nudge grid (#2206): the snap grid the nudge commands use, a setting of its own, not part of undo.
		NudgeSettings nudge;
		// Visible Tempo Lower and Upper Limit (reference manual pp. 162-163): the tempos in BPM that the tempo curve
		// shows, each none for one that follows the tempo events. A display choice, not part of undo.
		std::optional<double> tempoLowerLimit;
		std::optional<double> tempoUpperLimit;
		// The color last given to events or parts, for editing.autoTrackColor's lastApplied: not part of undo or the
		// file, and kept when another project is opened or a new one made (reference manual p. 1621).
		std::string lastAppliedColor;
		// Solo Instrument (reference manual p. 1223): the selected notes of the drum editors that have it on. Of the
		// tracks with a drum map that these notes are on, only the notes with their pitches play. Set from the editor
		// views (editors.cpp); not part of undo or the file.
		std::vector<std::pair<ObjectId, ObjectId>> soloNotes; // each a part and a note of it
		// Solo Editor (reference manual pp. 693, 1191): the parts of the editors that have it on. Of the audio tracks,
		// only the events of these parts play, and with a MIDI part among them of the MIDI parts only these; none until
		// an editor soloes. Set from the editor views (editors.cpp); not part of undo or the file.
		std::optional<std::vector<ObjectId>> soloParts;
		// Independent Track Loop (reference manual pp. 700-701, 1142): the loops of the editors that have it on, and
		// the project cycle's start and end while it is on, which starts the loops anew. Set from the editor views and
		// the transport; not part of undo or the file.
		std::vector<TrackLoop> trackLoops;
		// Record in Editor (reference manual pp. 349-350, 1191): the active MIDI parts of the editors that have it on,
		// the editor window's first; the first one on a track takes what that track records. Set from the editor views;
		// not part of undo or the file.
		std::vector<ObjectId> recordParts;
		std::optional<std::pair<time::Samples, time::Samples>> cycle;
		// What each mixer hides (#106), by mixer: lower, window1 to window4. Settings, not part of undo.
		std::map<std::string, MixerView> mixers;
		// Undo and Redo Visibility Change (reference manual p. 457), by mixer: the views before its last visibility
		// changes (first) and those it undid (second), the newest last. Not part of undo or the file.
		std::map<std::string, std::pair<std::vector<MixerView>, std::vector<MixerView>>> mixerHistory;
		// The mixer snapshots (#542), at most g_maxMixerSnapshots, in the order they were saved.
		std::vector<MixerSnapshot> mixerSnapshots;
		// What the track list hides (#166). A setting, not part of undo.
		TrackVisibility trackVisibility;
		// Undo and Redo Visibility Change of the tracks (reference manual pp. 456-457): the visibilities before
		// their last changes (first) and those it undid (second), the newest last. Not part of undo or the file.
		std::pair<std::vector<TrackVisibility>, std::vector<TrackVisibility>> trackVisibilityHistory;
		// The track heights and folded folders (#491). Settings, not part of undo.
		TrackLayout trackLayout;
		// The project workspaces and the active workspace (#163). Settings, not part of undo.
		ProjectWorkspaces workspaces;
		// The ADM object structure (#189). An edit, saved with the project.
		AdmStructure adm;
		// Export queue definitions in order, as JSON text (settings and the range's projectSampleRate). Saved with
		// the project, not part of musical undo. At most 20; no rendering progress is stored here.
		std::vector<std::string> exportQueue;
		// The settings of the last export as JSON text, without its range, or empty. Saved with the project, not part
		// of undo.
		std::string lastExport;

		// The metronome and count-in (#101). Settings, not part of undo.
		metronome::MetronomeSettings metronome;

		// The transport's state (#2881), only while the project is written to a file or was just read from one: the
		// audio engine's transport has it otherwise. None in a file without it.
		std::optional<TransportState> transport;

		// Where the project's preview starts (reference manual p. 132), in samples; none to start from a middle section
		// of the project. A setting saved with the project, not part of undo.
		std::optional<time::Samples> previewStart;

		// Reserves the last signed integer for nextId; throws when Lua could no longer receive a positive id.
		ObjectId newId();

		// The replacedMedia that no clip uses or renders from, which only undo brings back: saved files leave them out.
		std::set<ObjectId> supersededMedia() const;

		// Every track id from top to bottom, folders before the tracks they contain.
		std::vector<ObjectId> trackOrder() const;

		// Whether a folder around the track has Group Editing on, which overrides the groups (#2908) of the events in
		// it (reference manual p. 275).
		bool inEditGroup(ObjectId track) const;

		// The tempo track's tempo events, in either tempo mode.
		const time::TempoMap& tempoTrack() const { return tempoTrackActive ? tempo : otherTempo; }
		time::TempoMap& tempoTrack() { return tempoTrackActive ? tempo : otherTempo; }
		// The tempo of fixed tempo mode, in either tempo mode.
		double fixedTempo() const { return (tempoTrackActive ? otherTempo : tempo).points().front().bpm; }
	};

	// An empty project with a stereo input and a stereo output bus.
	Project newProject();

	// The main mix, or 0 if the project has no output bus.
	ObjectId mainMix(const Project& project);

	// How many ticks from its start the longest project lasts at its tempo: g_maxPosition samples long. At 999 BPM and
	// the lowest sample rate that is about 10^18 ticks, which still fits a time::Ticks. Edits that compute positions,
	// such as the rule editors', stop there.
	time::Ticks longestProjectTicks(const Project& project);

	// By how many samples a channel's delay moves its track's events when they play (Channel::delay, #2930).
	time::Samples delaySamples(const Project& project, const Channel& channel);

	// The tick that plays delay samples after another one, or before it if delay is negative: at any tempo the same
	// time later. It can lie before the project's start, where nothing plays.
	time::Ticks delayedTicks(const Project& project, time::Ticks tick, time::Samples delay);

	// By how many samples a delay moves a note that starts at a tick: not to before the project's start, where the
	// note plays with its whole length.
	time::Samples noteDelay(const Project& project, time::Ticks start, time::Samples delay);

	// The project's video tracks (#198), in track list order from top to bottom.
	std::vector<ObjectId> videoTracks(const Project& project);

	// Whether the tempo or signature track's Lock is on (reference manual pp. 162-163): commands that would change the
	// tempo track's events or the time signature events refuse to then (#729, #1956, #2859).
	bool trackLocked(const Project& project, TrackType type);

	// Whether a track's Lock is on (reference manual pp. 171-180, #2929).
	bool trackLocked(const Project& project, ObjectId track);

	// Whether an audio event or a part is protected from editing: by its own Lock (reference manual p. 276) or by its
	// track's (trackLocked).
	template <typename T> bool isLocked(const Project& project, const T& item)
	{
		return item.lock || trackLocked(project, item.track);
	}

	// The longest project's end in a time base: g_maxPosition samples, or longestProjectTicks ticks. Commands keep
	// event, part and note positions and lengths and media lengths within it, and so does loading a project, so that
	// a position plus a length can't overflow (#1906).
	int64_t longestPosition(const Project& project, time::TimeBase base);

	// Cuts event, part and note positions and lengths, notes' expression point positions and media lengths past
	// longestPosition there: what both project loaders do, as a file edited elsewhere can hold any (#1906, #1831).
	void cutAtLongest(Project& project);

	// Makes the first top-level output bus the main mix if no bus is.
	void keepMainMix(Project& project);

	// The link group a channel is in, or none.
	const LinkGroup* linkGroupOf(const Project& project, ObjectId channel);

	// The link group a VCA fader's channel controls, or none.
	const LinkGroup* controlledBy(const Project& project, ObjectId vca);

	// The channel whose instrument a track's instrument lanes automate: an instrument track's or rack return's own,
	// and the instrument channel a MIDI track plays (#639); none for other tracks and a MIDI track routed elsewhere.
	const Channel* instrumentChannelOf(const Project& project, const Track& track);

	// Gives a track the default quick controls of the instrument it plays in place of its assignments (reference manual
	// pp. 1007-1010, processors::defaultQuickControls): an instrument track's or rack return's own instrument's
	// parameters, a MIDI track's those of the instrument track it plays, with that track; a built-in instrument gives
	// its defaults, a hosted one the remote controls page model gives it, or its first 8 automatable parameters. A
	// track that plays no instrument gets its channel's first hosted effect insert's first 8 automatable, non-hidden,
	// writable parameters. False, and nothing changed, for a track that has neither. Defined with the quickControl.*
	// commands.
	bool assignDefaultQuickControls(const ProjectModel& model, const Project& project, Track& track);

	// The VCA faders that control a channel, nearest first: the one of its link group, the one of that VCA fader's
	// group, and so on (nested VCA faders, reference manual p. 518). Stops before a VCA fader it has met, so a loop
	// ends it.
	std::vector<ObjectId> vcaChain(const Project& project, ObjectId channel);

	// The channels a change of key on a channel goes on to (docs/features/link-groups.md): the other channels of its
	// link group if the group links key (and linked), the channels of the group it controls if it is a VCA fader and
	// key is one of its buttons, and from each of them on in the same way. key is one channel.set changes: volume,
	// pan, eq, strip, sends, or one of its buttons (mute, solo, soloDefeat, listen, monitor, recordEnable).
	std::vector<ObjectId> linkedTo(const Project& project, ObjectId channel, const std::string& key, bool linked);
	// As above, and then the channels of quick (Q-Link, reference manual p. 461) with the channels linked to them, as
	// if one group linked them all: each once, and not the channel itself.
	std::vector<ObjectId> linkedTo(const Project& project, ObjectId channel, const std::string& key, bool linked,
		const std::vector<ObjectId>& quick);

	// Moves the fader (key volume) or the pan (key pan) of a channel linked to one whose own moved by moved, as
	// channel.set and parameter.set both pass it on (docs/features/link-groups.md): by as much, stopping at its ends,
	// on a channel that has it. A channel with audio has both, a VCA fader's channel only the fader.
	void followLinkedMove(const Project& project, Channel& to, const std::string& key, double moved);
	// By how much the channels linked to one whose volume or send level goes from one level to another move theirs, in
	// dB: a level below -60 dB, silence too, counts as -60 dB. So a move into silence and back keeps the offsets
	// between linked channels, and a step out of silence isn't one of 84 dB.
	double linkedLevelMove(double from, double to);

	// Gives a part's notes and controllers new ids, hidden ones too.
	void renumber(Project& project, MidiPart& part);

	// Takes a part out of its shared copies before its contents change for its own sake: its events get new ids
	// (renumber), so that it no longer shares them.
	void detach(Project& project, MidiPart& part);

	// Moves a note or a controller by ticks in its part, as when the part's start moves or it goes into another part:
	// where it was before quantizing, and where quantizing put it, move along, so that resetting still puts it back
	// (#2957).
	void moveWithOrigin(Note& note, time::Ticks by);
	void moveWithOrigin(Controller& controller, time::Ticks by);
	// Points a controller that quantizing moved with a note at the note's new id, if newIds has one, by the old.
	void followNote(Controller& controller, const std::map<ObjectId, ObjectId>& newIds);

	// What is wrong with a bus of the project, or empty: its number of ports, a child bus's parent and channels.
	std::string busProblem(const Project& project, const Bus& bus);

	// Whether a marker is long enough: a cycle marker ends at least one sample after its position.
	bool hasMinimumLength(const Project& project, const Marker& marker);

	// Moves the end of a cycle marker that isn't long enough, e.g. after a new time base or sample rate, to one sample
	// after its position. Returns whether it moved it.
	bool keepMinimumLength(const Project& project, Marker& marker);

	// Moves the end of an arranger event that isn't at least one sample long to one sample after its position, as
	// keepMinimumLength does for cycle markers. Returns whether it moved it.
	bool keepMinimumLength(const Project& project, ArrangerEvent& event);

	// Moves the end of a video event that isn't at least one sample long to one sample after its position, as
	// keepMinimumLength does for cycle markers. Returns whether it moved it.
	bool keepMinimumLength(const Project& project, VideoEvent& event);

	// The project's active arranger chain: arrangerChain, or the first chain if that is gone; none without chains.
	const ArrangerChain* activeArrangerChain(const Project& project);

	// Root key names (#168): "" for none (-1), then "C", "C#" and so on to "B" (0 to 11).
	const std::vector<std::string>& rootKeyNames();
	std::string rootKeyName(int key);
	std::optional<int> rootKeyFromName(const std::string& name);

	// The step from a part's root key to the project root key, the nearer way (-5 to 6 semitones): 0 for an
	// Independent part and unless both have a root key. project.get gives it as each part's rootKeyTranspose.
	int rootKeyTranspose(const Project& project, const MidiPart& part);
	int rootKeyTranspose(const Project& project, const AudioEvent& event); // #1368

	// The semitones a part's notes play transposed by at a position (project samples): an Independent part's own
	// transpose as it is; a part that follows global transposition plays its own transpose plus the step from its
	// root key to the project root key, the nearer way (-5 to 6; nothing unless both have one), plus the value of
	// the transpose event playing there unless the transpose track is muted — with Keep Transpose in Octave Range
	// the whole sum kept within 7 semitones either way, 8 up playing 4 down (#896, reference manual pp. 419-421).
	int globalTranspose(const Project& project, const MidiPart& part, time::Samples at);
	// The same for an audio event, with its own Transpose (#1555): the semitones playback shifts its pitch by (#1368).
	int globalTranspose(const Project& project, const AudioEvent& event, time::Samples at);

	// Whether folder is the pool's Audio folder (0) or a pool folder whose parents lead there without passing
	// excluded: false for a folder that isn't there, one in a loop, and excluded or a folder inside it.
	bool poolFolderOutside(const Project& project, ObjectId folder, ObjectId excluded);

	// The track or the bus that owns an automation lane (#2339).
	inline ObjectId automationOwner(const AutomationLane& lane)
	{
		return lane.track != 0 ? lane.track : lane.bus;
	}

	// Whether an id is an input or output bus's.
	inline bool isBus(const Project& project, ObjectId id)
	{
		return std::any_of(project.busses.begin(), project.busses.end(), [id](const Bus& bus) { return bus.id == id; });
	}

	// The insert slots of a channel with audio or of a top-level bus, which Slot::channel names; no slots
	// (nullptr) for anything else.
	template <typename Ids, typename Count> struct InsertChainOf
	{
		Ids* slots = nullptr;
		Count* preFaderSlots = nullptr;

		explicit operator bool() const { return slots != nullptr; }
		size_t indexOf(ObjectId slot) const
		{
			return static_cast<size_t>(std::find(slots->begin(), slots->end(), slot) - slots->begin());
		}
	};
	using InsertChain = InsertChainOf<std::vector<ObjectId>, size_t>;
	using ConstInsertChain = InsertChainOf<const std::vector<ObjectId>, const size_t>;
	InsertChain insertChain(Project& project, ObjectId owner);
	ConstInsertChain insertChain(const Project& project, ObjectId owner);

	// The time base of a lane's points: its track's, and musical on a bus.
	inline time::TimeBase automationTimeBase(const Project& project, const AutomationLane& lane)
	{
		const auto track = project.trackById.find(lane.track);
		return track != project.trackById.end() ? track->second.timeBase : time::TimeBase::Musical;
	}

	// Whether an object can take sends: a group/effect channel (including a folder's), or one of its child busses.
	bool isSendDestination(const Project& project, ObjectId channel);

	// Whether audio routed to an object reaches a plugin's side-chain input (#74, reference manual pp. 559, 996-997):
	// a channel's insert slot, or a channel that hosts a plugin instrument, whose slot has the channel's id. An output
	// bus's slots take SideChainSource only. The route's side-chain input says which of the plugin's inputs it is, or
	// from g_stripSideChainInput on that it goes to the strip of any channel with audio instead (#3370).
	bool isSideChainDestination(const Project& project, ObjectId destination, uint32_t sideChainInput = 0);

	// Whether a channel's sends can go to an object: isSendDestination or isSideChainDestination.
	bool isRouteDestination(const Project& project, ObjectId destination, uint32_t sideChainInput = 0);

	// The channel whose audio something routed to an object reaches: a slot's own channel, and any other object itself.
	ObjectId routedObject(const Project& project, ObjectId destination);

	// The format of what a channel plays into, which decides its panner (pannerFor): its output, or without one its
	// first active direct routing destination; None for a channel that plays into nothing.
	ChannelFormat destinationFormat(const Project& project, const Channel& channel);

	// Whether an object can be an output or direct routing destination: an output bus, or what sends can go to
	// (isRouteDestination).
	bool isOutputDestination(const Project& project, ObjectId output, uint32_t sideChainInput = 0);

	// Direct routing's active slots after a change: the first slot is active when none is, and unless summing only the
	// first active slot plays.
	void normalizeDirectRouting(DirectRouting& routing);
	// Switches a direct routing slot (0 to 7) on or off as channel.set does: without Summing Mode, on switches to it.
	// False, changing nothing, for one to switch on that has no destination.
	bool switchDirectRoute(Channel& channel, size_t slot, bool on);

	// A later direct routing slot that has the same destination as an earlier slot of its channel (#108): both slot
	// numbers (1 to 8) and the destination, none when every slot's destination is distinct or 0. Slot 1 is the output.
	// Two side-chain inputs of a plugin are two destinations.
	struct DirectRoutingRepeat
	{
		size_t slot = 0;
		size_t first = 0;
		ObjectId destination = 0;
	};
	std::optional<DirectRoutingRepeat> directRoutingRepeat(const Channel& channel);

	// Clears the output, the direct routes and the sends' destinations of an audio channel that go to an object that is
	// gone, which is asked with their side-chain inputs. Returns whether there were any.
	bool dropDestinations(Channel& channel, const std::function<bool(ObjectId, uint32_t)>& gone);

	// Whether audio from a source can be an audio track's input (reference manual pp. 472-473): an input bus, an
	// output bus, or a group, effect or folder channel, so that the track records what it plays. Whether that audio
	// would come back to the track is routingLoops's.
	bool isInputSource(const Project& project, ObjectId source);

	// The channel's inputChannel if it can take it: it is mono and its input is an input bus that has that channel.
	std::optional<int> singleInputChannel(const Project& project, const Channel& channel);

	// The MIDI insert (number 0 to 3) or send (4 to 7) slot of a channel, as AutomationTarget::number counts them.
	inline const midi::EffectSlot& midiEffectSlot(const Channel& channel, uint8_t number)
	{
		const midi::EffectRack& rack = number < midi::g_effectSlots ? channel.midiInserts : channel.midiSends;
		return rack.slots[number % midi::g_effectSlots];
	}

	// Whether MIDI events a channel sends to another one would come back to it, as events or as the audio they make:
	// whether channel is to, or is reached from it through the edges routingLoops follows. Audio that reaches only an
	// insert's side-chain input of the channel doesn't: its events leave it before the inserts. ignored: event edges
	// (from, to) to leave out of the walk, as ones the render snapshot already left out.
	bool midiEventLoops(const Project& project, ObjectId channel, ObjectId to,
		const std::set<std::pair<ObjectId, ObjectId>>& ignored = {});

	// Whether audio from a channel to another one, through an output, a send, a slot's split output, a side-chain
	// source or an input, would come back to it: whether channel is to or is reached from it through outputs, the
	// destinations of sends, on or off, the destinations of slots' split outputs, side-chain inputs, the inputs of the
	// audio tracks that record a channel or a bus, and the events a channel sends to an instrument: the outputs of its
	// MIDI sends (midi::EffectSlot::output) and of the drum sounds of the map its track uses (DrumSound::output naming
	// an instrument), and the layers of the layered instrument it is the source of. Routing never closes a loop, so the
	// processing graph has no feedback. changed: a channel as a command would leave it, which counts in place of the
	// one in the project, so that an input and an output the same command changes are checked together.
	bool routingLoops(const Project& project, ObjectId channel, ObjectId to, const Channel* changed = nullptr);

	// What audio from a channel reaches, and what reaches it: routingLoops(project, x, channel) and
	// routingLoops(project, channel, x) for each object x, found with one walk each instead of one per object. A page
	// of a channel's destinations has many of them, which one walk each answers (#194).
	struct RoutingReach
	{
		// The objects whose audio the channel's reaches: routingLoops(project, x, channel) for each.
		std::set<ObjectId> downstream;
		// And those whose audio reaches the channel's: routingLoops(project, channel, x) for each.
		std::set<ObjectId> upstream;
	};
	RoutingReach routingReach(const Project& project, ObjectId channel);

	// Whether a slot's split output is routed to a channel (#638): any slot's splitLeft or splitRight is it.
	bool isSplitDestination(const Project& project, ObjectId channel);

	// Equality compares every member; the undo history uses it to find what a command changed.
	inline bool operator==(const ProjectSetup& a, const ProjectSetup& b)
	{
		return std::tie(a.recordFileType, a.recordBitDepth, a.frameRate, a.startTime, a.length, a.barOffset,
				   a.timeFormat, a.hmtType, a.hmtDepth) ==
			std::tie(b.recordFileType, b.recordBitDepth, b.frameRate, b.startTime, b.length, b.barOffset, b.timeFormat,
				b.hmtType, b.hmtDepth);
	}

	inline bool operator==(const Bus& a, const Bus& b)
	{
		return std::tie(a.id, a.name, a.direction, a.format, a.ports, a.parent, a.parentChannels, a.mainMix, a.volume,
				   a.sections, a.directRouting, a.writeAutomation, a.slots, a.preFaderSlots, a.stripSideChain) ==
			std::tie(b.id, b.name, b.direction, b.format, b.ports, b.parent, b.parentChannels, b.mainMix, b.volume,
				b.sections, b.directRouting, b.writeAutomation, b.slots, b.preFaderSlots, b.stripSideChain);
	}

	inline bool operator==(const Channel& a, const Channel& b)
	{
		const bool sameInstrumentState = a.instrumentState == b.instrumentState ||
			(a.instrumentState && b.instrumentState && *a.instrumentState == *b.instrumentState);
		const bool sameOtherState = a.otherInstrumentState == b.otherInstrumentState ||
			(a.otherInstrumentState && b.otherInstrumentState && *a.otherInstrumentState == *b.otherInstrumentState);
		return sameInstrumentState && sameOtherState &&
			std::tie(a.id, a.track, a.format, a.input, a.output, a.instrument, a.volume, a.pan, a.panner, a.panLeft,
				a.panRight, a.panBypass, a.decoderSideChain, a.inputChannel, a.midiVolume, a.midiPan, a.program, a.bank,
				a.midiChannel, a.device, a.midiPort, a.modifiers, a.midiInserts, a.midiSends, a.inputTransformer,
				a.noteExpression, a.instrumentParameters, a.sample, a.settingsB, a.otherParameters, a.pads, a.monitor,
				a.recordEnable, a.midiInput, a.latencyCompensation, a.delay, a.mute, a.solo, a.soloDefeat, a.listen,
				a.slots, a.preFaderSlots, a.notes, a.sections, a.sends, a.cueSends, a.cueSendsBypass, a.directRouting,
				a.instrumentActive, a.instrumentBypass, a.instrumentSideChain, a.instrumentSideChainEnabled,
				a.stripSideChain, a.instrumentOutput) ==
			std::tie(b.id, b.track, b.format, b.input, b.output, b.instrument, b.volume, b.pan, b.panner, b.panLeft,
				b.panRight, b.panBypass, b.decoderSideChain, b.inputChannel, b.midiVolume, b.midiPan, b.program, b.bank,
				b.midiChannel, b.device, b.midiPort, b.modifiers, b.midiInserts, b.midiSends, b.inputTransformer,
				b.noteExpression, b.instrumentParameters, b.sample, b.settingsB, b.otherParameters, b.pads, b.monitor,
				b.recordEnable, b.midiInput, b.latencyCompensation, b.delay, b.mute, b.solo, b.soloDefeat, b.listen,
				b.slots, b.preFaderSlots, b.notes, b.sections, b.sends, b.cueSends, b.cueSendsBypass, b.directRouting,
				b.instrumentActive, b.instrumentBypass, b.instrumentSideChain, b.instrumentSideChainEnabled,
				b.stripSideChain, b.instrumentOutput);
	}

	inline bool operator==(const Slot& a, const Slot& b)
	{
		const bool sameState = a.state == b.state || (a.state && b.state && *a.state == *b.state);
		const bool sameOtherState =
			a.otherState == b.otherState || (a.otherState && b.otherState && *a.otherState == *b.otherState);
		return sameState && sameOtherState &&
			std::tie(a.id, a.channel, a.plugin, a.name, a.bypass, a.active, a.parameters, a.splitLeft, a.splitRight,
				a.sideChain, a.sideChainEnabled, a.settingsB, a.otherParameters, a.otherValues) ==
			std::tie(b.id, b.channel, b.plugin, b.name, b.bypass, b.active, b.parameters, b.splitLeft, b.splitRight,
				b.sideChain, b.sideChainEnabled, b.settingsB, b.otherParameters, b.otherValues);
	}

	inline bool operator==(const MediaFile& a, const MediaFile& b)
	{
		return std::tie(a.id, a.path, a.sampleRate, a.channels, a.length) ==
			std::tie(b.id, b.path, b.sampleRate, b.channels, b.length);
	}

	inline bool operator==(const FadePoint& a, const FadePoint& b)
	{
		return std::tie(a.position, a.gain) == std::tie(b.position, b.gain);
	}

	inline bool operator==(const Fade& a, const Fade& b)
	{
		return std::tie(a.length, a.shape, a.points, a.interpolation) ==
			std::tie(b.length, b.shape, b.points, b.interpolation);
	}

	inline bool operator==(const Crossfade& a, const Crossfade& b)
	{
		return std::tie(a.from, a.mode, a.shape, a.outShape, a.length, a.outLength, a.points, a.interpolation,
				   a.outPoints, a.outInterpolation, a.splicePoint, a.outSplicePoint) ==
			std::tie(b.from, b.mode, b.shape, b.outShape, b.length, b.outLength, b.points, b.interpolation, b.outPoints,
				b.outInterpolation, b.splicePoint, b.outSplicePoint);
	}

	inline bool operator==(const AutoFades& a, const AutoFades& b)
	{
		return std::tie(a.fadeIn, a.fadeOut, a.crossfades, a.length, a.fadeInShape, a.fadeOutShape, a.crossfadeMode,
				   a.crossfadeShape) ==
			std::tie(b.fadeIn, b.fadeOut, b.crossfades, b.length, b.fadeInShape, b.fadeOutShape, b.crossfadeMode,
				b.crossfadeShape);
	}

	inline bool operator==(const ClipRegion& a, const ClipRegion& b)
	{
		return std::tie(a.id, a.name, a.start, a.end) == std::tie(b.id, b.name, b.start, b.end);
	}

	inline bool operator==(const Hitpoint& a, const Hitpoint& b)
	{
		return std::tie(a.position, a.peak, a.intensity, a.locked, a.disabled) ==
			std::tie(b.position, b.peak, b.intensity, b.locked, b.disabled);
	}

	inline bool operator==(const HitpointFilter& a, const HitpointFilter& b)
	{
		return std::tie(a.threshold, a.intensity, a.minimumLength, a.beats, a.beatsTolerance) ==
			std::tie(b.threshold, b.intensity, b.minimumLength, b.beats, b.beatsTolerance);
	}

	inline bool operator==(const BeatEdit& a, const BeatEdit& b)
	{
		return a.beat == b.beat && a.frame == b.frame;
	}

	inline bool operator==(const WarpMarker& a, const WarpMarker& b)
	{
		return a.position == b.position && a.target == b.target;
	}

	inline bool operator==(const WarpQuantizeOrigin& a, const WarpQuantizeOrigin& b)
	{
		return a.original == b.original && a.quantized == b.quantized;
	}

	inline bool operator==(const ClipWarp& a, const ClipWarp& b)
	{
		return std::tie(a.musical, a.tempo, a.beatsPerBar, a.gridStart, a.beats, a.markers, a.stretch, a.preset,
				   a.window, a.smear, a.formantShift, a.quantizeOrigin, a.created) ==
			std::tie(b.musical, b.tempo, b.beatsPerBar, b.gridStart, b.beats, b.markers, b.stretch, b.preset, b.window,
				b.smear, b.formantShift, b.quantizeOrigin, b.created);
	}

	inline bool operator==(const OfflinePosition& a, const OfflinePosition& b)
	{
		return std::tie(a.frame, a.silence, a.offset) == std::tie(b.frame, b.silence, b.offset);
	}

	inline bool operator==(const OfflineProcess& a, const OfflineProcess& b)
	{
		return std::tie(a.id, a.type, a.bypass, a.start, a.end, a.settings) ==
			std::tie(b.id, b.type, b.bypass, b.start, b.end, b.settings);
	}

	inline bool operator==(const ClipPitchSegment& a, const ClipPitchSegment& b)
	{
		return std::tie(a.start, a.end, a.pitch, a.curve, a.shift, a.straighten, a.tiltStart, a.tiltEnd, a.anchor,
				   a.straightenFrom, a.straightenTo, a.formant, a.volume, a.muted) ==
			std::tie(b.start, b.end, b.pitch, b.curve, b.shift, b.straighten, b.tiltStart, b.tiltEnd, b.anchor,
				b.straightenFrom, b.straightenTo, b.formant, b.volume, b.muted);
	}

	inline bool operator==(const Clip& a, const Clip& b)
	{
		return std::tie(a.id, a.name, a.media, a.fadeIn, a.fadeOut, a.folder, a.snapPoint, a.regions, a.hitpoints,
				   a.hitpointFilter, a.warp, a.sourceMedia, a.processes, a.trash, a.fadedIn, a.fadedOut,
				   a.pitchSegments, a.pitchBypass) ==
			std::tie(b.id, b.name, b.media, b.fadeIn, b.fadeOut, b.folder, b.snapPoint, b.regions, b.hitpoints,
				b.hitpointFilter, b.warp, b.sourceMedia, b.processes, b.trash, b.fadedIn, b.fadedOut, b.pitchSegments,
				b.pitchBypass);
	}

	inline bool operator==(const PoolFolder& a, const PoolFolder& b)
	{
		return std::tie(a.id, a.name, a.parent) == std::tie(b.id, b.name, b.parent);
	}

	inline bool operator==(const VolumePoint& a, const VolumePoint& b)
	{
		return std::tie(a.position, a.volume, a.curve) == std::tie(b.position, b.volume, b.curve);
	}

	inline bool operator==(const EventTiming& a, const EventTiming& b)
	{
		return std::tie(a.position, a.offset, a.length, a.crossfade) ==
			std::tie(b.position, b.offset, b.length, b.crossfade);
	}

	inline bool operator==(const EventQuantizeOrigin& a, const EventQuantizeOrigin& b)
	{
		return a.original == b.original && a.quantized == b.quantized;
	}

	inline bool operator==(const SliceOrigin& a, const SliceOrigin& b)
	{
		return a.timing == b.timing && a.snapPoint == b.snapPoint && a.fadeOut == b.fadeOut;
	}

	inline bool operator==(const AudioEvent& a, const AudioEvent& b)
	{
		return std::tie(a.id, a.track, a.position, a.clip, a.name, a.offset, a.length, a.volume, a.mute, a.lock,
				   a.invertPhase, a.fadeIn, a.fadeOut, a.crossfade, a.snapPoint, a.color, a.part, a.lane, a.volumeCurve,
				   a.front, a.rank, a.quantizeOrigin, a.sliceOrigin, a.slicedFrom, a.rootKey, a.independent,
				   a.transpose, a.group) ==
			std::tie(b.id, b.track, b.position, b.clip, b.name, b.offset, b.length, b.volume, b.mute, b.lock,
				b.invertPhase, b.fadeIn, b.fadeOut, b.crossfade, b.snapPoint, b.color, b.part, b.lane, b.volumeCurve,
				b.front, b.rank, b.quantizeOrigin, b.sliceOrigin, b.slicedFrom, b.rootKey, b.independent, b.transpose,
				b.group);
	}

	inline bool operator==(const AudioPart& a, const AudioPart& b)
	{
		return std::tie(
				   a.id, a.track, a.name, a.position, a.length, a.mute, a.lock, a.color, a.lane, a.shared, a.group) ==
			std::tie(b.id, b.track, b.name, b.position, b.length, b.mute, b.lock, b.color, b.lane, b.shared, b.group);
	}

	inline bool operator==(const NoteTiming& a, const NoteTiming& b)
	{
		return std::tie(a.position, a.length, a.velocity) == std::tie(b.position, b.length, b.velocity);
	}

	inline bool operator==(const QuantizeOrigin& a, const QuantizeOrigin& b)
	{
		return a.original == b.original && a.quantized == b.quantized;
	}

	inline bool operator==(const NoteLyric& a, const NoteLyric& b)
	{
		return std::tie(a.text, a.hyphen, a.extender, a.language, a.phonemes) ==
			std::tie(b.text, b.hyphen, b.extender, b.language, b.phonemes);
	}

	inline bool operator==(const Note& a, const Note& b)
	{
		return std::tie(a.id, a.position, a.length, a.pitch, a.velocity, a.channel, a.releaseVelocity, a.origin,
				   a.probability, a.velocityVariance, a.voice, a.mute, a.articulations, a.mutedArticulations,
				   a.expressions, a.releaseLength, a.lyric) ==
			std::tie(b.id, b.position, b.length, b.pitch, b.velocity, b.channel, b.releaseVelocity, b.origin,
				b.probability, b.velocityVariance, b.voice, b.mute, b.articulations, b.mutedArticulations,
				b.expressions, b.releaseLength, b.lyric);
	}

	inline bool operator==(const Controller& a, const Controller& b)
	{
		return std::tie(a.id, a.position, a.type, a.number, a.value, a.channel, a.data, a.articulation, a.muted,
				   a.curve, a.bend, a.quantizeOrigin) ==
			std::tie(b.id, b.position, b.type, b.number, b.value, b.channel, b.data, b.articulation, b.muted, b.curve,
				b.bend, b.quantizeOrigin);
	}

	// A MIDI part's own properties, without its notes and controllers.
	inline bool sameProperties(const MidiPart& a, const MidiPart& b)
	{
		return std::tie(a.id, a.track, a.name, a.position, a.length, a.mute, a.lock, a.shared, a.color, a.lane,
				   a.transpose, a.velocity, a.rootKey, a.independent, a.pattern, a.patternOffset, a.fromHitpoints,
				   a.fromPitchSegments, a.group) ==
			std::tie(b.id, b.track, b.name, b.position, b.length, b.mute, b.lock, b.shared, b.color, b.lane,
				b.transpose, b.velocity, b.rootKey, b.independent, b.pattern, b.patternOffset, b.fromHitpoints,
				b.fromPitchSegments, b.group);
	}

	// Whether two MIDI parts hold the same notes and controllers, hidden ones too, as shared copies do.
	inline bool sameContents(const MidiPart& a, const MidiPart& b)
	{
		return a.notes == b.notes && a.controllers == b.controllers && a.hiddenNotes == b.hiddenNotes &&
			a.hiddenControllers == b.hiddenControllers;
	}

	// Gives a MIDI part the notes and controllers of another one, hidden ones too, with their ids.
	inline void copyContents(const MidiPart& from, MidiPart& to)
	{
		to.notes = from.notes;
		to.controllers = from.controllers;
		to.hiddenNotes = from.hiddenNotes;
		to.hiddenControllers = from.hiddenControllers;
	}

	inline bool operator==(const ProjectColor& a, const ProjectColor& b)
	{
		return std::tie(a.name, a.color) == std::tie(b.name, b.color);
	}

	inline bool operator==(const Marker& a, const Marker& b)
	{
		return std::tie(a.id, a.track, a.type, a.number, a.position, a.end, a.name, a.color) ==
			std::tie(b.id, b.track, b.type, b.number, b.position, b.end, b.name, b.color);
	}

	inline bool operator==(const ArrangerEvent& a, const ArrangerEvent& b)
	{
		return std::tie(a.id, a.name, a.position, a.end) == std::tie(b.id, b.name, b.position, b.end);
	}

	inline bool operator==(const ArrangerStep& a, const ArrangerStep& b)
	{
		return std::tie(a.event, a.repeats, a.mode) == std::tie(b.event, b.repeats, b.mode);
	}

	inline bool operator==(const ArrangerChain& a, const ArrangerChain& b)
	{
		return std::tie(a.id, a.name, a.steps) == std::tie(b.id, b.name, b.steps);
	}

	inline bool operator==(const Arranger& a, const Arranger& b)
	{
		return std::tie(a.events, a.chains) == std::tie(b.events, b.chains);
	}

	inline bool operator==(const TransposeEvent& a, const TransposeEvent& b)
	{
		return std::tie(a.id, a.position, a.value) == std::tie(b.id, b.position, b.value);
	}

	inline bool operator==(const TransposeTrack& a, const TransposeTrack& b)
	{
		return std::tie(a.events, a.mute, a.keepInOctave, a.lock) == std::tie(b.events, b.mute, b.keepInOctave, b.lock);
	}

	inline bool operator==(const ChordEvent& a, const ChordEvent& b)
	{
		return std::tie(a.id, a.position, a.text, a.audioEvent, a.detected, a.voicing) ==
			std::tie(b.id, b.position, b.text, b.audioEvent, b.detected, b.voicing);
	}

	inline bool operator==(const ChordSource& a, const ChordSource& b)
	{
		return std::tie(a.position, a.chord, a.voicing) == std::tie(b.position, b.chord, b.voicing);
	}

	inline bool operator==(const ChordFollow& a, const ChordFollow& b)
	{
		return std::tie(a.mode, a.source, a.voicings, a.voice, a.master, a.liveInput) ==
			std::tie(b.mode, b.source, b.voicings, b.voice, b.master, b.liveInput);
	}

	inline bool operator==(const ChordVoicing& a, const ChordVoicing& b)
	{
		return std::tie(
				   a.library, a.style, a.addRoot, a.duplicateRoot, a.fattenUp, a.lowestRoot, a.lowest, a.highest) ==
			std::tie(b.library, b.style, b.addRoot, b.duplicateRoot, b.fattenUp, b.lowestRoot, b.lowest, b.highest);
	}

	inline bool operator==(const ChordTrack& a, const ChordTrack& b)
	{
		return std::tie(a.events, a.scales, a.octaveOffset, a.adaptiveVoicings, a.automaticScales, a.follow, a.voicing,
				   a.shiftChords, a.mute, a.showScales, a.recordEnable, a.audition, a.acousticFeedback,
				   a.resolveDisplayConflicts) ==
			std::tie(b.events, b.scales, b.octaveOffset, b.adaptiveVoicings, b.automaticScales, b.follow, b.voicing,
				b.shiftChords, b.mute, b.showScales, b.recordEnable, b.audition, b.acousticFeedback,
				b.resolveDisplayConflicts);
	}

	inline bool operator==(const ChordPad& a, const ChordPad& b)
	{
		return std::tie(a.chord, a.voicings, a.adaptive, a.locked) ==
			std::tie(b.chord, b.voicings, b.adaptive, b.locked);
	}

	inline bool operator==(const PadPatternNote& a, const PadPatternNote& b)
	{
		return std::tie(a.position, a.length, a.voice, a.velocity) ==
			std::tie(b.position, b.length, b.voice, b.velocity);
	}

	inline bool operator==(const PadPattern& a, const PadPattern& b)
	{
		return std::tie(a.name, a.length, a.voices, a.notes) == std::tie(b.name, b.length, b.voices, b.notes);
	}

	inline bool operator==(const ChordPlayer& a, const ChordPlayer& b)
	{
		return std::tie(a.name, a.library, a.style, a.octaveOffset, a.track, a.muted) ==
			std::tie(b.name, b.library, b.style, b.octaveOffset, b.track, b.muted);
	}

	inline bool operator==(const ChordPads& a, const ChordPads& b)
	{
		return std::tie(a.pads, a.rootKey, a.reference, a.players, a.player, a.velocity, a.remote, a.remoteStart,
				   a.remoteEnd, a.preset, a.scale, a.stepInput, a.moveInsert, a.stepPosition, a.outputMode, a.latch,
				   a.overlaps, a.filterNotes, a.modifiers, a.modifierKeys, a.remotePort, a.snapPlayback, a.mode,
				   a.pattern, a.velocityFromKeyboard, a.flats, a.sectionKeys, a.subsectionKeys, a.subsectionSections,
				   a.subsectionOffsets, a.sectionPlay, a.latchPads, a.spread, a.mutedSections, a.playerKeys,
				   a.controlSources, a.controlNumbers) ==
			std::tie(b.pads, b.rootKey, b.reference, b.players, b.player, b.velocity, b.remote, b.remoteStart,
				b.remoteEnd, b.preset, b.scale, b.stepInput, b.moveInsert, b.stepPosition, b.outputMode, b.latch,
				b.overlaps, b.filterNotes, b.modifiers, b.modifierKeys, b.remotePort, b.snapPlayback, b.mode, b.pattern,
				b.velocityFromKeyboard, b.flats, b.sectionKeys, b.subsectionKeys, b.subsectionSections,
				b.subsectionOffsets, b.sectionPlay, b.latchPads, b.spread, b.mutedSections, b.playerKeys,
				b.controlSources, b.controlNumbers);
	}

	inline bool operator==(const AutomationPoint& a, const AutomationPoint& b)
	{
		return std::tie(a.id, a.position, a.value, a.shape, a.curve, a.terminator) ==
			std::tie(b.id, b.position, b.value, b.shape, b.curve, b.terminator);
	}

	// An automation lane's own properties, without its points.
	inline bool sameProperties(const AutomationLane& a, const AutomationLane& b)
	{
		return std::tie(a.id, a.track, a.target, a.read, a.write, a.suspendRead, a.suspendWrite) ==
			std::tie(b.id, b.track, b.target, b.read, b.write, b.suspendRead, b.suspendWrite);
	}

	inline bool operator==(const Track& a, const Track& b)
	{
		return std::tie(a.id, a.type, a.name, a.color, a.timeBase, a.parent, a.channel, a.children, a.groupEditing,
				   a.autoFades, a.timeFormat, a.enabled, a.picture, a.timeOffset, a.timeOffsetOn, a.frozen, a.drumMap,
				   a.articulationMap, a.nameList, a.pitchbendGrid, a.versions, a.activeVersion, a.lock,
				   a.showClickPatterns, a.quickControls, a.quickControlTracks, a.patternEvents, a.writeAutomation,
				   a.trimAutomation, a.mute, a.solo, a.dynamicsMapping, a.extension, a.soloLanes, a.laneOrder,
				   a.recordFolder) ==
			std::tie(b.id, b.type, b.name, b.color, b.timeBase, b.parent, b.channel, b.children, b.groupEditing,
				b.autoFades, b.timeFormat, b.enabled, b.picture, b.timeOffset, b.timeOffsetOn, b.frozen, b.drumMap,
				b.articulationMap, b.nameList, b.pitchbendGrid, b.versions, b.activeVersion, b.lock,
				b.showClickPatterns, b.quickControls, b.quickControlTracks, b.patternEvents, b.writeAutomation,
				b.trimAutomation, b.mute, b.solo, b.dynamicsMapping, b.extension, b.soloLanes, b.laneOrder,
				b.recordFolder);
	}
	// Where an audio event plays, in the project's samples (fadeedits.cpp).
	struct EventSpan
	{
		time::Samples start = 0;
		time::Samples end = 0;
		double ratio = 1.0; // project samples per clip frame
	};

	EventSpan eventSpan(const Project& project, const AudioEvent& event);

	// The sample frames an event's fades may take together: its length, or on a warped event the frames at the
	// clip's sample rate that it plays for, which is where its own fades play (playback.cpp, warpEvent).
	time::Samples fadeRoom(const Project& project, const AudioEvent& event);

	// How many project samples after an audio event's start the clip frames frames after its offset play, and the
	// other way round: through the clip's warp when it plays warped (warp.h), else at the ratio of the sample rates.
	double eventSamples(const Project& project, const AudioEvent& event, double frames);
	double eventFrames(const Project& project, const AudioEvent& event, double samples);

	// Whether an event's crossfade plays: the event it comes from is on the same track, neither is muted, and this
	// one starts inside it and ends after it. Otherwise the crossfade rests, and both play their own fades at those
	// ends. Playback (through the render snapshot) and the DAWproject export decide by this.
	bool crossfadeApplies(const Project& project, const AudioEvent& to);
}
