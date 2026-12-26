// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <vector>

namespace gnubase::engine
{
	// What the strip's equalizer and its low and high cut do to the sound (reference manual pp. 473-481): the gain in
	// dB at each of the frequencies (Hz), of the bands and cuts that are on, from the coefficients that the strip
	// filters with at the sample rate. A bypassed equalizer's bands count as off. Not on the audio thread.
	std::vector<double> eqResponse(
		const ChannelSections& sections, double sampleRate, const std::vector<double>& frequencies);
}
