// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dsp/biquad.h"
#include "engine/graph/processor.h"
#include "platform/rt/snapshotpublisher.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine::processors
{
	// Why a sample has no frames, or not all of them: its file is missing, or it couldn't be read (opened, decoded,
	// or read to the length its header gives).
	enum class SampleStatus : uint8_t
	{
		Loaded,
		Missing,
		Unreadable,
	};

	// The audio a sampler plays (#180): one or two channels at the file's sample rate. Mono samples have right empty.
	struct Sample
	{
		double sampleRate = 48000.0;
		std::vector<float> left;
		std::vector<float> right;
		SampleStatus status = SampleStatus::Loaded;

		int64_t frames() const { return static_cast<int64_t>(left.size()); }
	};

	// The first two channels of an audio file, or an empty sample if it can't be read. A file is read once while
	// something holds its sample, e.g. a sampler that plays it and sampler.normalize, and again once it changed. Not
	// real-time safe; thread-safe.
	std::shared_ptr<const Sample> sharedSample(const std::string& path);

	// How warped playback stretches a sample (p. 718): by ratio, in the algorithm of the warp mode (Music, Solo,
	// Spectral, Spectral HD, Spectral Vocal, as the sampler's Warp mode lists them) and, in the modes that have it,
	// with the formants shifted by formant semitones.
	struct WarpStyle
	{
		double ratio = 1.0;
		int mode = 2;
		double formant = 0.0;

		bool operator==(const WarpStyle& other) const noexcept
		{
			return std::abs(ratio - other.ratio) <= 1e-9 && mode == other.mode &&
				std::abs(formant - other.formant) <= 1e-9;
		}
		bool operator!=(const WarpStyle& other) const noexcept { return !(*this == other); }
		bool operator<(const WarpStyle& other) const noexcept
		{
			return std::tie(ratio, mode, formant) < std::tie(other.ratio, other.mode, other.formant);
		}
		// Whether nothing is stretched or shifted, so that the sample plays as it is whatever the mode.
		bool plain() const noexcept { return std::abs(ratio - 1.0) <= 1e-6 && std::abs(formant) <= 1e-6; }
		// Whether both play the same sample: the same stretch, or both none.
		bool sameAs(const WarpStyle& other) const noexcept { return (plain() && other.plain()) || *this == other; }
	};

	// The sample time-stretched in style through the engine's offline stretcher (p. 718), the same input and settings
	// giving the same output. Mono samples keep their right channel empty. Not real-time safe.
	std::shared_ptr<const Sample> stretchedSample(const Sample& source, const WarpStyle& style);

	// Background time stretching for warped playback (#1122): the command thread asks for a stretch and goes on, and
	// keeps playing the sample before until the command thread publishes the stretched one. The engine's WarpLoader
	// runs it on a thread of its own (src/engine/audio/warploader.h); tests may implement it directly.
	class WarpWorker
	{
	public:
		virtual ~WarpWorker() = default;

		// Command thread: asks for source stretched in style and returns at once. The same request is made once.
		virtual void request(std::shared_ptr<const Sample> source, const WarpStyle& style) = 0;
		// Command thread: the finished stretch of source in style, null until it is ready. A source that the
		// stretcher refuses comes back as it is.
		virtual std::shared_ptr<const Sample> result(const Sample* source, const WarpStyle& style) const = 0;
	};

	inline constexpr int g_samplerVoices = 128;

	// The multi-node envelopes' node parameters (reference manual pp. 722-727): their ids start here, above the
	// scalar ones, in strides of one per envelope. The amp envelope's first four nodes are its attack, sustain and
	// release nodes, which the Attack, Decay, Sustain and Release parameters set.
	inline constexpr uint32_t g_samplerNodeBase = 1024;
	inline constexpr int g_samplerEnvelopeNodes = 512; // nodes per envelope, as the reference allows (p. 723)
	inline constexpr uint32_t g_samplerEnvelopeStride = 2 + (2 * g_samplerEnvelopeNodes);

	// Trim Sample (reference manual p. 715): the part of the file the sampler plays as its sample, from and to these
	// shares of the file, after the envelopes' node parameters. Like those, they come with the channel's values and
	// aren't automatable.
	inline constexpr uint32_t g_samplerTrimStart = g_samplerNodeBase + (3 * g_samplerEnvelopeStride);
	inline constexpr uint32_t g_samplerTrimEnd = g_samplerTrimStart + 1;

	// Manual slicing (reference manual p. 720): up to 128 slices and the markers between them, as many as one less,
	// shares of the sample like Start and End. They come with the channel's values, like Trim Sample's, and aren't
	// automatable.
	inline constexpr int g_samplerMaxSlices = 128;
	inline constexpr int g_samplerMaxSliceMarkers = g_samplerMaxSlices - 1;
	inline constexpr uint32_t g_samplerSliceMarkerCount = g_samplerTrimEnd + 1;
	constexpr uint32_t samplerSliceMarker(int index)
	{
		return g_samplerSliceMarkerCount + 1 + static_cast<uint32_t>(index);
	}

	// The frames of a file of frames that the shares start and end of it trim it to: the first one and how many.
	// Real-time safe.
	struct TrimmedFrames
	{
		int64_t from = 0;
		int64_t frames = 0;
	};
	inline TrimmedFrames trimmedFrames(double start, double end, int64_t frames) noexcept
	{
		const auto at = [frames](double share)
		{ return std::clamp<int64_t>(std::llround(share * static_cast<double>(frames)), 0, frames); };
		const int64_t from = at(start);
		return {from, std::max<int64_t>(at(end) - from, 0)};
	}

	// The slices' boundaries from start to end, shares of the sample in playback order, into boundaries, with room for
	// g_samplerMaxSlices + 1: equal parts with mode 0, a grid of quarters notes at the sample's tempo with mode 1, or
	// the markers with mode 2 and above (manual, or where the transients were found), sorted. seconds is the sample's
	// length. Returns the slices' count, at least 1. Real-time safe.
	inline int samplerSliceBoundaries(int mode, int slices, double quarters, double tempo, const double* markers,
		int markerCount, double start, double end, double seconds, double* boundaries) noexcept
	{
		start = std::clamp(start, 0.0, 1.0);
		end = std::clamp(end, start, 1.0);
		int count = 1;
		boundaries[0] = start;
		if (!(end > start) || !(seconds > 0.0))
		{
			boundaries[1] = end;
			return 1;
		}
		const auto push = [&](double at)
		{
			if (count < g_samplerMaxSlices && at > boundaries[count - 1] + 1e-9 && at < end - 1e-9)
				boundaries[count++] = at;
		};
		if (mode == 1)
		{
			const double step = quarters * 60.0 / tempo / seconds;
			if (step > 0.0 && std::isfinite(step))
				for (int index = 1; count < g_samplerMaxSlices; ++index)
				{
					const double at = start + (index * step);
					if (at >= end - 1e-9)
						break;
					push(at);
				}
		}
		else if (mode >= 2)
		{
			// The markers come from the channel's values, which a hand-edited project may leave unsorted: sort a copy,
			// which fits on the stack.
			std::array<double, g_samplerMaxSliceMarkers> sorted{};
			const int size = std::clamp(markerCount, 0, g_samplerMaxSliceMarkers);
			for (int index = 0; index < size; ++index)
			{
				const double value = std::clamp(markers[index], 0.0, 1.0);
				int at = index;
				for (; at > 0 && sorted[at - 1] > value; --at)
					sorted[at] = sorted[at - 1];
				sorted[at] = value;
			}
			for (int index = 0; index < size; ++index)
				push(sorted[index]);
		}
		else
		{
			const int parts = std::clamp(slices, 1, g_samplerMaxSlices);
			for (int part = 1; part < parts && count < g_samplerMaxSlices; ++part)
				push(start + ((end - start) * part / parts));
		}
		boundaries[count] = end;
		return count;
	}

	// While a pitch or cutoff modulation (an envelope or an LFO) is active, the sampler updates the
	// voices' pitch and cutoff every this many frames, counted per voice, so that any block size
	// updates on the same frames.
	inline constexpr uint32_t g_samplerModFrames = 32;

	// The three envelopes (pp. 722-727): pitch, filter and amp.
	enum Envelope : uint8_t
	{
		PitchEnvelope = 0,
		FilterEnvelope,
		AmpEnvelope,
	};

	constexpr uint32_t envelopeParameter(int envelope, uint32_t offset)
	{
		return g_samplerNodeBase + (static_cast<uint32_t>(envelope) * g_samplerEnvelopeStride) + offset;
	}
	constexpr uint32_t envelopeNodeCount(int envelope)
	{
		return envelopeParameter(envelope, 0);
	}
	constexpr uint32_t envelopeSustainNode(int envelope)
	{
		return envelopeParameter(envelope, 1);
	}
	constexpr uint32_t envelopeNodeTime(int envelope, int node)
	{
		return envelopeParameter(envelope, 2 + (2 * static_cast<uint32_t>(node)));
	}
	constexpr uint32_t envelopeNodeLevel(int envelope, int node)
	{
		return envelopeParameter(envelope, 3 + (2 * static_cast<uint32_t>(node)));
	}

	// One envelope's shape (pp. 722-727): its nodes, times in seconds from the note's start and levels 0 to 1, sorted
	// by time, and the sustain node's index. Immutable, handed from the command thread like the sample.
	struct EnvelopeShape
	{
		struct Node
		{
			double time;
			double level;
		};
		std::vector<Node> nodes;
		int sustain = 0;
	};

	struct Modulations
	{
		std::array<EnvelopeShape, 3> envelopes;
		double trimStart = 0.0; // Trim Sample's shares of the file
		double trimEnd = 1.0;
		std::vector<double> sliceMarkers; // Manual slicing's markers, sorted shares of the sample (p. 720)
	};

	// A built-in instrument that plays samples of the pool, which the audio engine's sample loader reads for it: the
	// sampler (one slot) and the drum machine (a slot per pad).
	class SamplePlayer : public graph::Processor
	{
	public:
		// Command thread: the sample of a slot to play from the next block on.
		virtual void setSample(size_t slot, std::shared_ptr<const Sample> sample) = 0;
		// Command thread: lets go of the samples played before the last setSample once the audio thread has moved on.
		virtual void collect() = 0;
		// Any thread but the audio thread: the slots a note started a voice on since the last call (#3222).
		std::vector<size_t> takePlayed();

	protected:
		// slots: the sampler's one, the drum machine's one per pad.
		explicit SamplePlayer(size_t slots);
		// Audio thread: notes that a voice started on a slot, before an empty sample turns the note away (#3222).
		void notePlayed(size_t slot) noexcept;

	private:
		std::vector<std::atomic<uint8_t>> m_played; // per slot: a note started a voice on it since takePlayed
	};

	// The sampler track's instrument (#180, reference manual pp. 712-735): plays a sample chromatically from its root
	// key, or in slice mode a slice per key from the root key up. Positions (start, end, loop start and end) are
	// shares of the sample's length, so they stay where they are when the sample's sample rate changes; the sample is
	// the part of the file that Trim Sample leaves (p. 715). Reverse plays
	// the sample backwards with every position measured from its end. Each voice has a multi-node amp envelope
	// (pp. 722-727), and the pitch and filter envelopes modulate its pitch and cutoff; the two monophonic LFOs
	// (p. 728) modulate the pitch, cutoff, volume and pan of all voices. Each voice has its own filter, whose cutoff
	// follows the key by the key follow share. Glide bends a new note's pitch from the note before; the fades and the
	// loop's crossfade are shares of the sample too.
	class Sampler : public SamplePlayer
	{
	public:
		enum Parameter : uint8_t
		{
			RootKey,
			KeyLow,
			KeyHigh,
			FixedPitch,
			Octave,
			Coarse, // semitones
			Fine,   // cents
			PitchBendRange,
			Start,
			End,
			LoopMode,
			LoopStart,
			LoopEnd,
			Reverse,
			OneShot,
			PlaybackMode, // Normal, Slice
			Slices,
			Monophonic,
			Legato,
			FilterOn,
			FilterType, // Low pass, High pass, Band pass
			Cutoff,     // Hz
			Resonance,  // %
			Drive,      // dB
			KeyFollow,  // %
			Volume,     // dB
			Pan,
			Attack,  // ms
			Decay,   // ms
			Sustain, // %
			Release, // ms
			Gain,    // the sample's gain, dB, which sampler.normalize sets
			Glide,   // ms, 0: off
			Fingered,
			FadeIn, // shares of the sample, like Start and End
			FadeOut,
			LoopCrossfade,
			PitchEnvAmount,    // st, how far the pitch envelope reaches (p. 725)
			PitchEnvMode,      // Sustain, Loop, One shot, Shaper (p. 724)
			PitchEnvVelocity,  // %, how much the key's velocity scales the envelope (p. 724)
			FilterEnvAmount,   // st, how far the filter envelope moves the cutoff
			FilterEnvMode,     // Sustain, Loop, One shot, Shaper
			FilterEnvVelocity, // %
			AmpEnvMode,        // Sustain, Loop, One shot, Shaper
			AmpEnvVelocity,    // %
			PitchLfo,          // None, LFO 1, LFO 2 (p. 721)
			PitchLfoDepth,     // st
			FilterLfo,         // None, LFO 1, LFO 2 (p. 722)
			FilterLfoDepth,    // st
			VolumeLfo,         // None, LFO 1, LFO 2 (p. 722)
			VolumeLfoDepth,    // dB
			PanLfo,            // None, LFO 1, LFO 2 (p. 722)
			PanLfoDepth,
			Lfo1, // the two LFOs' parameters: Lfo1 + lfo * g_lfoStride + LfoParameter (p. 728-729)
		};
		// The parameters after the two LFOs' (Lfo1 + 2 * g_lfoStride).
		enum LaterParameter : uint8_t
		{
			Quality = Lfo1 + 32, // Standard, High, Best, Extreme, Vintage (p. 718)
			Turntable,           // 33, 45, 78 rpm: the speed Vintage's sample was recorded at (p. 718)
			SliceFadeIn,         // ms, every slice's (p. 720)
			SliceFadeOut,        // ms
			SliceMode,           // Equal, Grid, Manual, Transient, Transient + Grid (p. 720)
			Grid,                // index into dsp::Delay::noteValues(), Grid mode's note value (p. 720)
			SampleTempo,         // BPM, Grid mode's tempo of the sample (p. 714)
			Warp,                // plays the sample time-stretched (p. 718)
			WarpSync,            // Sync: the stretch follows the project tempo instead of Speed (p. 718)
			WarpTempo,           // BPM, the sample's own tempo with Sync (p. 718)
			WarpSpeed,           // %, the playback speed with Sync off (p. 718)
			WarpMode,            // Music, Solo, Spectral, Spectral HD, Spectral Vocal (p. 718)
			WarpFormant,         // st, shifts the formants in the modes but Music (p. 719)
			SliceThreshold,      // dBFS, the lowest peak a transient needs to become a slice marker (p. 720)
			SliceMinLength,      // ms, the shortest slice transient slicing leaves
			SliceGridCatch,      // %, how close to the grid a transient must be in Transient + Grid mode
		};

		// A LFO's parameters (pp. 728-729), at Lfo1 + lfo * g_lfoStride + field.
		enum LfoParameter : uint8_t
		{
			LfoWaveform, // Sine, Triangle, Saw, Pulse, Ramp, Log, S&H 1, S&H 2
			LfoShape,
			LfoFrequency,   // Hz, with Sync off
			LfoSync,        // Off, Tempo + retrigger
			LfoNote,        // index into dsp::Delay::noteValues(), with Sync on
			LfoPhase,       // 0 to 1, where a retriggered LFO starts
			LfoRandomPhase, // RND: a retriggered LFO starts at a random phase
			LfoRetrigger,   // Off, First note, Each note
			LfoModWheel,    // %, how much the modulation wheel scales the LFO's output
		};
		static constexpr uint32_t g_lfoStride = 16;
		static constexpr uint32_t g_lfoFields = LfoModWheel + 1; // the LFO parameters per LFO
		static_assert(Quality == Lfo1 + (2 * g_lfoStride));
		static constexpr uint32_t lfoParameter(int lfo, int field)
		{
			return Lfo1 + (static_cast<uint32_t>(lfo) * g_lfoStride) + static_cast<uint32_t>(field);
		}

		// How an envelope plays back (p. 724).
		enum class EnvMode : uint8_t
		{
			Sustain,
			Loop,
			OneShot,
			Shaper,
		};

		enum class Loop : uint8_t
		{
			None,
			Continuous,
			Alternate,
			Once,
			UntilRelease,
			AlternateUntilRelease,
		};

		Sampler();

		// Command thread: the sample to play from the next block on. Voices that play keep their positions.
		void setSample(std::shared_ptr<const Sample> sample);
		void setSample(size_t /*slot*/, std::shared_ptr<const Sample> sample) override { setSample(std::move(sample)); }
		// Command thread: where warped playback stretches its sample, off this thread (#1122). nullptr, the default,
		// stretches on this thread, as tests that don't hold a stretch do.
		void setWarpWorker(WarpWorker* worker) { m_warps = worker; }
		// Command thread: publishes the stretched sample the worker finished for the next block, or requests the
		// stretch still missing. The audio thread plays the sample before until then.
		void publishWarpedSample();
		// Command thread: the stretch this sampler waits for, or null when it plays what the warp settings ask.
		std::optional<std::pair<const Sample*, WarpStyle>> pendingWarp() const;
		// Command thread: the envelopes' node values (those not given: their defaults), from the next block on. Like
		// the drum machine's pads, the nodes have more parameters than a block's events can hold, so they come with
		// the channel's values instead of parameter events, and aren't automatable. The warp settings come with them
		// too, and tempo is the project tempo they sync to (p. 718). Off the audio thread: a new stretch renders here.
		void setModulationValues(const std::map<uint32_t, double>& values, double tempo = 120.0);
		void collect() override;

		void process(const graph::ProcessContext& context) noexcept override;
		void reset() noexcept override;

		// Voices that are sounding, including releasing ones.
		int activeVoices() const;

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		enum class Stage : uint8_t
		{
			Attack,
			Decay,
			Sustain,
			Release,
		};

		// One voice's run through one envelope: where it is and its level.
		struct EnvRun
		{
			double time = 0.0;  // seconds since the note's start
			uint16_t node = 0;  // the segment it is in
			double level = 0.0; // its level at the last frame
			bool released = false;
			bool done = false;
			// A key released before the sustain node continues after it from the level it has then (p. 724):
			bool jumped = false;    // the segment after the sustain node starts at fromLevel, not at its own level
			double fromLevel = 0.0; // that level
		};

		struct Voice
		{
			bool active = false;
			bool held = false; // its key is down (one-shot voices ignore note-offs)
			uint8_t note = 0;
			double key = 0.0;   // the key it plays at, which glides to note
			double glide = 0.0; // keys a frame while it glides, else 0
			uint8_t channel = 0;
			uint64_t started = 0;
			double position = 0.0; // in the sample's frames, counted from its end when reversed
			double direction = 1.0;
			double from = 0.0; // the range it plays: the sample's start and end, or its slice
			double to = 0.0;
			bool slice = false;
			bool loopedOnce = false;
			double amplitude = 1.0;
			Stage stage = Stage::Attack;
			bool fading = false;      // taken over by a monophonic note: falls out in a few ms
			double releaseStep = 0.0; // its level a frame while fading
			double step = 1.0;    // the frames it advances a frame while it plays, updated as often as its modulation
			uint32_t modTick = 0; // frames since the pitch and cutoff modulation was last updated
			std::array<EnvRun, 3> env{};
			dsp::Biquad filter;
			std::array<dsp::BiquadState, 2> state{};
		};

		struct Lfo
		{
			double phase = 0.0; // 0 to 1, free-running unless retriggered
		};

		void noteOn(uint8_t channel, uint8_t note, uint16_t velocity) noexcept;
		void noteOff(uint8_t channel, uint8_t note) noexcept;
		void start(uint8_t channel, uint8_t note, uint16_t velocity, double from) noexcept;
		void release(Voice& voice) noexcept;
		void fadeOut(Voice& voice) const noexcept;
		Voice* monophonicVoice() noexcept;
		double glideFrom() const noexcept;
		void glide(Voice& voice, double from) const noexcept;
		int sliceBoundaries(std::array<double, g_samplerMaxSlices + 1>& boundaries) const noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void render(const graph::ProcessContext& context, uint32_t begin, uint32_t end, const Sample& sample) noexcept;
		struct LoopRange
		{
			double start = 0.0;
			double end = 0.0;
			bool alternate = false; // forwards and backwards
			bool wraps = false;     // back to its start from its end
		};
		LoopRange loopOf(const Voice& voice, double frames) const noexcept;
		bool advance(Voice& voice, double step, double frames) const noexcept;
		double increment(const Voice& voice, const Sample& sample, double modulation) const noexcept;
		double envelope(
			Voice& voice, int envelope, const EnvelopeShape::Node* nodes, size_t count, int sustainNode) noexcept;
		double velocityScale(int envelope, const Voice& voice) const noexcept;
		EnvMode envelopeMode(int envelope) const noexcept;
		dsp::Biquad filterFor(const Voice& voice, double cutoffModulation) const noexcept;
		double lfoFrequency(int lfo, double bpm) const noexcept;
		double lfoWave(int lfo, double phase) const noexcept;
		void retriggerLfo(int lfo, uint8_t note, bool firstNote) noexcept;
		// The stretch the warp settings ask for (p. 718): the ratio is the sample's tempo over the project's with Sync,
		// else the inverse of Speed, 1 without Warp. Real-time safe.
		static WarpStyle warpStyle(const std::map<uint32_t, double>& values, double tempo) noexcept;
		// The sample the audio thread plays: the source itself or its stretch, and the source it was made from, so
		// that a new stretch of the same source keeps the voices' place in it.
		struct PlayedSample
		{
			std::shared_ptr<const Sample> sample;
			uint64_t sourceSerial = 0;
			uint64_t generation = 0;
		};
		// Command thread: publishes the played sample the warp settings ask for, stretching it through the worker or
		// else here, and keeps the one before until a worker's stretch is ready.
		void publishPlayed();
		void publishPlayedSample(std::shared_ptr<const Sample> played, const WarpStyle& style);

		rt::SnapshotPublisher<PlayedSample> m_sample;
		std::shared_ptr<const Sample> m_source;          // the file's sample before warping
		std::shared_ptr<const Sample> m_publishedSource; // the source the played sample was made from
		WarpStyle m_publishedStyle;                      // how it was stretched, a ratio of 1 when it plays as it is
		WarpStyle m_warp;                                // the stretch the warp settings ask for
		bool m_published = false;
		// Changes with the source, so a new stretch of the same one keeps the voices' place.
		uint64_t m_sourceSerial = 0;
		uint64_t m_generation = 0; // changes with every published played sample
		WarpWorker* m_warps = nullptr;
		rt::SnapshotPublisher<std::shared_ptr<const Modulations>> m_modulations;
		const Sample* m_playing = nullptr;      // what the block that runs plays: m_sample's, acquired once per block
		const Modulations* m_current = nullptr; // likewise, for the slices' markers
		TrimmedFrames m_trim;                   // its frames that Trim Sample leaves, likewise
		uint64_t m_playingSourceSerial = 0;     // the source of what the block before played, audio thread only
		uint64_t m_playingGeneration = 0;       // the generation it played, likewise
		int64_t m_playingFrames = 0;            // the frames of that sample, likewise
		double m_sampleRate = 48000.0;
		std::array<double, g_samplerNodeBase> m_values{};
		double m_bend = 0.0;  // -1 to 1
		double m_wheel = 0.0; // controller 1, 0 to 1
		uint64_t m_notes = 0;
		int m_lastNote = -1; // the key started last, where glide starts from once nothing sounds
		// When each key went down (0: up), so releasing the monophonic note goes back to the latest held.
		std::array<uint64_t, 128> m_heldSince{};
		std::array<Lfo, 2> m_lfo{};
		// The LFOs' output and the modulations they give, per frame of the block: the LFOs are calculated once and
		// feed all voices (p. 728).
		std::vector<std::array<float, 4>> m_frameMod;
		// The amp envelope's nodes of the block that runs: its first four are the attack, sustain and release nodes
		// that the Attack, Decay, Sustain and Release parameters set, so that automating them works; the rest come
		// with the channel's values.
		std::array<EnvelopeShape::Node, g_samplerEnvelopeNodes> m_ampNodes{};
		std::array<Voice, g_samplerVoices> m_voices{};
	};
}
