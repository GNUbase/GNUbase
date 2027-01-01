// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/analysis/fft.h"

#include <array>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

// Stretching and pitch-shifting on the spectrum (#1858, docs/time-stretch.md), for factors far beyond what Rubber Band
// keeps clean and for sounds that are meant to smear. TimeStretcher runs it for the presets spectral and smear.
namespace gnubase::engine::dsp
{
	struct SpectralSettings
	{
		double window = 100.0; // ms, rounded to a power of two of frames: longer is smoother, shorter keeps attacks
		double smear = 50.0;   // percent: how long the smear preset holds the spectrum; at 100 it freezes
	};

	inline constexpr double g_minSpectralWindow = 10.0;
	inline constexpr double g_maxSpectralWindow = 1000.0;

	// A phase vocoder: spectra of the input a window long, taken where the stretch puts them, go out a quarter of a
	// window apart. Without smearing, the partials (peaks of the spectrum) go on at their own frequencies and the bins
	// around keep their phases to them, so tones stay clean however slowly the input goes by. With smearing, magnitudes
	// decay slowly and phases are random (the same in all channels, and the same each time), so that nothing but the
	// color of the sound remains. The constructor allocates everything; what is noexcept is real-time safe. The same
	// input gives the same output, whatever blocks it comes in.
	class SpectralStretcher
	{
	public:
		SpectralStretcher(
			int channels, double sampleRate, size_t maxBlockFrames, bool smearing, const SpectralSettings& settings);

		// The ratio holds for the input processed from now on.
		void setRatio(double ratio) noexcept;
		void setPitch(double scale) noexcept { m_pitch = scale; }
		// Whether the spectral envelope stays where it is when the pitch shifts, and how far it shifts itself.
		void setFormants(bool preserve, double scale) noexcept
		{
			m_shapeFormants = preserve || scale != 1.0;
			m_formants = scale;
		}

		// Frames to feed before the first one, and output frames to drop.
		size_t startPad() const noexcept { return (m_size / 2) + m_hop; }
		size_t latency() const noexcept { return m_size / 2; }
		// Input frames needed for more output.
		size_t inputRequired() const noexcept;
		// After the final input the output goes on to the input's end, the latency included.
		void process(const float* const* input, size_t frames, bool final) noexcept;
		size_t available() const noexcept { return m_hop - m_read + (ready() * m_hop); }
		bool finished() const noexcept { return m_final && available() == 0; }
		size_t retrieve(float* const* output, size_t frames) noexcept;
		void reset() noexcept;

	private:
		struct Channel
		{
			std::vector<float> input;                 // from m_first on
			std::vector<double> output;               // the windows added up, from the hop going out on
			std::vector<std::complex<double>> before; // the last spectrum that went out
			std::vector<std::complex<double>> held;   // the spectrum the smear holds
		};

		double reach() const noexcept; // output frames that the input is enough for, from the next window on
		size_t ready() const noexcept; // windows that the input is enough for
		void settle() noexcept;        // goes as far as the input does at the current ratio
		void synthesize() noexcept;
		// The spectrum of a channel's window around the frame center.
		void analyze(const Channel& channel, int64_t center, std::vector<std::complex<double>>& spectrum) noexcept;
		void moveOn(Channel& channel) noexcept; // m_now and m_past to m_out: each partial goes on
		void smear(Channel& channel) noexcept;  // m_now to m_out
		// Shapes m_out, made of source, by the envelope of that.
		void shapeFormants(const std::vector<std::complex<double>>& source) noexcept;
		double random() noexcept;

		size_t m_size = 0;
		size_t m_hop = 0;
		analysis::Fft m_fft;
		std::vector<double> m_window;
		bool m_smearing = false;
		double m_hold = 0.0; // what remains of a held magnitude after a hop
		double m_ratio = 1.0;
		double m_pitch = 1.0;
		double m_formants = 1.0;
		bool m_shapeFormants = false;
		size_t m_envelopeReach = 1; // bins either way that make the spectral envelope

		std::vector<Channel> m_channels;
		std::vector<std::complex<double>> m_now;
		std::vector<std::complex<double>> m_past;
		std::vector<std::complex<double>> m_out;
		std::vector<double> m_magnitudes;
		std::vector<double> m_sums;
		std::vector<double> m_phases; // the smear's, one per bin
		std::vector<double> m_weight; // the windows' squares added up, as Channel::output
		int64_t m_first = 0;          // the input frame Channel::input starts at
		size_t m_stored = 0;          // frames in it
		double m_at = 0.0;            // the input frame the output has got to
		double m_due = 0.0;           // output frames until the next window
		size_t m_read = 0;            // frames of the current hop retrieved
		bool m_final = false;
		uint32_t m_random = 0;
	};
}
