// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dawproject/noteexpressions.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		using plugin::NoteExpression;

		// The step of a linear segment read as points: 1/64 of a beat, 8 ms at 120 BPM. A longer segment gets longer
		// steps rather than more than g_maxRampSteps.
		constexpr time::Ticks g_rampStep = time::g_ticksPerQuarter / 64;
		constexpr double g_maxRampSteps = 1024.0;

		// Times are cut here, far after the longest project's end, where cutAtLongest cuts them: ticks can't overflow.
		constexpr double g_farthest = 1e18;

		struct ExpressionType
		{
			NoteExpression expression;
			const char* name;
			const char* unit; // the one GNUbase writes, in which the value is the point's own
		};

		// Controllers have their number besides, so they aren't in the list. DAWproject has no type for vibrato and
		// expression, and GNUbase none for its formant and program change.
		constexpr std::array<ExpressionType, 8> g_types = {{
			{NoteExpression::Volume, "gain", "linear"},
			{NoteExpression::Pan, "pan", "normalized"},
			{NoteExpression::Tuning, "transpose", "semitones"},
			{NoteExpression::Brightness, "timbre", "normalized"},
			{NoteExpression::Pressure, "pressure", "normalized"},
			{NoteExpression::MidiPitchBend, "pitchBend", "normalized"},
			{NoteExpression::MidiAftertouch, "channelPressure", "normalized"},
			{NoteExpression::MidiPolyPressure, "polyPressure", "normalized"},
		}};
		constexpr const char* g_controllerType = "channelController";

		void writePoints(
			pugi::xml_node parent, const Note& note, const std::vector<const ExpressionPoint*>& points, const char* id)
		{
			const NoteExpression expression = points.front()->type;
			ExpressionType type{expression, g_controllerType, "normalized"};
			for (const ExpressionType& candidate : g_types)
				if (candidate.expression == expression)
					type = candidate;
			pugi::xml_node lane = parent.append_child("Points");
			lane.append_attribute("id") = id;
			lane.append_attribute("unit") = type.unit;
			pugi::xml_node target = lane.append_child("Target");
			target.append_attribute("expression") = type.name;
			if (expression >= NoteExpression::MidiPitchBend) // a MIDI message, on the note's channel
				target.append_attribute("channel") = note.channel;
			if (expression == NoteExpression::MidiPolyPressure)
				target.append_attribute("key") = note.pitch;
			if (expression >= NoteExpression::MidiControlFirst)
				target.append_attribute("controller") =
					static_cast<int>(expression) - static_cast<int>(NoteExpression::MidiControlFirst);
			for (const ExpressionPoint* point : points)
			{
				pugi::xml_node element = lane.append_child("RealPoint");
				element.append_attribute("time") =
					static_cast<double>(point->position) / static_cast<double>(time::g_ticksPerQuarter);
				element.append_attribute("value") = point->value;
				element.append_attribute("interpolation") = "hold";
			}
		}

		// The expression a Target names, or none for one that GNUbase doesn't have, or a MIDI message on another
		// channel or key than the note's, which the note's own expression can't play.
		std::optional<NoteExpression> expressionOf(const pugi::xml_node& target, const Note& note)
		{
			const std::string_view name = target.attribute("expression").as_string("");
			std::optional<NoteExpression> expression;
			if (name == g_controllerType)
			{
				const int number = target.attribute("controller").as_int(-1);
				if (number < 0 || number > 127)
					return std::nullopt;
				expression = static_cast<NoteExpression>(static_cast<int>(NoteExpression::MidiControlFirst) + number);
			}
			for (const ExpressionType& type : g_types)
				if (name == type.name)
					expression = type.expression;
			if (expression && *expression >= NoteExpression::MidiPitchBend &&
				(target.attribute("channel").as_int(note.channel) != note.channel ||
					target.attribute("key").as_int(note.pitch) != note.pitch))
				return std::nullopt;
			return expression;
		}

		// A value in a DAWproject unit as the expression's own, not clamped yet: NaN in a unit the expression can't
		// have. Without a unit it is in the one GNUbase writes.
		double valueIn(std::string_view unit, NoteExpression expression, double value)
		{
			constexpr double none = std::numeric_limits<double>::quiet_NaN();
			if (expression == NoteExpression::Tuning)
				return unit.empty() || unit == "semitones" || unit == "linear" ? value : none;
			if (unit == "percent")
				return value / 100.0;
			if (expression == NoteExpression::Volume && unit == "decibel")
				return std::pow(10.0, value / 20.0); // -inf is silence
			if (expression == NoteExpression::Pan && unit == "linear")
				return (value + 1.0) / 2.0; // -1 left to 1 right; normalized is 0 to 1
			return unit.empty() || unit == "linear" || unit == "normalized" ? value : none;
		}

		struct ReadPoint
		{
			time::Ticks position = 0;
			double value = 0.0;
			bool linear = false; // up to the next point
		};

		// Adds one expression's points: at each position its last one, before the note's start the value that holds or
		// arrives there, and linear segments as steps up to the note's end.
		void addPoints(std::vector<ReadPoint>& read, NoteExpression expression, time::Ticks length,
			std::vector<ExpressionPoint>& points, size_t& rampPoints)
		{
			std::stable_sort(read.begin(), read.end(),
				[](const ReadPoint& a, const ReadPoint& b) { return a.position < b.position; });
			for (size_t i = 0; i < read.size(); ++i)
			{
				const ReadPoint& point = read[i];
				const ReadPoint* const next = i + 1 < read.size() ? &read[i + 1] : nullptr;
				const time::Ticks from = std::max<time::Ticks>(point.position, 0);
				if (next != nullptr && next->position <= from)
					continue;
				if (next == nullptr || !point.linear || point.value == next->value)
				{
					points.push_back({expression, from, point.value});
					continue;
				}
				const double slope = (next->value - point.value) / static_cast<double>(next->position - point.position);
				const auto valueAt = [&point, slope](time::Ticks at)
				{ return point.value + (slope * static_cast<double>(at - point.position)); };
				points.push_back({expression, from, from == point.position ? point.value : valueAt(from)});
				const auto span = static_cast<double>(std::min(next->position, length) - from);
				const double steps = std::min(std::ceil(span / static_cast<double>(g_rampStep)), g_maxRampSteps);
				for (int step = 1; step < steps && rampPoints < g_maxRampPoints; ++step, ++rampPoints)
				{
					const time::Ticks at = from + std::llround(span * step / steps);
					points.push_back({expression, at, valueAt(at)});
				}
			}
		}
	}

	void writeNoteExpressions(pugi::xml_node element, const Note& note, const std::string& id)
	{
		std::map<NoteExpression, std::vector<const ExpressionPoint*>> lanes;
		for (const ExpressionPoint& point : note.expressions)
			if (point.position < note.length + note.releaseLength && point.type != NoteExpression::Vibrato &&
				point.type != NoteExpression::Expression)
				lanes[point.type].push_back(&point);
		if (lanes.empty())
			return;
		if (lanes.size() > 1)
		{
			element = element.append_child("Lanes");
			element.append_attribute("id") = id.c_str();
		}
		for (const auto& [expression, points] : lanes)
			writePoints(element, note, points, (id + "-" + std::to_string(static_cast<int>(expression))).c_str());
	}

	time::Ticks ticksAfter(const time::TempoMap& tempo, double start, double time, bool seconds)
	{
		if (!std::isfinite(time))
			return 0;
		const double ticks = seconds ? tempo.toTicksExact(tempo.toSecondsExact(start) + time) - start
									 : time * static_cast<double>(time::g_ticksPerQuarter);
		return std::llround(std::clamp(ticks, -g_farthest, g_farthest));
	}

	std::vector<ExpressionPoint> readNoteExpressions(const pugi::xml_node& element, const Note& note,
		const time::TempoMap& tempo, double start, bool seconds, size_t& rampPoints)
	{
		constexpr double missing = std::numeric_limits<double>::quiet_NaN();
		// Several timelines of one expression are one.
		std::map<NoteExpression, std::vector<ReadPoint>> read;
		// Elements to look into, each with the time unit that holds inside it.
		std::vector<std::pair<pugi::xml_node, bool>> open{{element, seconds}};
		while (!open.empty())
		{
			const auto [parent, unit] = open.back();
			open.pop_back();
			for (const pugi::xml_node child : parent.children())
			{
				const std::string_view name = child.name();
				if (name != "Lanes" && name != "Points")
					continue;
				const pugi::xml_attribute own = child.attribute("timeUnit");
				const bool inSeconds = own.empty() ? unit : std::string_view(own.as_string()) == "seconds";
				if (name == "Lanes")
				{
					open.emplace_back(child, inSeconds);
					continue;
				}
				const std::optional<NoteExpression> expression = expressionOf(child.child("Target"), note);
				if (!expression)
					continue;
				const auto [minimum, maximum] = expressionRange(*expression);
				const std::string_view valueUnit = child.attribute("unit").as_string("");
				for (const pugi::xml_node point : child.children("RealPoint"))
				{
					const double at = point.attribute("time").as_double(missing);
					const double value = valueIn(valueUnit, *expression, point.attribute("value").as_double(missing));
					if (std::isfinite(at) && std::isfinite(value))
						read[*expression].push_back(
							{ticksAfter(tempo, start, at, inSeconds), std::clamp(value, minimum, maximum),
								std::string_view(point.attribute("interpolation").as_string("hold")) == "linear"});
				}
			}
		}
		std::vector<ExpressionPoint> points;
		for (auto& [expression, lane] : read)
			addPoints(lane, expression, note.length, points, rampPoints);
		std::stable_sort(points.begin(), points.end(),
			[](const ExpressionPoint& a, const ExpressionPoint& b) { return a.position < b.position; });
		return points;
	}
}
