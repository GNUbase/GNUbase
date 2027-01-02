// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/processors/builtin.h"

#include "engine/dsp/dsp.h"
#include "engine/engine.h"
#include "engine/midi/drummaps.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/processors/ambisonics.h"
#include "engine/processors/drummachine.h"
#include "engine/processors/effects.h"
#include "engine/processors/filters.h"
#include "engine/processors/gainpan.h"
#include "engine/processors/generators.h"
#include "engine/processors/midieffects.h"
#include "engine/processors/modulation.h"
#include "engine/processors/multieffect.h"
#include "engine/processors/sampler.h"
#include "engine/processors/testsynth.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace gnubase::engine::processors
{
	namespace
	{
		struct Builtin
		{
			BuiltinInfo info;
			std::function<std::shared_ptr<graph::Processor>()> create;
		};

		ParameterInfo number(
			uint32_t id, std::string name, double minimum, double maximum, double defaultValue, std::string unit = {})
		{
			return {id, std::move(name), minimum, maximum, defaultValue, std::move(unit), false, 0, {}};
		}

		ParameterInfo whole(
			uint32_t id, std::string name, double minimum, double maximum, double defaultValue, std::string unit = {})
		{
			return {id, std::move(name), minimum, maximum, defaultValue, std::move(unit), true, 0, {}};
		}

		ParameterInfo choice(uint32_t id, std::string name, std::vector<std::string> options, double defaultValue)
		{
			const auto maximum = static_cast<double>(options.size() - 1);
			return {id, std::move(name), 0.0, maximum, defaultValue, {}, true,
				static_cast<uint32_t>(options.size() - 1), std::move(options)};
		}

		ParameterInfo onOff(uint32_t id, std::string name, bool on)
		{
			return choice(id, std::move(name), {"Off", "On"}, on ? 1.0 : 0.0);
		}

		std::vector<ParameterInfo> equalizerParameters()
		{
			using dsp::Equalizer;
			std::vector<ParameterInfo> parameters = {number(Equalizer::Output, "Output", -24.0, 24.0, 0.0, "dB")};
			for (int band = 0; band < Equalizer::g_bands; ++band)
			{
				const Equalizer::BandSettings settings = Equalizer::defaultBand(band);
				const std::string prefix = "Band " + std::to_string(band + 1) + " ";
				parameters.push_back(onOff(Equalizer::parameter(band, Equalizer::On), prefix + "on", settings.on));
				parameters.push_back(choice(Equalizer::parameter(band, Equalizer::Type), prefix + "type",
					{"Bell", "Low shelf", "High shelf", "Low cut", "High cut"}, static_cast<double>(settings.type)));
				parameters.push_back(number(Equalizer::parameter(band, Equalizer::Frequency), prefix + "frequency",
					20.0, 20000.0, settings.frequency, "Hz"));
				parameters.push_back(number(
					Equalizer::parameter(band, Equalizer::Gain), prefix + "gain", -24.0, 24.0, settings.gain, "dB"));
				parameters.push_back(
					number(Equalizer::parameter(band, Equalizer::Q), prefix + "Q", 0.1, 12.0, settings.q));
				parameters.push_back(choice(Equalizer::parameter(band, Equalizer::Slope), prefix + "slope",
					{"6 dB/oct", "12 dB/oct", "24 dB/oct", "36 dB/oct", "48 dB/oct"},
					static_cast<double>(settings.slope)));
			}
			return parameters;
		}

		std::vector<std::string> noteNames()
		{
			std::vector<std::string> names;
			for (const dsp::Delay::NoteValue& note : dsp::Delay::noteValues())
				names.emplace_back(note.name);
			return names;
		}

		// The sampler's: the scalar parameters, then the multi-node envelopes' node parameters (pp. 722-727),
		// which have more ids than a block's events can hold, like the drum machine's pads'.
		std::vector<ParameterInfo> samplerParameters()
		{
			std::vector<ParameterInfo> parameters = {whole(Sampler::RootKey, "Root key", 0.0, 127.0, 60.0),
				whole(Sampler::KeyLow, "Key low", 0.0, 127.0, 0.0),
				whole(Sampler::KeyHigh, "Key high", 0.0, 127.0, 127.0),
				onOff(Sampler::FixedPitch, "Fixed pitch", false), whole(Sampler::Octave, "Octave", -5.0, 5.0, 0.0),
				whole(Sampler::Coarse, "Coarse", -12.0, 12.0, 0.0, "st"),
				number(Sampler::Fine, "Fine", -100.0, 100.0, 0.0, "ct"),
				whole(Sampler::PitchBendRange, "Pitchbend", 0.0, 24.0, 2.0, "st"),
				number(Sampler::Start, "Start", 0.0, 1.0, 0.0), number(Sampler::End, "End", 0.0, 1.0, 1.0),
				choice(Sampler::LoopMode, "Loop mode",
					{"No loop", "Continuous", "Alternate", "Once", "Until release", "Alternate until release"}, 0.0),
				number(Sampler::LoopStart, "Loop start", 0.0, 1.0, 0.0),
				number(Sampler::LoopEnd, "Loop end", 0.0, 1.0, 1.0), onOff(Sampler::Reverse, "Reverse", false),
				onOff(Sampler::OneShot, "One shot", false),
				choice(Sampler::PlaybackMode, "Playback mode", {"Normal", "Slice"}, 0.0),
				whole(Sampler::Slices, "Slices", 1.0, 128.0, 16.0), onOff(Sampler::Monophonic, "Monophonic", false),
				onOff(Sampler::Legato, "Legato", false), onOff(Sampler::FilterOn, "Filter", false),
				choice(Sampler::FilterType, "Filter type", {"Low pass", "High pass", "Band pass"}, 0.0),
				number(Sampler::Cutoff, "Cutoff", 20.0, 20000.0, 20000.0, "Hz"),
				number(Sampler::Resonance, "Resonance", 0.0, 100.0, 0.0, "%"),
				number(Sampler::Drive, "Drive", 0.0, 24.0, 0.0, "dB"),
				number(Sampler::KeyFollow, "Cutoff key follow", 0.0, 100.0, 0.0, "%"),
				number(Sampler::Volume, "Volume", -96.0, 12.0, 0.0, "dB"), number(Sampler::Pan, "Pan", -1.0, 1.0, 0.0),
				number(Sampler::Attack, "Attack", 0.0, 10000.0, 0.0, "ms"),
				number(Sampler::Decay, "Decay", 0.0, 10000.0, 0.0, "ms"),
				number(Sampler::Sustain, "Sustain", 0.0, 100.0, 100.0, "%"),
				number(Sampler::Release, "Release", 0.0, 10000.0, 10.0, "ms"),
				number(Sampler::Gain, "Sample gain", -48.0, 48.0, 0.0, "dB"),
				number(Sampler::Glide, "Glide", 0.0, 5000.0, 0.0, "ms"), onOff(Sampler::Fingered, "Fingered", false),
				number(Sampler::FadeIn, "Fade in", 0.0, 1.0, 0.0), number(Sampler::FadeOut, "Fade out", 0.0, 1.0, 0.0),
				number(Sampler::LoopCrossfade, "Loop crossfade", 0.0, 1.0, 0.0),
				number(Sampler::PitchEnvAmount, "Pitch envelope amount", -24.0, 24.0, 0.0, "st"),
				choice(Sampler::PitchEnvMode, "Pitch envelope mode", {"Sustain", "Loop", "One shot", "Shaper"}, 0.0),
				number(Sampler::PitchEnvVelocity, "Pitch envelope velocity", 0.0, 100.0, 100.0, "%"),
				number(Sampler::FilterEnvAmount, "Filter envelope amount", -24.0, 24.0, 0.0, "st"),
				choice(Sampler::FilterEnvMode, "Filter envelope mode", {"Sustain", "Loop", "One shot", "Shaper"}, 0.0),
				number(Sampler::FilterEnvVelocity, "Filter envelope velocity", 0.0, 100.0, 100.0, "%"),
				choice(Sampler::AmpEnvMode, "Amp envelope mode", {"Sustain", "Loop", "One shot", "Shaper"}, 0.0),
				number(Sampler::AmpEnvVelocity, "Amp envelope velocity", 0.0, 100.0, 0.0, "%"),
				choice(Sampler::PitchLfo, "Pitch LFO", {"None", "LFO 1", "LFO 2"}, 0.0),
				number(Sampler::PitchLfoDepth, "Pitch LFO depth", -24.0, 24.0, 0.0, "st"),
				choice(Sampler::FilterLfo, "Filter LFO", {"None", "LFO 1", "LFO 2"}, 0.0),
				number(Sampler::FilterLfoDepth, "Filter LFO depth", -24.0, 24.0, 0.0, "st"),
				choice(Sampler::VolumeLfo, "Volume LFO", {"None", "LFO 1", "LFO 2"}, 0.0),
				number(Sampler::VolumeLfoDepth, "Volume LFO depth", -24.0, 24.0, 0.0, "dB"),
				choice(Sampler::PanLfo, "Pan LFO", {"None", "LFO 1", "LFO 2"}, 0.0),
				number(Sampler::PanLfoDepth, "Pan LFO depth", -1.0, 1.0, 0.0)};
			for (int lfo = 0; lfo < 2; ++lfo)
			{
				const std::string prefix = "LFO " + std::to_string(lfo + 1) + " ";
				const auto id = [lfo](Sampler::LfoParameter parameter)
				{ return Sampler::lfoParameter(lfo, parameter); };
				parameters.push_back(choice(id(Sampler::LfoWaveform), prefix + "waveform",
					{"Sine", "Triangle", "Saw", "Pulse", "Ramp", "Log", "S&H 1", "S&H 2"}, 0.0));
				parameters.push_back(number(id(Sampler::LfoShape), prefix + "shape", 0.0, 1.0, 0.0));
				parameters.push_back(number(id(Sampler::LfoFrequency), prefix + "frequency", 0.01, 100.0, 1.0, "Hz"));
				parameters.push_back(choice(id(Sampler::LfoSync), prefix + "sync", {"Off", "Tempo + retrigger"}, 0.0));
				parameters.push_back(
					choice(id(Sampler::LfoNote), prefix + "note", noteNames(), dsp::Delay::g_defaultNote));
				parameters.push_back(number(id(Sampler::LfoPhase), prefix + "phase", 0.0, 1.0, 0.0));
				parameters.push_back(onOff(id(Sampler::LfoRandomPhase), prefix + "random phase", false));
				parameters.push_back(
					choice(id(Sampler::LfoRetrigger), prefix + "retrigger", {"Off", "First note", "Each note"}, 0.0));
				parameters.push_back(
					number(id(Sampler::LfoModWheel), prefix + "modulation wheel", 0.0, 100.0, 0.0, "%"));
			}
			parameters.push_back(
				choice(Sampler::Quality, "Quality", {"Standard", "High", "Best", "Extreme", "Vintage"}, 0.0));
			parameters.push_back(choice(Sampler::Turntable, "Turntable", {"33 rpm", "45 rpm", "78 rpm"}, 0.0));
			parameters.push_back(number(Sampler::SliceFadeIn, "Slice fade in", 0.0, 1000.0, 0.0, "ms"));
			parameters.push_back(number(Sampler::SliceFadeOut, "Slice fade out", 0.0, 1000.0, 0.0, "ms"));
			// The slicing modes (p. 720): equal parts, a grid at the sample's tempo, manual markers, or markers where
			// the transients are, alone or on the grid (sampler.slices finds them).
			parameters.push_back(choice(
				Sampler::SliceMode, "Slice mode", {"Equal", "Grid", "Manual", "Transient", "Transient + Grid"}, 0.0));
			parameters.push_back(choice(Sampler::Grid, "Grid", noteNames(), 4.0)); // 1/16
			parameters.push_back(number(Sampler::SampleTempo, "Sample tempo", 10.0, 300.0, 120.0, "BPM"));
			// Warp (p. 718): the sample plays time-stretched, following the project tempo or a manual speed.
			parameters.push_back(onOff(Sampler::Warp, "Warp", false));
			parameters.push_back(onOff(Sampler::WarpSync, "Sync", false));
			parameters.push_back(number(Sampler::WarpTempo, "Original tempo", 10.0, 300.0, 120.0, "BPM"));
			parameters.push_back(number(Sampler::WarpSpeed, "Speed", 12.5, 400.0, 100.0, "%"));
			parameters.push_back(choice(
				Sampler::WarpMode, "Warp mode", {"Music", "Solo", "Spectral", "Spectral HD", "Spectral Vocal"}, 2.0));
			parameters.push_back(number(Sampler::WarpFormant, "Formant", -24.0, 24.0, 0.0, "st"));
			parameters.push_back(number(Sampler::SliceThreshold, "Slice threshold", -60.0, 0.0, -40.0, "dB"));
			parameters.push_back(number(Sampler::SliceMinLength, "Slice min length", 20.0, 2000.0, 50.0, "ms"));
			parameters.push_back(number(Sampler::SliceGridCatch, "Slice grid catch", 0.0, 100.0, 25.0, "%"));
			const std::array<const char*, 3> envelopeNames = {"Pitch envelope", "Filter envelope", "Amp envelope"};
			for (int envelope = 0; envelope < 3; ++envelope)
			{
				const std::string prefix = std::string(envelopeNames[envelope]) + " ";
				const double defaultCount = envelope == AmpEnvelope ? 4.0 : 2.0;
				const double defaultSustain = envelope == AmpEnvelope ? 2.0 : 1.0;
				parameters.push_back(whole(envelopeNodeCount(envelope), prefix + "node count", 1.0,
					static_cast<double>(g_samplerEnvelopeNodes), defaultCount));
				parameters.push_back(whole(envelopeSustainNode(envelope), prefix + "sustain node", 0.0,
					static_cast<double>(g_samplerEnvelopeNodes - 1), defaultSustain));
				for (int node = 0; node < g_samplerEnvelopeNodes; ++node)
				{
					const std::string nodePrefix = prefix + "node " + std::to_string(node) + " ";
					parameters.push_back(
						number(envelopeNodeTime(envelope, node), nodePrefix + "time", 0.0, 100.0, 0.0, "s"));
					parameters.push_back(number(
						envelopeNodeLevel(envelope, node), nodePrefix + "level", 0.0, 1.0, node == 0 ? 0.0 : 1.0));
				}
			}
			// Trim Sample's shares of the file (p. 715), which sampler.trim sets.
			parameters.push_back(number(g_samplerTrimStart, "Trim start", 0.0, 1.0, 0.0));
			parameters.push_back(number(g_samplerTrimEnd, "Trim end", 0.0, 1.0, 1.0));
			// Manual slicing's markers (p. 720), which sampler.slices sets: their count, then each one's share.
			parameters.push_back(whole(g_samplerSliceMarkerCount, "Slice marker count", 0.0,
				static_cast<double>(g_samplerMaxSliceMarkers), 0.0));
			for (int marker = 0; marker < g_samplerMaxSliceMarkers; ++marker)
				parameters.push_back(
					number(samplerSliceMarker(marker), "Slice marker " + std::to_string(marker + 1), 0.0, 1.0, 0.0));
			return parameters;
		}

		// The drum machine's (#182): each pad's, then the global ones.
		std::vector<ParameterInfo> drumMachineParameters()
		{
			using Drum = DrumMachine;
			std::vector<ParameterInfo> parameters;
			for (int pad = 0; pad < g_drumPads; ++pad)
			{
				const std::string prefix = "Pad " + std::to_string(pad) + " ";
				const auto id = [pad](Drum::PadParameter parameter) { return Drum::padParameter(pad, parameter); };
				const std::vector<ParameterInfo> list = {
					choice(id(Drum::Instrument), prefix + "instrument",
						{"Off", "Sample", "Kick", "Snare", "Hi-hat", "Tom", "Clap", "Cymbal", "Cowbell"}, 0.0),
					number(id(Drum::Level), prefix + "level", -96.0, 12.0, 0.0, "dB"),
					number(id(Drum::Pan), prefix + "pan", -1.0, 1.0, 0.0),
					onOff(id(Drum::Mute), prefix + "mute", false), onOff(id(Drum::Solo), prefix + "solo", false),
					number(id(Drum::Tune), prefix + "tune", -24.0, 24.0, 0.0, "st"),
					number(id(Drum::Tone), prefix + "tone", 0.0, 100.0, 50.0, "%"),
					number(id(Drum::Noise), prefix + "noise", 0.0, 100.0, 50.0, "%"),
					number(id(Drum::Hold), prefix + "hold", 0.0, 10000.0, 0.0, "ms"),
					number(id(Drum::Decay), prefix + "decay", 1.0, 10000.0, 300.0, "ms"),
					number(id(Drum::VelocityToLevel), prefix + "velocity to level", 0.0, 100.0, 100.0, "%"),
					onOff(id(Drum::OneShot), prefix + "one shot", true), onOff(id(Drum::Gate), prefix + "gate", false),
					number(id(Drum::Start), prefix + "start", 0.0, 1.0, 0.0),
					number(id(Drum::End), prefix + "end", 0.0, 1.0, 1.0),
					onOff(id(Drum::Reverse), prefix + "reverse", false),
					whole(id(Drum::ExclusiveGroup), prefix + "exclusive group", 0.0, 32.0, 0.0),
					number(id(Drum::DelaySend), prefix + "delay send", 0.0, 100.0, 0.0, "%"),
					number(id(Drum::ReverbSend), prefix + "reverb send", 0.0, 100.0, 0.0, "%")};
				parameters.insert(parameters.end(), list.begin(), list.end());
			}
			const std::vector<ParameterInfo> global = {number(Drum::MasterLevel, "Level", -96.0, 12.0, 0.0, "dB"),
				onOff(Drum::BypassEffects, "Bypass all effects", false), onOff(Drum::DelayOn, "Delay", true),
				number(Drum::DelayTime, "Delay time", 1.0, 5000.0, 375.0, "ms"),
				onOff(Drum::DelaySync, "Delay sync", false),
				choice(Drum::DelayNote, "Delay note", noteNames(), dsp::Delay::g_defaultNote),
				number(Drum::DelayFeedback, "Delay feedback", 0.0, 100.0, 30.0, "%"),
				onOff(Drum::DelayPingPong, "Delay ping-pong", false),
				number(Drum::DelayToReverb, "Delay to reverb", 0.0, 100.0, 0.0, "%"),
				number(Drum::DelayLevel, "Delay level", -96.0, 12.0, 0.0, "dB"), onOff(Drum::ReverbOn, "Reverb", true),
				number(Drum::ReverbPredelay, "Reverb predelay", 0.0, 200.0, 10.0, "ms"),
				number(Drum::ReverbSize, "Reverb room size", 0.0, 100.0, 50.0, "%"),
				number(Drum::ReverbTime, "Reverb time", 0.1, 20.0, 1.5, "s"),
				number(Drum::ReverbDamping, "Reverb damping", 0.0, 100.0, 50.0, "%"),
				number(Drum::ReverbLevel, "Reverb level", -96.0, 12.0, 0.0, "dB")};
			parameters.insert(parameters.end(), global.begin(), global.end());
			return parameters;
		}

		// The parameters of the sections both chains have (#1873), from the ids on: a compressor's, in the ranges of
		// the compressor's own, and the equalizer's low shelf, bell and high shelf.
		std::vector<ParameterInfo> chainCompressor(uint32_t id, const std::string& prefix, double threshold,
			double ratio, double attack, double release, double makeup)
		{
			return {number(id, prefix + "threshold", -60.0, 0.0, threshold, "dB"),
				number(id + 1, prefix + "ratio", 1.0, 20.0, ratio),
				number(id + 2, prefix + "attack", 0.1, 100.0, attack, "ms"),
				number(id + 3, prefix + "release", 10.0, 2000.0, release, "ms"),
				number(id + 4, prefix + "makeup", 0.0, 24.0, makeup, "dB")};
		}

		std::vector<ParameterInfo> chainEqualizer(uint32_t id)
		{
			return {number(id, "Low frequency", 20.0, 20000.0, 100.0, "Hz"),
				number(id + 1, "Low gain", -24.0, 24.0, 0.0, "dB"),
				number(id + 2, "Mid frequency", 20.0, 20000.0, 500.0, "Hz"),
				number(id + 3, "Mid gain", -24.0, 24.0, 0.0, "dB"), number(id + 4, "Mid Q", 0.1, 12.0, 1.0),
				number(id + 5, "High frequency", 20.0, 20000.0, 8000.0, "Hz"),
				number(id + 6, "High gain", -24.0, 24.0, 0.0, "dB")};
		}

		std::vector<ParameterInfo> joined(const std::vector<std::vector<ParameterInfo>>& lists)
		{
			std::vector<ParameterInfo> parameters;
			for (const std::vector<ParameterInfo>& list : lists)
				parameters.insert(parameters.end(), list.begin(), list.end());
			return parameters;
		}

		std::vector<ParameterInfo> drumChainParameters()
		{
			using Chain = dsp::DrumChain;
			return joined({{number(Chain::Mix, "Mix", 0.0, 100.0, 100.0, "%"),
							   number(Chain::Output, "Output", -24.0, 24.0, 0.0, "dB"),
							   onOff(Chain::TransientOn, "Transient shaper", true),
							   number(Chain::TransientAttack, "Transient attack", -100.0, 100.0, 0.0, "%"),
							   number(Chain::TransientSustain, "Transient sustain", -100.0, 100.0, 0.0, "%"),
							   onOff(Chain::CompressorOn, "Compressor", true)},
				chainCompressor(Chain::CompressorThreshold, "Compressor ", -18.0, 3.0, 15.0, 120.0, 0.0),
				{onOff(Chain::SaturationOn, "Saturation", true),
					number(Chain::SaturationDrive, "Saturation drive", 0.0, 24.0, 3.0, "dB"),
					onOff(Chain::EqOn, "Equalizer", true)},
				chainEqualizer(Chain::LowFrequency),
				{onOff(Chain::ParallelOn, "Parallel compressor", true),
					number(Chain::ParallelMix, "Parallel mix", 0.0, 100.0, 20.0, "%")},
				chainCompressor(Chain::ParallelThreshold, "Parallel ", -36.0, 10.0, 1.0, 80.0, 12.0)});
		}

		std::vector<ParameterInfo> voiceChainParameters()
		{
			using Chain = dsp::VoiceChain;
			return joined(
				{{number(Chain::Output, "Output", -24.0, 24.0, 0.0, "dB"), onOff(Chain::LowCutOn, "Low cut", true),
					 number(Chain::LowCutFrequency, "Low cut frequency", 20.0, 20000.0, 80.0, "Hz"),
					 onOff(Chain::DeEsserOn, "De-esser", true),
					 number(Chain::DeEsserFrequency, "De-esser frequency", 1000.0, 16000.0, 6000.0, "Hz"),
					 number(Chain::DeEsserThreshold, "De-esser threshold", -60.0, 0.0, -30.0, "dB"),
					 number(Chain::DeEsserRatio, "De-esser ratio", 1.0, 20.0, 4.0),
					 onOff(Chain::CompressorOn, "Compressor", true)},
					chainCompressor(Chain::CompressorThreshold, "Compressor ", -22.0, 3.0, 8.0, 120.0, 0.0),
					{onOff(Chain::EqOn, "Equalizer", true)}, chainEqualizer(Chain::LowFrequency),
					{onOff(Chain::SaturationOn, "Saturation", true),
						number(Chain::SaturationDrive, "Saturation drive", 0.0, 24.0, 2.0, "dB"),
						onOff(Chain::DelayOn, "Delay", true),
						number(Chain::DelayTime, "Delay time", 1.0, 1000.0, 120.0, "ms"),
						number(Chain::DelayFeedback, "Delay feedback", 0.0, 90.0, 15.0, "%"),
						number(Chain::DelayLevel, "Delay level", -60.0, 0.0, -24.0, "dB"),
						onOff(Chain::ReverbOn, "Reverb", true),
						number(Chain::ReverbDecay, "Reverb decay", 0.1, 5.0, 1.2, "s"),
						number(Chain::ReverbPredelay, "Reverb predelay", 0.0, 200.0, 20.0, "ms"),
						number(Chain::ReverbLevel, "Reverb level", -60.0, 0.0, -20.0, "dB")}});
		}

		template <typename T> std::function<std::shared_ptr<graph::Processor>()> make()
		{
			return [] { return std::make_shared<T>(); };
		}

		// Sorted by id; parameters are listed in the order of their ids.
		const std::vector<Builtin>& registry()
		{
			static const std::vector<Builtin> builtins = {
				{{"ambisonicsConverter", "Ambisonics Converter",
					 "Converts an Ambisonics channel between FuMa and AmbiX (reference manual p. 869). It takes "
					 "channels with 4, 9 or 16 audio channels for the first to third orders; the fourth order, "
					 "which has no FuMa channels, and other channel counts pass unchanged.",
					 false,
					 {choice(AmbisonicsConverter::Direction, "Direction", {"FuMa to AmbiX", "AmbiX to FuMa"}, 0.0)}},
					make<AmbisonicsConverter>()},
				{{"ambisonicsRotator", "Ambisonics Rotator",
					 "Turns the sound field of an Ambisonics channel as it is heard with the head turned by yaw (to "
					 "the right), pitch (up) and roll (to the right shoulder). It takes every channel with 4, 9, 16 "
					 "or 25 audio channels for Ambisonics, so it also turns quadro, LRCS, LRC+LFE, LRS+LFE, 5.0.4 "
					 "and 7.0.2; those with other numbers pass unchanged.",
					 false,
					 {number(AmbisonicsRotator::Yaw, "Yaw", -180.0, 180.0, 0.0, "°"),
						 number(AmbisonicsRotator::Pitch, "Pitch", -180.0, 180.0, 0.0, "°"),
						 number(AmbisonicsRotator::Roll, "Roll", -180.0, 180.0, 0.0, "°")}},
					make<AmbisonicsRotator>()},
				{{"autoFilter", "Auto filter",
					 "A resonant low-pass, band-pass or high-pass filter whose cutoff follows the envelope of its "
					 "input "
					 "or its side-chain signal (Auto), with Range, Attack, Release and a Gate, or a fixed Frequency in "
					 "Manual mode.",
					 false, filters::autoFilterParameters(), 1},
					make<filters::AutoFilterEffect>()},
				{{"autoPan", "Auto pan",
					 "Moves the sound between the left and right stereo channels with a sine, triangle, square or "
					 "random waveform, synced to the tempo; Link turns it into a volume chop. Its side-chain input "
					 "moves its Width by the envelope of its signal above the threshold.",
					 false, modulation::autoPanParameters(), 1},
					make<modulation::AutoPanEffect>()},
				{{"chopper", "Chopper",
					 "Chops the signal's level with a sine, triangle or square waveform, or alternating between the "
					 "channels unless Mono is on, synced to the tempo or at its own speed.",
					 false, modulation::chopperParameters()},
					make<modulation::ChopperEffect>()},
				{{"chorus", "Chorus",
					 "A single-stage chorus that doubles the signal with a slightly detuned, delayed copy, with a "
					 "sine or triangle sweep in Hz or synced to the tempo, stereo width and Lo/Hi filters. Its "
					 "side-chain input drives the sweep by the envelope of its signal above the threshold.",
					 false, modulation::chorusParameters(), 1},
					make<modulation::ChorusEffect>()},
				{{"compressor", "Compressor",
					 "A compressor with a soft knee, peak or RMS detection and makeup gain. Channels are linked. "
					 "Its side-chain input drives the detection when the side-chain is on.",
					 false,
					 {number(dsp::Compressor::Threshold, "Threshold", -60.0, 0.0, -20.0, "dB"),
						 number(dsp::Compressor::Ratio, "Ratio", 1.0, 20.0, 4.0),
						 number(dsp::Compressor::Knee, "Knee", 0.0, 24.0, 6.0, "dB"),
						 number(dsp::Compressor::Attack, "Attack", 0.1, 100.0, 10.0, "ms"),
						 number(dsp::Compressor::Release, "Release", 10.0, 2000.0, 100.0, "ms"),
						 number(dsp::Compressor::Makeup, "Makeup", 0.0, 24.0, 0.0, "dB"),
						 choice(dsp::Compressor::Detection, "Detection", {"Peak", "RMS"}, 0.0)},
					 1},
					make<Compressor>()},
				{{"delay", "Delay",
					 "A stereo delay with feedback, its time in ms or synced to the tempo, and ping-pong echoes. Its "
					 "side-chain input ducks the echoes while a signal arrives on it above the threshold.",
					 false,
					 {number(dsp::Delay::Time, "Time", 1.0, 5000.0, 500.0, "ms"),
						 onOff(dsp::Delay::Sync, "Sync", false),
						 choice(dsp::Delay::Note, "Note", noteNames(), dsp::Delay::g_defaultNote),
						 number(dsp::Delay::Feedback, "Feedback", 0.0, 100.0, 30.0, "%"),
						 number(dsp::Delay::Mix, "Mix", 0.0, 100.0, 30.0, "%"),
						 onOff(dsp::Delay::PingPong, "Ping-pong", false),
						 number(dsp::Delay::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB")},
					 1},
					make<Delay>()},
				{{"detunedVoices", "Detuned voices",
					 "Adds up to four detuned and delayed voices to the signal, each with its own relative detune and "
					 "delay, "
					 "spread across the stereo spectrum, with optional humanize modulation and a natural pitch read.",
					 false, modulation::detunedVoicesParameters()},
					make<modulation::DetunedVoicesEffect>()},
				{{"dither", "Dither",
					 "Reduces the word length to 8 to 24 bits with TPDF dither and optional noise shaping.", false,
					 {whole(dsp::Dither::Bits, "Bits", 8.0, 24.0, 16.0),
						 choice(
							 dsp::Dither::NoiseShaping, "Noise shaping", {"Off", "First order", "Second order"}, 0.0)}},
					make<Dither>()},
				{{"drumChain", "Drum chain",
					 "The usual processing for drums in one effect: a transient shaper, a compressor, saturation, an "
					 "equalizer and parallel compression, each with a switch, and a mix with the input. With presets.",
					 false, drumChainParameters()},
					make<DrumChain>()},
				{{"drumMachine", "Drum machine",
					 "The drum track's instrument: 128 pads, one per MIDI note, each playing a sample or a "
					 "percussion synth (kick, snare, hi-hat, tom, clap, cymbal, cowbell) with its own level, pan, "
					 "tuning, envelope and exclusive group, and sends to a global delay and reverb. Pad n's "
					 "parameters have the ids n * 32 and up; the global ones 4096 and up. The pads' samples come "
					 "from the track (drum.loadPad).",
					 true, drumMachineParameters()},
					make<DrumMachine>()},
				{{"dualFilter", "Dual filter",
					 "A two-way filter: a low-pass below Position zero and a high-pass above it, with the cutoff set "
					 "by how far Position is from zero and Resonance for ringing. At zero it passes the signal "
					 "unchanged.",
					 false, filters::dualFilterParameters()},
					make<filters::DualFilterEffect>()},
				{{"eq", "Parametric EQ",
					 "Six bands, each a bell, low or high shelf, or low or high cut with a slope of 6 to 48 dB/oct.",
					 false, equalizerParameters()},
					make<Equalizer>()},
				{{"flanger", "Flanger",
					 "A classic flanger with feedback, a sine or triangle sweep in Hz or synced to the tempo, "
					 "manual sweep, a sweep from Lo range to Hi range and Lo/Hi filters. Its side-chain input "
					 "drives the sweep by the envelope of its signal above the threshold.",
					 false, modulation::flangerParameters(), 1},
					make<modulation::FlangerEffect>()},
				{{"frequencyShifter", "Frequency shifter",
					 "Shifts every frequency of the signal by a fixed amount in Hz, with feedback and a mix between "
					 "the "
					 "delayed dry signal and the shifted one.",
					 false, modulation::frequencyShifterParameters()},
					make<modulation::FrequencyShifterEffect>()},
				{{"gainPan", "Gain and pan",
					 "Gain in dB and, on stereo channels, balance with unity gain in the center.", false,
					 {number(GainPan::Gain, "Gain", -96.0, 12.0, 0.0, "dB"),
						 number(GainPan::Pan, "Pan", -1.0, 1.0, 0.0)}},
					make<GainPan>()},
				{{"gate", "Gate",
					 "A noise gate with range, attack, hold and release. Channels are linked. Its side-chain "
					 "input drives the detection when the side-chain is on.",
					 false,
					 {number(dsp::Gate::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB"),
						 number(dsp::Gate::Range, "Range", -80.0, 0.0, -80.0, "dB"),
						 number(dsp::Gate::Attack, "Attack", 0.01, 100.0, 0.1, "ms"),
						 number(dsp::Gate::Hold, "Hold", 0.0, 2000.0, 20.0, "ms"),
						 number(dsp::Gate::Release, "Release", 1.0, 4000.0, 100.0, "ms")},
					 1},
					make<Gate>()},
				{{"impulse", "Impulse generator", "Single samples at the level, repeating at the interval.", false,
					 {number(Impulse::Interval, "Interval", 0.001, 10.0, 1.0, "s"),
						 number(Impulse::Level, "Level", 0.0, 1.0, 1.0)}},
					make<Impulse>()},
				{{"limiter", "Limiter",
					 "A look-ahead peak limiter: no sample exceeds the ceiling. Adds 1 ms of latency.", false,
					 {number(dsp::Limiter::Input, "Input", 0.0, 24.0, 0.0, "dB"),
						 number(dsp::Limiter::Ceiling, "Ceiling", -30.0, 0.0, -0.3, "dB"),
						 number(dsp::Limiter::Release, "Release", 1.0, 1000.0, 50.0, "ms")}},
					make<Limiter>()},
				{{"metallicComb", "Metallic comb filter",
					 "A resonant comb filter whose delay follows Tone and is swept by an LFO or synced to the tempo, "
					 "damped by a band pass whose Sharpness sets its width, with feedback, mono output and mix.",
					 false, modulation::metallicCombParameters()},
					make<modulation::MetallicCombEffect>()},
				{{"morphFilter", "Morph filter",
					 "Mixes a low pass or band pass (Filter A) with a high pass or band reject filter (Filter B) at "
					 "one Frequency and Resonance factor, blending them with Morph factor. Band slopes count "
					 "the dB per octave on each side of the band.",
					 false, filters::morphFilterParameters()},
					make<filters::MorphFilterEffect>()},
				{{"multiEffect", "Multi-effect",
					 "Six effect modules in a chain (volume, pan, filter, chorus, flanger, compressor, reverb and "
					 "delay), each following its own drawn modulation curve. The curves run at a tempo-synced note "
					 "value or a free rate, or follow a side-chain input's envelope or are triggered once by it.",
					 false, multi::multiEffectParameters(), 1},
					make<multi::MultiEffectEffect>()},
				{{"noise", "Noise generator", "White noise, the same samples every time.", false,
					 {number(Noise::Level, "Level", 0.0, 1.0, 0.5)}},
					make<Noise>()},
				{{"noteProbe", "Note probe",
					 "An instrument for tests: each frame, how many notes are on (channel 0 and from channel 2 on) and "
					 "the sum of their pitches (channel 1).",
					 true, {}},
					make<NoteProbe>()},
				{{"phaser", "Phaser",
					 "A swooshing phaser of four all-pass stages with feedback, a sine sweep in Hz or synced to the "
					 "tempo, manual sweep, stereo spatial spread and Lo/Hi filters. Its side-chain input drives the "
					 "sweep by the envelope of its signal above the threshold.",
					 false, modulation::phaserParameters(), 1},
					make<modulation::PhaserEffect>()},
				{{"positionProbe", "Position probe",
					 "Each frame's project position in samples while playing, -1 while stopped. For tests.", false, {}},
					make<PositionProbe>()},
				{{"reverb", "Reverb", "An algorithmic reverb with room size, decay time, damping, predelay and mix.",
					 false,
					 {number(dsp::Reverb::Size, "Size", 0.0, 100.0, 50.0, "%"),
						 number(dsp::Reverb::Decay, "Decay", 0.1, 20.0, 2.0, "s"),
						 number(dsp::Reverb::Damping, "Damping", 0.0, 100.0, 50.0, "%"),
						 number(dsp::Reverb::Predelay, "Predelay", 0.0, 200.0, 20.0, "ms"),
						 number(dsp::Reverb::Mix, "Mix", 0.0, 100.0, 25.0, "%")}},
					make<Reverb>()},
				{{"ringModulator", "Ring modulator",
					 "Multiplies the signal by an oscillator with a square, sine, saw or triangle wave whose frequency "
					 "follows Frequency, Range, an envelope follower and an LFO, with a roll-off low pass and a mix.",
					 false, modulation::ringModulatorParameters()},
					make<modulation::RingModulatorEffect>()},
				{{"rotarySpeaker", "Rotary speaker",
					 "A rotating speaker cabinet: horn and bass rotors at Stop, Slow or Fast speed with acceleration, "
					 "a "
					 "crossover, overdrive, microphone angle, phase and distance, amplitude and frequency modulation, "
					 "mix "
					 "and output.",
					 false, modulation::rotarySpeakerParameters()},
					make<modulation::RotarySpeakerEffect>()},
				{{"sampler", "Sampler",
					 "The sampler track's instrument: plays a sample chromatically from its root key, or a slice per "
					 "key, with loops and their crossfade, fades, reverse, glide, a filter, multi-node pitch, filter "
					 "and "
					 "amp envelopes and two LFOs. Its sample comes from the track "
					 "(sampler.load); without one it plays nothing.",
					 true, samplerParameters()},
					make<Sampler>()},
				{{"sine", "Sine generator", "A sine wave at the frequency and level.", false,
					 {number(Sine::Frequency, "Frequency", 1.0, 20000.0, 440.0, "Hz"),
						 number(Sine::Level, "Level", 0.0, 1.0, 0.5)}},
					make<Sine>()},
				{{"steepLowPass", "Steep low-pass",
					 "A very steep low-pass filter of 96 dB/oct whose cutoff glides, with an optional resampling stage "
					 "that "
					 "folds high frequencies into the pass band.",
					 false, filters::steepLowPassParameters()},
					make<filters::SteepLowPassEffect>()},
				{{"stepFilter", "Step filter",
					 "A low-pass, band-pass or high-pass filter whose cutoff and resonance follow a 16-step pattern "
					 "synced to the tempo or, with Sync off, at a free rate in Hz, with eight pattern slots, random "
					 "deviation each cycle, glide and Modern mode's hard clip.",
					 false, filters::stepFilterParameters()},
					make<filters::StepFilterEffect>()},
				{{"testSynth", "Test synth",
					 "A simple polyphonic sine synth with 16 voices, linear attack and release, for tests.", true,
					 {number(TestSynth::Level, "Level", 0.0, 1.0, 0.25),
						 number(TestSynth::Attack, "Attack", 0.0, 10.0, 0.005, "s"),
						 number(TestSynth::Release, "Release", 0.0, 10.0, 0.05, "s")}},
					make<TestSynth>()},
				{{"tremolo", "Tremolo",
					 "Amplitude modulation with a sine wave in Hz or synced to the tempo, stereo spatial spread and "
					 "an output gain. Its side-chain input drives the modulation by the envelope of its signal "
					 "above the threshold.",
					 false, modulation::tremoloParameters(), 1},
					make<modulation::TremoloEffect>()},
				{{"twoStageChorus", "Two-stage chorus",
					 "A two-stage chorus: two independent, cascaded chorus stages that double the signal with "
					 "detuned copies, swept by a sine or triangle in Hz or synced to the tempo. Its side-chain "
					 "input drives the sweep by the envelope of its signal above the threshold.",
					 false, modulation::twoStageChorusParameters(), 1},
					make<modulation::TwoStageChorusEffect>()},
				{{"vibrato", "Vibrato",
					 "Pitch modulation by a modulated delay, with a sine wave in Hz or synced to the tempo and "
					 "stereo spatial spread. Its side-chain input drives the modulation by the envelope of its "
					 "signal above the threshold.",
					 false, modulation::vibratoParameters(), 1},
					make<modulation::VibratoEffect>()},
				{{"voiceChain", "Voice chain",
					 "The usual processing for vocals in one effect: a low cut, a de-esser, a compressor, an "
					 "equalizer, saturation, and sends to a short delay and a reverb, each with a switch. With "
					 "presets.",
					 false, voiceChainParameters()},
					make<VoiceChain>()},
				{{"wah", "Wah",
					 "A variable-slope band-pass wah with independent low and high pedal positions for frequency, "
					 "width (resonance) and gain. Its side-chain input moves the pedal: the louder its signal, the "
					 "higher the frequency.",
					 false, filters::wahParameters(), 1},
					make<filters::WahEffect>()},
			};
			return builtins;
		}

		std::string_view trimmed(std::string_view text)
		{
			const auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
			while (!text.empty() && space(text.front()))
				text.remove_prefix(1);
			while (!text.empty() && space(text.back()))
				text.remove_suffix(1);
			return text;
		}

		// The length of the decimal number text starts with: a sign, digits with an optional point, and an optional
		// exponent; 0 if it doesn't start with one.
		size_t numberLength(std::string_view text)
		{
			const auto digit = [&text](size_t i) { return i < text.size() && text[i] >= '0' && text[i] <= '9'; };
			const auto sign = [&text](size_t i) { return i < text.size() && (text[i] == '+' || text[i] == '-'); };
			size_t end = sign(0) ? 1 : 0;
			const size_t start = end;
			while (digit(end))
				++end;
			bool digits = end > start;
			if (end < text.size() && text[end] == '.')
			{
				const size_t fraction = ++end;
				while (digit(end))
					++end;
				digits = digits || end > fraction;
			}
			if (!digits)
				return 0;
			if (end < text.size() && (text[end] == 'e' || text[end] == 'E'))
			{
				size_t exponent = sign(end + 1) ? end + 2 : end + 1;
				if (digit(exponent))
				{
					while (digit(exponent))
						++exponent;
					end = exponent;
				}
			}
			return end;
		}

		bool sameIgnoringCase(std::string_view a, std::string_view b)
		{
			return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y)
				{ return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
		}

		Json toJson(const BuiltinInfo& info)
		{
			Json parameters = Json::array();
			for (const ParameterInfo& parameter : info.parameters)
				parameters.push_back({{"id", parameter.id}, {"name", parameter.name}, {"minimum", parameter.minimum},
					{"maximum", parameter.maximum}, {"default", parameter.defaultValue}, {"unit", parameter.unit},
					{"stepped", parameter.stepped}, {"options", parameter.options}});
			return {{"id", info.id}, {"name", info.name}, {"description", info.description},
				{"instrument", info.instrument}, {"sideChainInputs", info.sideChainInputs},
				{"parameters", std::move(parameters)}};
		}
	}

	const std::vector<BuiltinInfo>& builtins()
	{
		static const std::vector<BuiltinInfo> infos = []
		{
			std::vector<BuiltinInfo> result;
			for (const Builtin& builtin : registry())
				result.push_back(builtin.info);
			return result;
		}();
		return infos;
	}

	const std::vector<ProgramInfo>& builtinPrograms(const std::string& id)
	{
		static const std::vector<ProgramInfo> none;
		if (const std::vector<ProgramInfo>* programs = modulation::modulationPrograms(id))
			return *programs;
		if (const std::vector<ProgramInfo>* programs = filters::filterPrograms(id))
			return *programs;
		if (const std::vector<ProgramInfo>* programs = multi::multiEffectPrograms(id))
			return *programs;
		static const std::vector<ProgramInfo> testSynth = {
			{"Pluck", {{TestSynth::Attack, 0.001}, {TestSynth::Release, 0.2}}},
			{"Pad", {{TestSynth::Level, 0.2}, {TestSynth::Attack, 1.0}, {TestSynth::Release, 3.0}}}};
		using Drums = dsp::DrumChain;
		static const std::vector<ProgramInfo> drumChain = {
			{"Punchy Kit",
				{{Drums::TransientAttack, 45.0}, {Drums::TransientSustain, -15.0}, {Drums::CompressorThreshold, -20.0},
					{Drums::CompressorRatio, 4.0}, {Drums::CompressorAttack, 25.0}, {Drums::CompressorMakeup, 3.0},
					{Drums::LowFrequency, 70.0}, {Drums::LowGain, 3.0}, {Drums::MidFrequency, 400.0},
					{Drums::MidGain, -3.0}, {Drums::HighGain, 2.5}}},
			{"Tight and Dry",
				{{Drums::TransientAttack, 20.0}, {Drums::TransientSustain, -70.0}, {Drums::CompressorRatio, 2.0},
					{Drums::SaturationDrive, 1.0}, {Drums::MidFrequency, 300.0}, {Drums::MidGain, -2.0},
					{Drums::ParallelOn, 0.0}}},
			{"Crushed Room",
				{{Drums::Output, -3.0}, {Drums::TransientSustain, 60.0}, {Drums::SaturationDrive, 9.0},
					{Drums::ParallelMix, 55.0}, {Drums::ParallelThreshold, -45.0}, {Drums::ParallelRatio, 20.0},
					{Drums::ParallelRelease, 50.0}, {Drums::ParallelMakeup, 18.0}}},
			{"Warm Vintage",
				{{Drums::TransientAttack, -20.0}, {Drums::CompressorThreshold, -24.0}, {Drums::CompressorAttack, 5.0},
					{Drums::CompressorRelease, 250.0}, {Drums::CompressorMakeup, 2.0}, {Drums::SaturationDrive, 8.0},
					{Drums::LowGain, 2.0}, {Drums::HighFrequency, 7000.0}, {Drums::HighGain, -4.0}}}};
		using Vocals = dsp::VoiceChain;
		static const std::vector<ProgramInfo> voiceChain = {
			{"Clear Lead",
				{{Vocals::LowCutFrequency, 100.0}, {Vocals::CompressorThreshold, -24.0},
					{Vocals::CompressorMakeup, 4.0}, {Vocals::LowGain, -1.5}, {Vocals::MidFrequency, 3000.0},
					{Vocals::MidGain, 2.0}, {Vocals::HighFrequency, 10000.0}, {Vocals::HighGain, 3.0}}},
			{"Warm Ballad",
				{{Vocals::CompressorRatio, 2.0}, {Vocals::CompressorAttack, 20.0}, {Vocals::CompressorRelease, 300.0},
					{Vocals::CompressorMakeup, 2.0}, {Vocals::LowFrequency, 200.0}, {Vocals::LowGain, 2.0},
					{Vocals::HighGain, -1.0}, {Vocals::SaturationDrive, 5.0}, {Vocals::DelayTime, 350.0},
					{Vocals::DelayFeedback, 25.0}, {Vocals::ReverbDecay, 2.5}, {Vocals::ReverbLevel, -14.0}}},
			{"Voice-over",
				{{Vocals::LowCutFrequency, 70.0}, {Vocals::DeEsserThreshold, -36.0},
					{Vocals::CompressorThreshold, -30.0}, {Vocals::CompressorRatio, 5.0},
					{Vocals::CompressorAttack, 3.0}, {Vocals::CompressorMakeup, 8.0}, {Vocals::LowFrequency, 120.0},
					{Vocals::LowGain, 2.0}, {Vocals::DelayOn, 0.0}, {Vocals::ReverbOn, 0.0}}},
			{"Airy Backing",
				{{Vocals::LowCutFrequency, 200.0}, {Vocals::DeEsserThreshold, -38.0}, {Vocals::DeEsserRatio, 8.0},
					{Vocals::CompressorRatio, 6.0}, {Vocals::CompressorMakeup, 5.0}, {Vocals::HighFrequency, 9000.0},
					{Vocals::HighGain, 5.0}, {Vocals::DelayLevel, -18.0}, {Vocals::ReverbDecay, 1.8},
					{Vocals::ReverbLevel, -12.0}}}};
		if (id == "testSynth")
			return testSynth;
		if (id == "drumChain")
			return drumChain;
		if (id == "voiceChain")
			return voiceChain;
		return none;
	}

	std::shared_ptr<graph::Processor> createBuiltin(const std::string& id)
	{
		for (const Builtin& builtin : registry())
			if (builtin.info.id == id)
				return builtin.create();
		throw std::invalid_argument("no built-in processor " + id);
	}

	bool isInstrument(const std::string& id)
	{
		for (const Builtin& builtin : registry())
			if (builtin.info.id == id)
				return builtin.info.instrument;
		return false;
	}

	const BuiltinInfo* findBuiltin(const std::string& id)
	{
		const std::vector<BuiltinInfo>& infos = builtins();
		const auto found =
			std::find_if(infos.begin(), infos.end(), [&id](const BuiltinInfo& info) { return info.id == id; });
		return found != infos.end() ? &*found : nullptr;
	}

	std::vector<uint32_t> defaultQuickControls(const std::string& id)
	{
		// The sampler's sound parameters (p. 1007: Sampler Control's), and the drum machine's global ones (the Drum
		// Machine's); any other instrument its first 8.
		if (id == "sampler")
			return {Sampler::Coarse, Sampler::Fine, Sampler::Cutoff, Sampler::Resonance, Sampler::Attack,
				Sampler::Decay, Sampler::Sustain, Sampler::Release};
		if (id == "drumMachine")
			return {DrumMachine::MasterLevel, DrumMachine::DelayTime, DrumMachine::DelayFeedback,
				DrumMachine::DelayLevel, DrumMachine::ReverbSize, DrumMachine::ReverbTime, DrumMachine::ReverbDamping,
				DrumMachine::ReverbLevel};
		std::vector<uint32_t> ids;
		if (const BuiltinInfo* info = findBuiltin(id); info != nullptr && info->instrument)
			for (size_t i = 0; i < info->parameters.size() && i < 8; ++i)
				ids.push_back(info->parameters.at(i).id);
		return ids;
	}

	const BuiltinInfo* findBuiltinPlugin(const std::string& plugin)
	{
		const std::string prefix = "builtin:";
		if (plugin.compare(0, prefix.size(), prefix) != 0)
			return nullptr;
		return findBuiltin(plugin.substr(prefix.size()));
	}

	const ParameterInfo* findParameter(const BuiltinInfo& info, uint32_t id)
	{
		const auto found = std::find_if(info.parameters.begin(), info.parameters.end(),
			[id](const ParameterInfo& parameter) { return parameter.id == id; });
		return found != info.parameters.end() ? &*found : nullptr;
	}

	std::string valueToText(const ParameterInfo& parameter, double value)
	{
		if (!parameter.options.empty())
		{
			const auto option = static_cast<size_t>(std::clamp(
				std::round(value - parameter.minimum), 0.0, static_cast<double>(parameter.options.size() - 1)));
			return parameter.options[option];
		}
		std::ostringstream stream;
		stream.imbue(std::locale::classic());
		stream << std::fixed << std::setprecision(parameter.stepped && parameter.stepCount == 0 ? 0 : 2) << value;
		std::string text = stream.str();
		// Values that round to zero show no sign.
		if (text.front() == '-' && text.find_first_not_of("-0.") == std::string::npos)
			text.erase(0, 1);
		if (!parameter.unit.empty())
			text += ' ' + parameter.unit;
		return text;
	}

	std::optional<double> textToValue(const ParameterInfo& parameter, std::string_view text)
	{
		text = trimmed(text);
		for (size_t i = 0; i < parameter.options.size(); ++i)
			if (sameIgnoringCase(text, parameter.options[i]))
				return parameter.minimum + static_cast<double>(i);
		// The number is split off by hand: how far operator>> reads into a unit that follows it ("-6dB") differs
		// between standard libraries.
		const size_t length = numberLength(text);
		if (length == 0)
			return std::nullopt;
		std::istringstream stream{std::string(text.substr(0, length))};
		stream.imbue(std::locale::classic());
		double value = 0.0;
		if (!(stream >> value) || stream.peek() != std::istringstream::traits_type::eof() || !std::isfinite(value))
			return std::nullopt;
		const std::string_view rest = trimmed(text.substr(length));
		if (!rest.empty() && !sameIgnoringCase(rest, parameter.unit))
			return std::nullopt;
		return dsp::clampParameterStep(
			value, parameter.minimum, parameter.maximum, parameter.stepCount, parameter.stepped);
	}

	void registerCommands(Engine& engine)
	{
		engine.registerCommand(
			{"processor.list", 1,
				"Every built-in processor: its id, name, description, whether it is an instrument, how many side-chain "
				"inputs it has (sideChainInputs), and its parameters with their ids, ranges, defaults and units. A "
				"stepped parameter takes whole numbers only; its options, if any, name its values from the minimum on. "
				"The drum machine's has padNames too: the "
				"name of each pad, by note, that has neither a name of its own nor a sample, the General MIDI "
				"sound's of its note (empty outside them); a pad's sound (a copy's) names it by another note's. "
				"Each has its programs, which instrument.loadProgram loads: a name and the values it gives some "
				"parameters, the others staying at their defaults (the test synth, the drum and the voice chain have "
				"some; the chains' are factory presets for plugin.presets and plugin.loadPreset). Each also "
				"has offered: whether the plugin selectors offer the plugin, that is it is neither hidden "
				"(plugins.setHidden) nor outside its kind's active collection (plugins.collectionActivate). The "
				"list itself stays complete: the drum machine and sampler panels, the instruments' Programs and "
				"the control panels read parameters from it, also for plugins the selectors don't offer.",
				CommandInfo{}.parameters,
				Json::parse(R"({"type": "object", "properties": {"processors": {"type": "array", "items":
					{"type": "object", "properties": {"id": {"type": "string"}, "offered": {"type": "boolean"}},
					"required": ["id", "offered"]}}}, "required": ["processors"]})"),
				true},
			[&engine](CommandContext&)
			{
				const plugins::PluginManager& manager = engine.pluginManager();
				Json list = Json::array();
				for (const BuiltinInfo& info : builtins())
				{
					Json item = toJson(info);
					item["offered"] = manager.offered("builtin:" + info.id);
					item["programs"] = Json::array();
					for (const ProgramInfo& program : builtinPrograms(info.id))
					{
						Json values = Json::array();
						for (const auto& [parameter, value] : program.values)
							values.push_back({{"parameter", parameter}, {"value", value}});
						item["programs"].push_back({{"name", program.name}, {"values", std::move(values)}});
					}
					if (info.id == "drumMachine") // as drumPadName names the pads (#1361)
						for (const DrumSound& sound : midi::gmDrumMap().sounds)
							item["padNames"].push_back(sound.name);
					list.push_back(std::move(item));
				}
				return Json{{"processors", std::move(list)}};
			});
		engine.registerCommand(
			{"midiEffect.list", 1,
				"Every built-in MIDI effect for the MIDI insert and send slots of MIDI and instrument tracks "
				"(channel.set midiInserts and midiSends): its id, name, description and parameters, as processor.list "
				"has them, each with the key it goes by in a slot's parameters, and active, whether the selectors "
				"offer "
				"it (system.setComponentActive).",
				CommandInfo{}.parameters,
				Json::parse(R"({"type": "object", "properties": {"effects": {"type": "array"}},
					"required": ["effects"]})"),
				true},
			[](CommandContext& context)
			{
				const Json inactive =
					context.call("settings.get", {{"key", "plugins.inactiveMidiEffects"}}).at("value");
				Json list = Json::array();
				for (const BuiltinInfo& info : midiEffects())
				{
					Json effect = toJson(info);
					effect.erase("instrument");
					effect["active"] = std::find(inactive.begin(), inactive.end(), info.id) == inactive.end();
					for (size_t i = 0; i < info.parameters.size(); ++i)
						effect["parameters"][i]["key"] = parameterKey(info.parameters[i]);
					list.push_back(std::move(effect));
				}
				return Json{{"effects", std::move(list)}};
			});
	}
}
