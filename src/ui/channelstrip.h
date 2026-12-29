// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/text.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <array>
#include <cstddef>
#include <string>

// The channel strip's Pre, Equalizer and Strip controls (reference manual pp. 473-489): their ranges, defaults and
// choices in one place, so that the mixer's sections and the inspector's show the same settings.
namespace gnubase::ui::channelstrip
{
	// A control's minimum and maximum, and the value its default attribute gives.
	struct Range
	{
		double minimum;
		double maximum;
		double fallback;
	};

	inline constexpr Range g_preGain{-24.0, 24.0, 0.0};
	inline constexpr Range g_lowCutFrequency{20.0, 20000.0, 20.0};
	inline constexpr Range g_highCutFrequency{50.0, 20000.0, 20000.0};
	inline constexpr Range g_eqGain{-24.0, 24.0, 0.0};
	inline constexpr std::array<double, 4> g_eqFrequencies{100.0, 500.0, 2000.0, 8000.0};
	inline constexpr std::array<double, 4> g_eqQs{0.71, 1.0, 1.0, 0.71};
	inline constexpr Range g_gateThreshold{-80.0, 0.0, -40.0};
	inline constexpr Range g_gateRange{-80.0, 0.0, -80.0};
	inline constexpr Range g_gateAttack{0.01, 100.0, 0.1};
	inline constexpr Range g_gateRelease{1.0, 4000.0, 100.0};
	inline constexpr Range g_compressorThreshold{-60.0, 0.0, -20.0};
	inline constexpr Range g_compressorRatio{1.0, 20.0, 4.0};
	inline constexpr Range g_compressorAttack{0.1, 100.0, 10.0};
	inline constexpr Range g_compressorRelease{10.0, 2000.0, 100.0};
	inline constexpr Range g_compressorMakeup{0.0, 24.0, 0.0};
	inline constexpr Range g_limiterThreshold{-30.0, 0.0, 0.0};
	inline constexpr Range g_limiterRelease{1.0, 1000.0, 50.0};

	inline Range eqFrequency(int band)
	{
		return {20.0, 20000.0, g_eqFrequencies.at(static_cast<size_t>(band - 1))};
	}

	inline Range eqQ(int band)
	{
		return {0.1, 12.0, g_eqQs.at(static_cast<size_t>(band - 1))};
	}

	// The choices of a section's drop-down list (reference manual pp. 474 and 480): a cut filter's slope, the type
	// of EQ band 1 or 4, or a send panner's mode.
	inline widgets::Options choices(const std::string& param)
	{
		if (text::endsWith(param, ".panner"))
			return {{"balance", "Balance"}, {"combined", "Combined"}};
		if (text::endsWith(param, ".slope"))
			return {{"6", "6 dB"}, {"12", "12 dB"}, {"24", "24 dB"}, {"36", "36 dB"}, {"48", "48 dB"}};
		if (param == "eq.bands.1.type")
			return {{"bell", "Parametric"}, {"lowShelf", "Low Shelf"}, {"lowCut", "Low Cut"}};
		if (param == "eq.bands.4.type")
			return {{"bell", "Parametric"}, {"highShelf", "High Shelf"}, {"highCut", "High Cut"}};
		return {};
	}

	// The same with the choices' texts from the string table (mixer strips and channel settings, #52).
	inline widgets::Options choices(const std::string& param, const StringTable& strings)
	{
		if (text::endsWith(param, ".panner"))
			return {
				{"balance", strings.text("channelStrip.balance")}, {"combined", strings.text("channelStrip.combined")}};
		if (text::endsWith(param, ".slope"))
			return {{"6", strings.text("channelStrip.db", {{"value", "6"}})},
				{"12", strings.text("channelStrip.db", {{"value", "12"}})},
				{"24", strings.text("channelStrip.db", {{"value", "24"}})},
				{"36", strings.text("channelStrip.db", {{"value", "36"}})},
				{"48", strings.text("channelStrip.db", {{"value", "48"}})}};
		if (param == "eq.bands.1.type")
			return {{"bell", strings.text("channelStrip.parametric")},
				{"lowShelf", strings.text("channelStrip.lowShelf")}, {"lowCut", strings.text("channelStrip.lowCut")}};
		if (param == "eq.bands.4.type")
			return {{"bell", strings.text("channelStrip.parametric")},
				{"highShelf", strings.text("channelStrip.highShelf")},
				{"highCut", strings.text("channelStrip.highCut")}};
		return {};
	}
}
