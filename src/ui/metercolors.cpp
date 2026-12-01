// SPDX-License-Identifier: GPL-3.0-or-later
// The level meters' color handles (reference manual pp. 467-468, 1614; #2024, docs/features/metering.md): a scale's
// handles from the user setting meter.colorHandles, and the bar drawn as solid slices in their colors. The colors are
// the user's, picked in a color picker, so this file sets them as background-color (CLAUDE.md, UI conventions); the
// slices' shape, the scale, its marks and the peak's line stay in the style sheets.
#include "ui/metercolors.h"

#include "ui/widgetutils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		// Where the colors between two handles blend: the bar is a slice this high, in dB.
		constexpr float g_blendStep = 1.0F;

		using Rgb = std::array<int, 3>;

		// "#rrggbb" as its three channels, or nothing if that's not what the text is.
		std::optional<Rgb> parseColor(const std::string& text)
		{
			if (text.size() != 7 || text[0] != '#' ||
				text.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos)
				return std::nullopt;
			const auto channel = [&text](size_t at) { return std::stoi(text.substr(at, 2), nullptr, 16); };
			return Rgb{channel(1), channel(3), channel(5)};
		}

		std::string hex(const Rgb& color)
		{
			std::array<char, 8> text{};
			std::snprintf(text.data(), text.size(), "#%02x%02x%02x", color[0], color[1], color[2]);
			return text.data();
		}

		// The color a handle's level has between two handles: from the lower one's upper color to the higher one's
		// lower color, in proportion. A color that can't be read stays as the nearer handle has it.
		std::string blend(const std::string& from, const std::string& to, float fraction)
		{
			const std::optional<Rgb> lower = parseColor(from);
			const std::optional<Rgb> upper = parseColor(to);
			if (!lower || !upper)
				return fraction < 0.5F ? from : to;
			Rgb mixed{};
			for (size_t channel = 0; channel < mixed.size(); ++channel)
			{
				const auto start = static_cast<float>(lower->at(channel));
				const auto end = static_cast<float>(upper->at(channel));
				mixed[channel] = static_cast<int>(std::lround(start + ((end - start) * fraction)));
			}
			return hex(mixed);
		}

		// A bar of the meter, e.g. its level and the RMS level over it, without the slices of an earlier drawing.
		void emptyBar(Rml::Element& bar)
		{
			if (Rml::Element* slices = bar.QuerySelector(".meter-colors"))
				bar.RemoveChild(slices);
		}

		std::string percent(float fraction)
		{
			return widgets::format(fraction * 100.0F) + "%";
		}

		// A handle of the setting as JSON, if it is one that the setting's schema allows.
		bool readHandle(const engine::Json& entry, MeterColorHandle& handle)
		{
			if (!entry.is_object() || !entry.contains("level") || !entry.contains("lower") || !entry.contains("upper"))
				return false;
			const engine::Json& level = entry.at("level");
			if (!level.is_number())
				return false;
			const auto read = [&entry](const char* name) -> std::optional<std::string>
			{
				const engine::Json& color = entry.at(name);
				if (!color.is_string() || !parseColor(color.get<std::string>()))
					return std::nullopt;
				return color.get<std::string>();
			};
			const std::optional<std::string> lower = read("lower");
			const std::optional<std::string> upper = read("upper");
			if (!lower || !upper)
				return false;
			handle.level = level.get<float>();
			handle.lower = *lower;
			handle.upper = *upper;
			return true;
		}
	}

	std::vector<MeterColorHandle> meterHandles(const engine::Json& setting, const std::string& scale)
	{
		std::vector<MeterColorHandle> handles;
		if (!setting.is_object())
			return handles;
		const auto found = setting.find(scale);
		if (found == setting.end() || !found->is_array())
			return handles;
		for (const engine::Json& entry : *found)
		{
			MeterColorHandle handle;
			if (readHandle(entry, handle))
				handles.push_back(std::move(handle));
		}
		std::stable_sort(handles.begin(), handles.end(),
			[](const MeterColorHandle& left, const MeterColorHandle& right) { return left.level < right.level; });
		return handles;
	}

	std::string meterHandleText(const std::vector<MeterColorHandle>& handles)
	{
		std::string text;
		for (const MeterColorHandle& handle : handles)
		{
			if (!text.empty())
				text += ' ';
			text += widgets::format(handle.level) + ":" + handle.lower + ":" + handle.upper;
		}
		return text;
	}

	std::vector<MeterColorHandle> meterHandlesFromText(const std::string& text)
	{
		std::vector<MeterColorHandle> handles;
		size_t start = 0;
		while (start < text.size())
		{
			const size_t end = std::min(text.find(' ', start), text.size());
			const std::string part = text.substr(start, end - start);
			start = end + 1;
			const size_t first = part.find(':');
			const size_t second = first == std::string::npos ? std::string::npos : part.find(':', first + 1);
			if (second == std::string::npos)
				continue;
			MeterColorHandle handle;
			const std::optional<float> level = widgets::parse(part.substr(0, first));
			handle.lower = part.substr(first + 1, second - first - 1);
			handle.upper = part.substr(second + 1);
			if (!level || !parseColor(handle.lower) || !parseColor(handle.upper))
				continue;
			handle.level = *level;
			handles.push_back(std::move(handle));
		}
		std::stable_sort(handles.begin(), handles.end(),
			[](const MeterColorHandle& left, const MeterColorHandle& right) { return left.level < right.level; });
		return handles;
	}

	std::string meterHandleColor(const std::vector<MeterColorHandle>& handles, float level)
	{
		if (handles.empty())
			return {};
		if (level <= handles.front().level)
			return handles.front().lower;
		if (level >= handles.back().level)
			return handles.back().upper;
		for (size_t i = 0; i + 1 < handles.size(); ++i)
		{
			const MeterColorHandle& below = handles[i];
			const MeterColorHandle& above = handles[i + 1];
			if (level > above.level)
				continue;
			const float span = above.level - below.level;
			const float fraction = span > 0.0F ? (level - below.level) / span : 0.0F;
			return blend(below.upper, above.lower, fraction);
		}
		return handles.back().upper;
	}

	void sizeMeterColors(Rml::Element& meter)
	{
		// As tall as the meter, anchored at the bar's bottom, as the theme's fill is: a bar below the top then crops
		// the slices instead of squeezing them, so that the color at its top is the level it shows.
		const std::string height = widgets::format(meter.GetClientHeight()) + "px";
		for (const char* part : {".meter-level", ".meter-rms"})
		{
			Rml::Element* bar = meter.QuerySelector(part);
			Rml::Element* slices = bar != nullptr ? bar->QuerySelector(".meter-colors") : nullptr;
			if (slices != nullptr)
				slices->SetProperty("height", height);
		}
	}

	void drawMeterColors(Rml::Element& meter, const std::vector<MeterColorHandle>& handles)
	{
		std::vector<Rml::Element*> bars;
		for (const char* part : {".meter-level", ".meter-rms"})
			bars.push_back(meter.QuerySelector(part));
		bars.erase(std::remove(bars.begin(), bars.end(), nullptr), bars.end());
		for (Rml::Element* bar : bars)
			emptyBar(*bar);
		meter.SetClass("colored", !handles.empty());
		const float minimum = widgets::number(meter, "min", -60.0F);
		const float maximum = widgets::number(meter, "max", 6.0F);
		if (handles.empty() || bars.empty() || !(maximum > minimum))
			return;
		// The slices' edges: a decibel each, split at a handle's level, where the color steps if the handle's two
		// colors differ.
		std::vector<float> edges{minimum};
		const auto steps = static_cast<int>((maximum - minimum) / g_blendStep);
		for (int step = 1; step < steps; ++step)
			edges.push_back(minimum + (static_cast<float>(step) * g_blendStep));
		for (const MeterColorHandle& handle : handles)
			if (handle.level > minimum && handle.level < maximum)
				edges.push_back(handle.level);
		edges.push_back(maximum);
		std::sort(edges.begin(), edges.end());
		edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
		const float range = maximum - minimum;
		for (Rml::Element* bar : bars)
		{
			Rml::Element* slices = widgets::appendPart(*bar, "meter-colors");
			for (size_t i = 0; i + 1 < edges.size(); ++i)
			{
				const float low = edges[i];
				const float high = edges[i + 1];
				Rml::Element* slice = widgets::appendPart(*slices, "meter-color-slice");
				slice->SetProperty("bottom", percent((low - minimum) / range));
				slice->SetProperty("height", percent((high - low) / range));
				slice->SetProperty("background-color", meterHandleColor(handles, (low + high) / 2.0F));
			}
		}
		sizeMeterColors(meter);
	}
}
