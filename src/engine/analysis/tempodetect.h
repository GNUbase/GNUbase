// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/analysis/fft.h"
#include "engine/analysis/onsets.h"

#include <array>
#include <complex>
#include <cstddef>
#include <vector>

// Tempo detection (#158, docs/features/tempo-detection.md): where the beats of rhythmic material are, from where its
// sounds start. It allocates and takes time in proportion to the material, so it runs on the command thread, never on
// audio threads.
namespace gnubase::engine::analysis
{
	// A sound's start, in seconds, and how strongly it stands out (any positive scale).
	struct Pulse
	{
		double time = 0.0;
		double weight = 1.0;
	};

	// Where sounds start in audio fed to it in blocks of interleaved frames, as pulses, seconds from its first frame:
	// the onsets of OnsetDetector weighed by their peaks, and where none is within 50 ms, those that only the spectrum
	// shows, such as a legato note of bowed strings (#1863): the peaks of its rise from bin to bin (spectral flux).
	class PulseDetector
	{
	public:
		PulseDetector(double sampleRate, int channels);

		void feed(const float* frames, size_t count);
		// The pulses of everything fed, in order.
		std::vector<Pulse> finish();

	private:
		void analyze(); // the flux of the next window

		double m_sampleRate = 0.0;
		size_t m_channels = 1;
		OnsetDetector m_onsets;
		size_t m_hop = 0;
		std::vector<double> m_window;
		Fft m_fft;
		std::vector<double> m_mono; // the audio not yet analyzed
		std::vector<std::complex<double>> m_bins;
		std::array<std::vector<double>, 2> m_levels; // the last two windows' compressed magnitudes
		std::vector<double> m_flux;                  // one per hop
	};

	// The beats of material length seconds long, in seconds, in order. The pulses make an onset envelope at 200 frames
	// per second; its autocorrelation around each half second, weighted towards 120 BPM, gives a beat period (40 to 240
	// BPM) that may change over time, and dynamic programming the beats, which may drift from it (beat tracking). A
	// beat near a pulse moves onto it. Empty for material with fewer than two beats. kept are beats that stay as they
	// are, in order, such as those up to one corrected by hand: the detection goes on after the last one, at the tempo
	// of the last few.
	std::vector<double> detectBeats(
		const std::vector<Pulse>& pulses, double length, const std::vector<double>& kept = {});

	// The beats factor times as fast (2: a beat between each two, 0.5 every other one), half a beat later with
	// offbeat, between the first and the last beat.
	std::vector<double> rescaleBeats(const std::vector<double>& beats, double factor, bool offbeat);

	// The beats at a steady tempo: on the straight line that fits them best.
	std::vector<double> smoothBeats(const std::vector<double>& beats);
}
