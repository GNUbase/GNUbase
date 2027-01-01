// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <RmlUi/Core/Event.h>

#include <cmath>

// How far a mousescroll event turned the wheel, in lines.
namespace gnubase::ui
{
	// Along one axis: the larger of the two parts, down and to the right positive, since a trackpad's swipe sends
	// both at once.
	inline float wheelTurn(const Rml::Event& event)
	{
		const auto down = event.GetParameter<float>("wheel_delta_y", 0.0F);
		const auto across = event.GetParameter<float>("wheel_delta_x", 0.0F);
		return std::abs(across) > std::abs(down) ? across : down;
	}

	// Up and down only, or with Shift either way: macOS turns Shift and the wheel into a wheel across.
	inline float wheelLines(const Rml::Event& event)
	{
		return event.GetParameter<int>("shift_key", 0) != 0 ? wheelTurn(event)
															: event.GetParameter<float>("wheel_delta_y", 0.0F);
	}
}
