// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/downmix.h"

#include <algorithm>
#include <cmath>

namespace gnubase::engine::downmix
{
	namespace
	{
		size_t placeOf(ChannelFormat format, Speaker speaker)
		{
			const std::vector<Speaker>& layout = speakers(format);
			const auto found = std::find(layout.begin(), layout.end(), speaker);
			return found == layout.end() ? layout.size() : static_cast<size_t>(found - layout.begin());
		}
	}

	bool isSurroundSpeaker(Speaker speaker) noexcept
	{
		return speaker == Speaker::Ls || speaker == Speaker::Rs || speaker == Speaker::Cs;
	}

	void encodeLtRt(std::vector<float>& gains, ChannelFormat from, ChannelFormat to)
	{
		const size_t sources = speakers(from).size();
		const size_t rows = speakers(to).size();
		if (from != ChannelFormat::Surround51 || to != ChannelFormat::Stereo || gains.size() < rows * sources)
			return;
		const size_t left = placeOf(to, Speaker::L);
		const size_t right = placeOf(to, Speaker::R);
		const size_t leftSurround = placeOf(from, Speaker::Ls);
		const size_t rightSurround = placeOf(from, Speaker::Rs);
		const auto put = [&gains, sources, rows](size_t into, size_t outOf, double gain)
		{
			if (into < rows && outOf < sources)
				gains[(into * sources) + outOf] = static_cast<float>(gain);
		};
		const double a = std::sqrt(19.0 / 25.0); // -1.2 dB
		const double b = std::sqrt(6.0 / 25.0);
		put(left, leftSurround, -1.0);
		put(right, leftSurround, b / a);
		put(left, rightSurround, -b / a);
		put(right, rightSurround, 1.0);
	}

	void Filters::build(ChannelFormat from, double sampleRate, bool withLowPass, bool withPhaseShift)
	{
		const std::vector<Speaker>& layout = speakers(from);
		lfe = layout.size();
		for (size_t c = 0; c < layout.size(); ++c)
			if (layout[c] == Speaker::Lfe)
				lfe = c;
		lowPass = withLowPass && lfe < layout.size();
		if (lowPass)
			lfeFilter = dsp::Biquad::lowPass(sampleRate, g_lfeLowPassFrequency, std::sqrt(0.5));
		phaseShift = withPhaseShift && !layout.empty();
		if (!phaseShift)
			return;
		for (const double corner : g_frontTurnCorners)
			front.push_back(dsp::Biquad::allPass1(sampleRate, corner));
		for (const double corner : g_surroundTurnCorners)
			surround.push_back(dsp::Biquad::allPass1(sampleRate, corner));
		branch.assign(layout.size(), 0);
		for (size_t c = 0; c < layout.size(); ++c)
			branch[c] = isSurroundSpeaker(layout[c]) ? 1 : 0;
	}

	void FilterStates::settle(ChannelFormat from, double rate, const Filters& filters) noexcept
	{
		if (format == from && sampleRate == rate && lowPass == filters.lowPass && phaseShift == filters.phaseShift)
			return;
		*this = FilterStates{};
		format = from;
		sampleRate = rate;
		lowPass = filters.lowPass;
		phaseShift = filters.phaseShift;
	}

	float FilterStates::filter(const Filters& filters, size_t channel, float sample) noexcept
	{
		if (filters.lowPass && channel == filters.lfe)
			sample = static_cast<float>(lowPassed.process(filters.lfeFilter, sample));
		if (!filters.phaseShift || channel >= g_maxFormatSpeakers)
			return sample;
		const std::vector<dsp::Biquad>& sections = filters.sectionsOf(channel);
		for (size_t s = 0; s < sections.size() && s < g_turnSections; ++s)
			sample = static_cast<float>(states[(channel * g_turnSections) + s].process(sections[s], sample));
		return sample;
	}

	void FilterStates::flush() noexcept
	{
		lowPassed.flush();
		for (dsp::BiquadState& state : states)
			state.flush();
	}
}
