// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/editorgrid.h"

#include "ui/canvas.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		constexpr float g_wholeHeight = 100000.0F; // dp: one lane down the whole display
		constexpr double g_rounding = 1e-9;        // lines exactly the minimum apart stay

		// The bar the ticks are in: its start and the next one's.
		std::pair<time::Ticks, time::Ticks> barAt(const time::SignatureMap& signatures, double ticks)
		{
			const int64_t bar = signatures.toBarsBeats(static_cast<time::Ticks>(std::floor(ticks))).bar;
			return {signatures.barStart(bar), signatures.barStart(bar + 1)};
		}

		void show(Rml::Element* element, const std::vector<std::vector<time::Ticks>>& lines, float height,
			std::pair<double, double> axis, const time::TempoMap* tempo)
		{
			auto* canvas = dynamic_cast<EventLanes*>(element);
			if (canvas == nullptr)
				return;
			for (const auto& [name, value] : {std::pair{"start", axis.first}, std::pair{"end", axis.second}})
				if (const std::string text = Rml::CreateString("%.17g", value);
					canvas->GetAttribute<Rml::String>(name, "") != text)
					canvas->SetAttribute(name, text);
			std::vector<EventLanes::Lane> lanes;
			lanes.reserve(lines.size());
			for (const std::vector<time::Ticks>& row : lines)
			{
				lanes.push_back({height, {}});
				lanes.back().events.reserve(row.size());
				for (const time::Ticks line : row)
				{
					const auto ticks = static_cast<double>(line);
					lanes.back().events.push_back({tempo != nullptr ? tempo->toSecondsExact(ticks) : ticks, 0.0});
				}
			}
			const std::vector<EventLanes::Lane>& shown = canvas->lanes();
			const auto sameSpan = [](const TimeSpan& a, const TimeSpan& b) { return a.start == b.start; };
			const auto sameLane = [&sameSpan](const EventLanes::Lane& a, const EventLanes::Lane& b)
			{
				return a.height == b.height &&
					std::equal(a.events.begin(), a.events.end(), b.events.begin(), b.events.end(), sameSpan);
			};
			if (!std::equal(lanes.begin(), lanes.end(), shown.begin(), shown.end(), sameLane))
				canvas->setLanes(std::move(lanes));
		}
	}

	time::Ticks gridLineBefore(const time::SignatureMap& signatures, double ticks, time::Ticks step)
	{
		const time::Ticks bar = barAt(signatures, ticks).first;
		return bar +
			(static_cast<time::Ticks>(std::floor((ticks - static_cast<double>(bar)) / static_cast<double>(step))) *
				step);
	}

	time::Ticks nearestGridLine(const time::SignatureMap& signatures, double ticks, time::Ticks step)
	{
		const time::Ticks before = gridLineBefore(signatures, ticks, step);
		const time::Ticks after = nextGridLine(signatures, before, step);
		return ticks - static_cast<double>(before) < static_cast<double>(after) - ticks ? before : after;
	}

	time::Ticks nextGridLine(const time::SignatureMap& signatures, time::Ticks line, time::Ticks step)
	{
		return std::min(line + step, barAt(signatures, static_cast<double>(line)).second);
	}

	EditorGrid editorGrid(const time::SignatureMap& signatures, time::Ticks from, time::Ticks to,
		const time::TempoMap* tempo, const std::vector<time::Ticks>& steps, double minimum)
	{
		EditorGrid grid;
		grid.steps.resize(steps.size());
		const auto at = [&](time::Ticks ticks) { return axisFraction(static_cast<double>(ticks), from, to, tempo); };
		const time::Ticks first = std::max<time::Ticks>(from, 0);
		const int64_t firstBar = signatures.toBarsBeats(first).bar;
		std::vector<time::Ticks> bars; // the starts from firstBar on
		int64_t bar = firstBar;
		for (time::Ticks start = signatures.barStart(bar); start <= to; start = signatures.barStart(++bar))
		{
			const time::Ticks end = signatures.barStart(bar + 1);
			const double place = at(start);
			bars.push_back(start);
			const time::Ticks beat = 4 * time::g_ticksPerQuarter / signatures.signatureAt(start).denominator;
			const auto fits = [&](time::Ticks step)
			{ return step > 0 && at(start + step) - place >= minimum - g_rounding; };
			const bool beats = fits(beat);
			const auto add = [&](time::Ticks step, bool offBeat, std::vector<time::Ticks>& lines)
			{
				// From the first of them in view: a bar can be much longer than the stretch shown.
				const time::Ticks skipped = std::max<time::Ticks>((first - start + step - 1) / step, 1);
				for (time::Ticks line = start + (skipped * step); line < end && line <= to; line += step)
					if (!offBeat || (line - start) % beat != 0)
						lines.push_back(line);
			};
			if (beats)
				add(beat, false, grid.beats);
			for (size_t i = 0; i < steps.size(); ++i)
				if (fits(steps[i]))
					add(steps[i], beats, grid.steps[i]);
		}
		// Every bar whose number is a multiple of the smallest power of two that leaves enough room.
		const auto count = static_cast<int64_t>(bars.size());
		bool close = true;
		for (int64_t every = 1; close; every *= 2)
		{
			close = false;
			grid.bars.clear();
			for (int64_t i = (every - (firstBar % every)) % every; i < count && !close; i += every)
			{
				const time::Ticks start = bars[static_cast<size_t>(i)];
				if (start < first)
					continue;
				close = !grid.bars.empty() && at(start) - at(grid.bars.back()) < minimum - g_rounding;
				grid.bars.push_back(start);
			}
		}
		return grid;
	}

	void emphasizeEditorGrid(EditorGrid& grid, const time::SignatureMap& signatures, const time::TempoMap& tempo,
		double sampleRate, const engine::metronome::PatternTable& patterns)
	{
		using Accents = std::array<std::vector<time::Ticks>, 4>;
		grid.accents = {};
		const size_t rows = std::max<size_t>(grid.steps.size(), 1);
		for (auto& accent : grid.accents)
			accent.resize(rows);
		const auto sampleOf = [&tempo, sampleRate](time::Ticks ticks) { return tempo.toSamples(ticks, sampleRate); };
		time::Samples first = 0;
		time::Samples last = 0;
		bool any = false;
		const auto include = [&](time::Ticks line)
		{
			const time::Samples sample = sampleOf(line);
			if (!any || sample < first)
				first = sample;
			if (!any || sample > last)
				last = sample;
			any = true;
		};
		for (const time::Ticks line : grid.bars)
			include(line);
		for (const time::Ticks line : grid.beats)
			include(line);
		for (const auto& row : grid.steps)
			for (const time::Ticks line : row)
				include(line);
		if (!any)
			return;
		std::map<time::Samples, int> clicks;
		const engine::metronome::ProjectTimeline timeline{tempo, signatures, sampleRate};
		engine::metronome::clicksIn(timeline, patterns, first, last + 1,
			[&clicks](time::Samples position, int accent) { clicks.emplace(position, accent); });
		const auto split = [&clicks, &sampleOf](std::vector<time::Ticks>& lines)
		{
			Accents accented;
			std::vector<time::Ticks> plain;
			for (const time::Ticks line : lines)
			{
				const auto click = clicks.find(sampleOf(line));
				if (click != clicks.end() && click->second >= 1 && click->second <= 4)
					accented.at(static_cast<size_t>(click->second - 1)).push_back(line);
				else
					plain.push_back(line);
			}
			lines = std::move(plain);
			return accented;
		};
		const Accents bars = split(grid.bars);
		const Accents beats = split(grid.beats);
		std::vector<Accents> steps(grid.steps.size());
		for (size_t row = 0; row < grid.steps.size(); ++row)
			steps[row] = split(grid.steps[row]);
		for (size_t accent = 0; accent < grid.accents.size(); ++accent)
			for (size_t row = 0; row < rows; ++row)
			{
				std::vector<time::Ticks>& lines = grid.accents[accent][row];
				lines.insert(lines.end(), bars[accent].begin(), bars[accent].end());
				lines.insert(lines.end(), beats[accent].begin(), beats[accent].end());
				if (row < steps.size())
					lines.insert(lines.end(), steps[row][accent].begin(), steps[row][accent].end());
				std::sort(lines.begin(), lines.end());
			}
	}

	void placeEditorGrid(
		Rml::Element& layer, const EditorGrid& grid, time::Ticks from, time::Ticks to, const time::TempoMap* tempo)
	{
		const auto unit = [tempo](time::Ticks ticks)
		{
			const auto exact = static_cast<double>(ticks);
			return tempo != nullptr ? tempo->toSecondsExact(exact) : exact;
		};
		const std::pair<double, double> axis{unit(from), unit(to)};
		const float stepsHeight = grid.steps.size() > 1 ? grid.rowHeight : g_wholeHeight;
		show(layer.QuerySelector(".grid-steps"), grid.steps, stepsHeight, axis, tempo);
		show(layer.QuerySelector(".grid-beats"), {grid.beats}, g_wholeHeight, axis, tempo);
		show(layer.QuerySelector(".grid-bars"), {grid.bars}, g_wholeHeight, axis, tempo);
		for (size_t accent = 0; accent < grid.accents.size(); ++accent)
			show(layer.QuerySelector(".grid-accents.accent-" + std::to_string(accent + 1)), grid.accents[accent],
				stepsHeight, axis, tempo);
	}
}
