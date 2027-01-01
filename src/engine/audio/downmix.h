// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/channelformat.h"
#include "engine/dsp/biquad.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

// The parts of a downmix that a gain matrix cannot hold (reference manual pp. 834-835): the Lt/Rt matrix encoding of
// a 5.1 mix into stereo, its low-pass on the LFE channel and the 90-degree phase shift of the surround channels. The
// Control Room's monitor downmix (#191) and the format converter (#188) share them, so the two sound the same.
namespace gnubase::engine::downmix
{
	// Switching Lt/Rt encoding on sets the surround level to this (p. 835), which the user can still change.
	inline constexpr double g_ltRtSurroundLevel = -1.2;

	// The low-pass on the LFE channel (p. 834): a second-order Butterworth low-pass at 120 Hz, the band that the LFE
	// channel of a film mix carries.
	inline constexpr double g_lfeLowPassFrequency = 120.0;

	// The two branches of the 90-degree network that the phase shift turns the surround channels by (p. 834), a set of
	// first-order all passes each: their corners interleave from 70 Hz to 13 kHz, so that the surround channels stay
	// within ten degrees of 90 from the front ones between 150 Hz and 6 kHz, without adding a delay.
	inline constexpr std::array<double, 3> g_frontTurnCorners = {70.0, 950.0, 13000.0};
	inline constexpr std::array<double, 2> g_surroundTurnCorners = {260.0, 3400.0};
	// The sections of the longer branch, which a channel's states are laid out by.
	inline constexpr size_t g_turnSections = g_frontTurnCorners.size();

	// Whether a speaker is one of the surround channels: Ls, Rs and Cs. The side and top channels are not: they fold
	// into the front channels of their side instead.
	bool isSurroundSpeaker(Speaker speaker) noexcept;

	// The Lt/Rt matrix encoding of a 5.1 mix into stereo (p. 834): each surround channel plays in both outputs, the
	// left one negative in left and positive in right and the right one the other way around, so that a decoder finds
	// them by what lies in both with opposite signs, while the front channels stay as the plain fold leaves them:
	//   left = L + 0.707 C - a Ls - b Rs
	//   right = R + 0.707 C + b Ls + a Rs
	// The encoding's own gains are 1 and b / a, which the surround level scales: switching the encoding on sets that
	// level to g_ltRtSurroundLevel, which is a. gains[(to * sources) + from] is what conversionGains gives for the
	// pair; any pair but 5.1 into stereo keeps it as it is.
	void encodeLtRt(std::vector<float>& gains, ChannelFormat from, ChannelFormat to);

	// The filters of a downmix: the low-pass on its LFE channel and the phase shift's branches on its front and
	// surround channels, with the place of each channel of the format they filter.
	struct Filters
	{
		bool lowPass = false;
		bool phaseShift = false;
		dsp::Biquad lfeFilter;
		size_t lfe = 0;              // the LFE channel's place; the format's size while it has none
		std::vector<uint8_t> branch; // 1 for the surround channels' branch; empty without the phase shift
		std::vector<dsp::Biquad> front;
		std::vector<dsp::Biquad> surround;

		// Off the audio thread: builds the filters of a downmix from the format from, chained where the destination is
		// further away, for a low-pass and a phase shift that may be switched off. The places of the channels are the
		// from format's.
		void build(ChannelFormat from, double sampleRate, bool withLowPass, bool withPhaseShift);
		// The sections that a channel of the from format goes through.
		const std::vector<dsp::Biquad>& sectionsOf(size_t channel) const noexcept
		{
			return channel < branch.size() && branch[channel] != 0 ? surround : front;
		}
		// Whether any of the two runs.
		bool active() const noexcept { return lowPass || phaseShift; }
	};

	// The filters' states, which belong to a graph's audio and stay while what they filter stays: a graph built
	// during playback changes none of them, and states that started over would cut those channels to zero, a click.
	struct FilterStates
	{
		ChannelFormat format = ChannelFormat::None;
		double sampleRate = 0.0;
		bool lowPass = false;
		bool phaseShift = false;
		dsp::BiquadState lowPassed; // the LFE channel's
		// The channels through the phase shift's branches, by channel and section.
		std::array<dsp::BiquadState, g_maxFormatSpeakers * g_turnSections> states{};

		// Audio thread: starts the states over when the format, the sample rate or the filters changed.
		void settle(ChannelFormat from, double rate, const Filters& filters) noexcept;
		// Audio thread: one frame of a channel through the downmix's filters, as far as they apply to it: the LFE
		// channel's low-pass and the phase shift's branch.
		float filter(const Filters& filters, size_t channel, float sample) noexcept;
		// Audio thread, once per block: keeps the states from sliding into denormals while a channel is silent.
		void flush() noexcept;
	};
}
