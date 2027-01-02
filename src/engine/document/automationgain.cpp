// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/automationgain.h"

#include "engine/document/rendersnapshot.h"
#include "engine/document/stripparameters.h"
#include "engine/dsp/dsp.h"

#include <algorithm>
#include <cmath>

namespace gnubase::engine
{
	bool playsAsGain(const AutomationTarget& target)
	{
		return target.type == AutomationTargetType::Volume || target.type == AutomationTargetType::SendLevel ||
			(target.type == AutomationTargetType::Strip && target.parameter == StripParameter::PreGain);
	}

	double playedValue(const AutomationTarget& target, double value)
	{
		if (target.type == AutomationTargetType::Volume || target.type == AutomationTargetType::SendLevel)
			return volumeGain(value);
		if (target.type == AutomationTargetType::Strip && target.parameter == StripParameter::PreGain)
			return dsp::dbToGain(value);
		return value;
	}

	double storedValue(const AutomationTarget& target, double played)
	{
		if (target.type == AutomationTargetType::Strip && target.parameter == StripParameter::PreGain)
		{
			const processors::ParameterInfo* info = findStripParameter(StripParameter::PreGain);
			return std::clamp(dsp::gainToDb(played), info->minimum, info->maximum);
		}
		return played <= 0.0 ? g_minChannelVolume : std::max(g_minChannelVolume, 20.0 * std::log10(played));
	}

	std::pair<double, double> playedRange(const AutomationTarget& target, double minimum, double maximum)
	{
		if (target.type == AutomationTargetType::Strip && target.parameter == StripParameter::PreGain)
			return {dsp::dbToGain(minimum), dsp::dbToGain(maximum)};
		return {0.0, volumeGain(maximum)}; // the fader and a send: from silence
	}
}
