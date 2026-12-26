// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h" // g_minChannelVolume

namespace gnubase::engine
{
	// The scale of volume faders and send levels, which the engine and the UI share (ui/widgetutils.h): where a
	// level in dB is from the bottom, silence, to the top, the maximum, 0 to 1, and back. 0 dB is at three quarters,
	// and the scale is finest around it.
	inline constexpr double g_silence = g_minChannelVolume;
	double volumePosition(double decibels, double maximum);
	double volumeAt(double position, double maximum);
}
