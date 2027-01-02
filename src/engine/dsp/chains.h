// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dsp/biquad.h"
#include "engine/dsp/delay.h"
#include "engine/dsp/dsp.h"
#include "engine/dsp/dynamics.h"
#include "engine/dsp/equalizer.h"
#include "engine/dsp/reverb.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

// The drum and the voice chain (#1873): the usual processing for drums and for vocals in one effect each, made of the
// cores of the other built-in effects and three small ones of their own.
namespace gnubase::engine::dsp
{
	// Raises or lowers the attacks and the sustain of sounds, whatever their level: followers of the level that rise or
	// fall at different speeds differ while a sound starts or rings out, and that difference in dB, times the amount,
	// is the gain. The channels are linked, as in the dynamics processors.
	class TransientShaper
	{
	public:
		enum Parameter : uint8_t
		{
			Attack,  // %, -200 to 200
			Sustain, // %, -200 to 200
			Length,  // ms, 5 to 200: how long a sound counts as starting
			Output,  // dB, -24 to 24
		};

		// The most either one changes the level by at 100 %, in dB.
		static constexpr double g_range = 12.0;

		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		// As the dynamics processors': it has no use for measureFrom, and with a side-chain input, that one's starts
		// and ends are what it goes by.
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

	private:
		double m_sampleRate = 48000.0;
		double m_length = 15.0; // ms
		double m_rise = 0.0;    // smoothing coefficients
		double m_slowRise = 0.0;
		double m_fall = 0.0;
		double m_slowFall = 0.0;

		double m_level = 0.0;     // rises and falls fast
		double m_slowStart = 0.0; // rises slowly: behind the level while a sound starts
		double m_slowEnd = 0.0;   // falls slowly: above the level while a sound rings out
		Smoothed m_attack{0.0};   // -2 to 2
		Smoothed m_sustain{0.0};
		Smoothed m_output{0.0, 1e-4}; // dB
		bool m_fresh = true;          // nothing processed since the last reset: parameters apply at once
	};

	// Soft saturation: a tanh curve that the drive pushes the signal into. Half of the drive, in dB, stays as gain for
	// quiet signals.
	// ponytail: not oversampled, so a high drive aliases on bright material; oversample here if that is ever heard.
	class Saturator
	{
	public:
		enum Parameter : uint8_t
		{
			Drive, // dB, 0 to 24
		};

		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		Smoothed m_drive{0.0, 1e-4}; // dB
		bool m_fresh = true;         // nothing processed since the last reset: parameters apply at once
	};

	// Lowers what is above its frequency while that gets loud, so that sibilants come down and the rest of the voice
	// stays as it is: a high shelf whose gain is the reduction a compressor makes of the high band. Without a reduction
	// the signal passes as it came in.
	class DeEsser
	{
	public:
		enum Parameter : uint8_t
		{
			Frequency, // Hz, 1000 to 16000
			Threshold, // dB, -60 to 0
			Ratio,     // 1 to 20
		};

		DeEsser();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		static constexpr uint64_t g_designInterval = 16; // frames, counted from the last reset

		void design() noexcept; // the detector's filter

		double m_sampleRate = 48000.0;
		Smoothed m_octaves; // log2 of the frequency
		Biquad m_highPass;  // what the compressor hears
		Biquad m_shelf;
		std::array<BiquadState, g_maxChannels> m_highStates{};
		std::array<BiquadState, g_maxChannels> m_shelfStates{};
		Compressor m_compressor;
		uint64_t m_frame = 0; // frames processed since the last reset
		bool m_fresh = true;  // nothing processed since the last reset: parameters apply at once
	};

	// A core as a section of a chain. It fades in and out as it is switched, costs nothing while it is off, and starts
	// anew when it comes back.
	template <typename Core> class ChainSection
	{
	public:
		void prepare(double sampleRate, uint32_t maxFrames)
		{
			core.prepare(sampleRate, maxFrames);
			m_amount.setTime(g_smoothingSeconds, sampleRate);
			reset();
		}
		void reset() noexcept
		{
			core.reset();
			m_amount.finish();
		}

		void setOn(bool on, bool glide) noexcept
		{
			m_on = on;
			update(glide);
		}
		// How much of it is heard while it is on: the share of the processed signal for insert, the gain for send.
		void setLevel(double level, bool glide) noexcept
		{
			m_level = level;
			update(glide);
		}
		bool on() const { return m_on; }

		// Processes the audio's first frames in place. scratch: a buffer of as many frames per channel.
		void insert(float* const* audio, float* const* scratch, int channels, uint32_t frames) noexcept
		{
			if (off())
				return;
			const bool blend = !m_amount.settled() || m_amount.value() != 1.0;
			if (blend)
				copy(audio, scratch, channels, frames);
			core.process(audio, channels, 0, frames);
			if (!blend)
				return;
			for (uint32_t i = 0; i < frames; ++i)
			{
				const double amount = m_amount.next();
				if (amount == 1.0)
					continue;
				for (int c = 0; c < channels; ++c)
				{
					const double dry = scratch[c][i];
					audio[c][i] = flushDenormal(static_cast<float>(dry + ((audio[c][i] - dry) * amount)));
				}
			}
		}

		// Adds what the core makes of the audio to it, on the first two channels.
		void send(float* const* audio, float* const* scratch, int channels, uint32_t frames) noexcept
		{
			if (off())
				return;
			const int count = channels < 2 ? channels : 2;
			copy(audio, scratch, count, frames);
			core.process(scratch, count, 0, frames);
			for (uint32_t i = 0; i < frames; ++i)
			{
				const auto level = static_cast<float>(m_amount.next());
				for (int c = 0; c < count; ++c)
					audio[c][i] = flushDenormal(audio[c][i] + (scratch[c][i] * level));
			}
		}

		Core core;

	private:
		bool off() const { return m_amount.settled() && m_amount.value() == 0.0; }
		void update(bool glide) noexcept
		{
			const double target = m_on ? m_level : 0.0;
			if (off() && target != 0.0)
				core.reset(); // what it held when it went off is long past
			m_amount.set(target, glide);
		}
		static void copy(float* const* from, float* const* to, int channels, uint32_t frames) noexcept
		{
			for (int c = 0; c < channels; ++c)
				std::copy(from[c], from[c] + frames, to[c]);
		}

		bool m_on = true;
		double m_level = 1.0;
		Smoothed m_amount{1.0}; // the level while it is on, 0 while it is off
	};

	// What both chains have: an output gain, and buffers for their sections.
	class Chain
	{
	protected:
		void prepareChain(double sampleRate, uint32_t maxFrames);
		void setOutput(double db) noexcept;

		// Calls render(audio, frames) with the channels from begin on, in pieces of up to the prepared frames, then
		// applies the output gain.
		template <typename Render>
		void run(float* const* audio, int channels, uint32_t begin, uint32_t end, const Render& render) noexcept
		{
			const int count = channels < g_maxChannels ? channels : g_maxChannels;
			m_fresh = m_fresh && begin == end;
			while (begin < end && m_maxFrames > 0)
			{
				const uint32_t frames = end - begin < m_maxFrames ? end - begin : m_maxFrames;
				std::array<float*, g_maxChannels> piece{};
				for (int c = 0; c < count; ++c)
					piece[static_cast<size_t>(c)] = audio[c] + begin;
				render(piece.data(), count, frames);
				for (uint32_t i = 0; i < frames; ++i)
				{
					const double gain = m_output.next();
					if (gain == 1.0)
						continue;
					for (int c = 0; c < count; ++c)
						piece[static_cast<size_t>(c)][i] =
							flushDenormal(static_cast<float>(piece[static_cast<size_t>(c)][i] * gain));
				}
				begin += frames;
			}
		}

		void resetChain() noexcept
		{
			m_output.finish();
			m_fresh = true;
		}
		// Whether changes glide: once something was processed since the last reset.
		bool glides() const { return !m_fresh; }
		float* const* scratch() const { return m_scratch.data(); }
		uint32_t maxFrames() const { return m_maxFrames; }

	private:
		uint32_t m_maxFrames = 0;
		std::vector<float> m_buffer;
		std::array<float*, g_maxChannels> m_scratch{}; // into m_buffer
		Smoothed m_output{1.0};                        // linear
		bool m_fresh = true;
	};

	// The drum chain: a transient shaper, a compressor, saturation, an equalizer with a low shelf, a bell and a high
	// shelf, and a second, usually hard compressor mixed with the signal (parallel compression). Every section can be
	// switched off; the mix is between the input and all of them.
	class DrumChain : private Chain
	{
	public:
		enum Parameter : uint8_t
		{
			Mix,    // %, 0 to 100
			Output, // dB, -24 to 24
			TransientOn,
			TransientAttack, // as TransientShaper's
			TransientSustain,
			CompressorOn,
			CompressorThreshold, // as Compressor's, from here to its makeup
			CompressorRatio,
			CompressorAttack,
			CompressorRelease,
			CompressorMakeup,
			SaturationOn,
			SaturationDrive, // as Saturator's
			EqOn,
			LowFrequency, // as Equalizer's bands', from here to HighGain
			LowGain,
			MidFrequency,
			MidGain,
			MidQ,
			HighFrequency,
			HighGain,
			ParallelOn,
			ParallelMix,       // %, 0 to 100: how much of the parallel compressor is heard
			ParallelThreshold, // as Compressor's, from here to its makeup
			ParallelRatio,
			ParallelAttack,
			ParallelRelease,
			ParallelMakeup,
		};

		DrumChain();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		ChainSection<TransientShaper> m_transient;
		ChainSection<Compressor> m_compressor;
		ChainSection<Saturator> m_saturation;
		ChainSection<Equalizer> m_eq;
		ChainSection<Compressor> m_parallel;
		Smoothed m_mix{1.0};
		std::vector<float> m_input; // the chain's input, for the mix
	};

	// The voice chain: a low cut, a de-esser, a compressor, an equalizer as the drum chain's, saturation, and sends to
	// a short delay and then, with its echoes, to a reverb. Every section can be switched off.
	class VoiceChain : private Chain
	{
	public:
		enum Parameter : uint8_t
		{
			Output, // dB, -24 to 24
			LowCutOn,
			LowCutFrequency, // Hz, 20 to 20000; 12 dB per octave
			DeEsserOn,
			DeEsserFrequency, // as DeEsser's
			DeEsserThreshold,
			DeEsserRatio,
			CompressorOn,
			CompressorThreshold, // as Compressor's, from here to its makeup
			CompressorRatio,
			CompressorAttack,
			CompressorRelease,
			CompressorMakeup,
			EqOn,
			LowFrequency, // as Equalizer's bands', from here to HighGain
			LowGain,
			MidFrequency,
			MidGain,
			MidQ,
			HighFrequency,
			HighGain,
			SaturationOn,
			SaturationDrive, // as Saturator's
			DelayOn,
			DelayTime,     // ms, 1 to 1000
			DelayFeedback, // %, 0 to 90
			DelayLevel,    // dB, -60 to 0: the send's
			ReverbOn,
			ReverbDecay,    // s, 0.1 to 5
			ReverbPredelay, // ms, 0 to 200
			ReverbLevel,    // dB, -60 to 0: the send's
		};

		VoiceChain();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

		// How long the delay and the reverb sound after the input went quiet. [any thread] Computed when the parameters
		// change.
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void updateTail() noexcept;

		ChainSection<Equalizer> m_lowCut;
		ChainSection<DeEsser> m_deEsser;
		ChainSection<Compressor> m_compressor;
		ChainSection<Equalizer> m_eq;
		ChainSection<Saturator> m_saturation;
		ChainSection<Delay> m_delay;
		ChainSection<Reverb> m_reverb;
		std::atomic<uint32_t> m_tail{0}; // read by tail() on any thread
	};
}
