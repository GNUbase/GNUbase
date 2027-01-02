// SPDX-License-Identifier: GPL-3.0-or-later
// The parameters whose decibels play as a linear gain (#187, docs/features/modulators.md): the fader's volume, a
// send's level and the strip's pre gain. Automation plays their curves as gains, and so does a modulator's depth,
// which moves the gain instead of the decibels; both come back to decibels for what a client shows and keeps.
#pragma once

#include "engine/document/document.h"

#include <utility>

namespace gnubase::engine
{
	// Whether a target's values are decibels that play as a linear gain: the fader's volume, a send's level and the
	// strip's pre gain (rendersnapshot.cpp's playedPoints plays all three as gains, and so does automationvalues.cpp).
	bool playsAsGain(const AutomationTarget& target);

	// A value as it plays: a gain target's decibels as the linear gain, another target's value as it is.
	double playedValue(const AutomationTarget& target, double value);

	// The decibels a played value stands for, as a gain target keeps them: the fader's and a send's silence at
	// g_minChannelVolume, the pre gain in the strip parameter's range.
	double storedValue(const AutomationTarget& target, double played);

	// The range a gain target's values play over, as linear gains, from its range in decibels: the fader and a send
	// from silence, 0, and the pre gain from its bottom (channelAutomation's lanes, automation.cpp).
	std::pair<double, double> playedRange(const AutomationTarget& target, double minimum, double maximum);
}
