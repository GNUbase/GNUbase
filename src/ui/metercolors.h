// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <RmlUi/Core/Element.h>

#include <string>
#include <vector>

namespace gnubase::ui
{
	// A level meter's color handles (reference manual pp. 467-468, docs/features/metering.md): the level where the
	// meter changes its color, and the colors below it and above it as "#rrggbb". The user setting meter.colorHandles
	// has them per scale, and a scale without any draws the theme's meter fill.
	struct MeterColorHandle
	{
		float level = 0.0F;
		std::string lower;
		std::string upper;
	};

	// A scale's handles from the user setting meter.colorHandles, sorted by level: none for a scale that nobody
	// edited, and nothing for a value that isn't what the setting's schema allows.
	std::vector<MeterColorHandle> meterHandles(const engine::Json& setting, const std::string& scale);

	// The handles as the <meter> element's handles attribute, and back: a level and its two colors each, separated
	// by spaces, e.g. "-6:#20c040:#e0c020 0:#e0c020:#d03030".
	std::string meterHandleText(const std::vector<MeterColorHandle>& handles);
	std::vector<MeterColorHandle> meterHandlesFromText(const std::string& text);

	// The color a scale's handles give a level, as "#rrggbb": below the lowest handle its lower color, above the
	// highest its upper color, and between two handles a blend from the lower one's upper color to the higher one's
	// lower color, so that a handle whose two colors are the same continues the one below it.
	std::string meterHandleColor(const std::vector<MeterColorHandle>& handles, float level);

	// Draws a <meter>'s bar as solid slices in the colors of its handles, each slice a div whose background-color is
	// the color of its part of the scale, a decibel high where the colors blend and split at a handle's level where
	// they step. Sets the class .colored on the meter, which hides the theme's fill. Without handles the bar keeps
	// the theme's fill and the class goes.
	void drawMeterColors(Rml::Element& meter, const std::vector<MeterColorHandle>& handles);

	// Makes the slices as tall as the meter, so that a bar below the top crops them instead of squeezing them: a
	// level then shows the colors up to its own height and no more. The meter calls it when it is laid out.
	void sizeMeterColors(Rml::Element& meter);
}
