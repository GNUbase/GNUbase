// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/logical.h"

#include "engine/midi/functions.h"
#include "engine/midi/midivalues.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr const char* g_types[] = {
			"note", "polyPressure", "controller", "program", "aftertouch", "pitchBend", "registered", "assignable"};
		constexpr const char* g_targets[] = {
			"position", "length", "subtype", "mainValue", "channel", "type", "secondaryValue", "property", "lastEvent"};
		constexpr const char* g_conditions[] = {"equal", "unequal", "bigger", "biggerOrEqual", "less", "lessOrEqual",
			"insideRange", "outsideRange", "insideBarRange", "outsideBarRange", "beforeCursor", "beyondCursor",
			"insideCycle", "outsideCycle", "insideTrackLoop", "exactlyMatchingCycle", "insideSelectedMarker",
			"noteIsEqualTo", "propertyIsSet", "propertyIsNotSet", "everyOther"};
		// The properties a property line tests (LogicalProperty).
		constexpr const char* g_properties[] = {"isMuted", "isQuantized", "hasArticulation", "hasExpression"};
		// The counters a last event line reads (LogicalCounter).
		constexpr const char* g_counters[] = {"eventCounter"};
		constexpr const char* g_timeBases[] = {"ticks", "seconds", "samples", "frames"};
		constexpr const char* g_joins[] = {"and", "or"};
		constexpr const char* g_functions[] = {
			"delete", "transform", "insert", "insertExclusive", "copy", "extractToTrack", "extractToLanes", "select"};
		constexpr const char* g_operations[] = {"add", "subtract", "multiplyBy", "divideBy", "roundBy", "setRandom",
			"setFixed", "setRelativeRandom", "useSubtype", "useMainValue", "mirror", "transposeToScale", "addLength",
			"moveToCursor"};

		template <size_t N> std::vector<std::string> names(const char* const (&list)[N])
		{
			return {std::begin(list), std::end(list)};
		}

		template <size_t N> int indexOf(const char* const (&list)[N], const std::string& name, const std::string& what)
		{
			for (size_t i = 0; i < N; ++i)
				if (name == list[i])
					return static_cast<int>(i);
			throw std::invalid_argument(what + " " + name + " is unknown");
		}

		double valueOf(const LogicalEvent& event, LogicalTarget target) noexcept
		{
			switch (target)
			{
			case LogicalTarget::Position:
				return event.position;
			case LogicalTarget::Length:
				return event.length;
			case LogicalTarget::Subtype:
				return event.subtype;
			case LogicalTarget::MainValue:
				return event.mainValue;
			case LogicalTarget::Channel:
				return event.channel;
			case LogicalTarget::Type:
				return static_cast<double>(event.type);
			case LogicalTarget::SecondaryValue:
				return event.secondaryValue;
			case LogicalTarget::Property:  // not asked: a property line is tested by hasProperty
			case LogicalTarget::LastEvent: // neither: a last event line reads the run's counter
				break;
			}
			return 0.0;
		}

		int floorMod(int value, int divisor)
		{
			const int result = value % divisor;
			return result < 0 ? result + divisor : result;
		}

		// Positions in project ticks, from logical ticks.
		constexpr double g_projectTicksPerLogicalTick =
			static_cast<double>(time::g_ticksPerQuarter) / g_logicalTicksPerQuarter;

		double seconds(double ticks, const LogicalPositionContext& context) noexcept
		{
			if (context.tempo == nullptr)
				return ticks;
			return context.tempo->toSecondsExact(ticks * g_projectTicksPerLogicalTick);
		}

		// Whether the event has the property a line names (reference manual pp. 1411, 1415): Property is Set and
		// Property is Not Set are the property target's only conditions.
		bool hasProperty(const LogicalEvent& event, double property) noexcept
		{
			if (property < 0 || property >= static_cast<double>(g_logicalProperties) ||
				property != std::floor(property))
				return false;
			return (event.properties & propertyBit(static_cast<LogicalProperty>(property))) != 0;
		}

		// Whether a last event line finds the event (reference manual pp. 1411, 1415): every x-th of the events that
		// reach the line in this run, which its counter counts from 1. Live input is in no run, so no line finds it.
		bool everyOther(uint64_t counter, double every) noexcept
		{
			if (counter == 0 || every < 1.0 || every != std::floor(every) || every > 1e15)
				return false;
			return counter % static_cast<uint64_t>(every) == 0;
		}

		bool test(const FilterLine& line, const LogicalEvent& event, const LogicalPositionContext& context,
			LogicalCounters* counters, size_t index) noexcept
		{
			const LogicalSpan span{event.position, event.length};
			if (line.target == LogicalTarget::Position)
				return matchesTime(line.condition, span, line.parameter1, line.parameter2, line.timeBase, context);
			if (line.target == LogicalTarget::Length)
				return matchesLength(line.condition, span, line.parameter1, line.parameter2, line.timeBase, context);
			if (line.target == LogicalTarget::Property)
				return hasProperty(event, line.parameter1) == (line.condition == LogicalCondition::PropertyIsSet);
			if (line.target == LogicalTarget::LastEvent)
			{
				// The line counts the event that reaches it, which is the one this test is about.
				const uint64_t counter = counters != nullptr ? counters->reached(index) : 0;
				return line.condition == LogicalCondition::EveryOther && everyOther(counter, line.parameter2);
			}
			const double value = valueOf(event, line.target);
			const double p1 = line.parameter1;
			switch (line.condition)
			{
			case LogicalCondition::Equal:
				return value == p1;
			case LogicalCondition::Unequal:
				return value != p1;
			case LogicalCondition::Bigger:
				return value > p1;
			case LogicalCondition::BiggerOrEqual:
				return value >= p1;
			case LogicalCondition::Less:
				return value < p1;
			case LogicalCondition::LessOrEqual:
				return value <= p1;
			case LogicalCondition::InsideRange:
				return value >= p1 && value <= line.parameter2;
			case LogicalCondition::OutsideRange:
				return value < p1 || value > line.parameter2;
			case LogicalCondition::NoteIsEqualTo:
				return floorMod(static_cast<int>(std::lround(value)), 12) ==
					floorMod(static_cast<int>(std::lround(p1)), 12);
			default: // positions only
				return false;
			}
		}

		double apply(const ActionLine& action, const LogicalEvent& event, double value, LogicalRandom& random,
			double cursor) noexcept
		{
			const double p1 = action.parameter1;
			const double p2 = action.parameter2;
			const auto whole = [](double v) { return static_cast<int>(std::lround(v)); };
			switch (action.operation)
			{
			case LogicalOperation::Add:
				return value + p1;
			case LogicalOperation::Subtract:
				return value - p1;
			case LogicalOperation::MultiplyBy:
				return value * p1;
			case LogicalOperation::DivideBy:
				return p1 != 0.0 ? value / p1 : value;
			case LogicalOperation::RoundBy:
				return p1 != 0.0 ? std::round(value / p1) * p1 : value;
			case LogicalOperation::SetRandom:
				return random.between(whole(p1), whole(p2));
			case LogicalOperation::SetFixed:
				return p1;
			case LogicalOperation::SetRelativeRandom:
				return value + random.between(whole(p1), whole(p2));
			case LogicalOperation::UseSubtype:
				return event.subtype;
			case LogicalOperation::UseMainValue:
				return event.mainValue;
			case LogicalOperation::Mirror:
				return (2.0 * p1) - value;
			case LogicalOperation::TransposeToScale:
				return nearestInScale(whole(value), Scale{floorMod(whole(p1), 12), static_cast<ScaleType>(whole(p2))});
			case LogicalOperation::AddLength:
				return value + event.length;
			case LogicalOperation::MoveToCursor:
				return cursor;
			}
			return value;
		}

		// Positions and lengths stay finite, also after many multiplications, and fit the ticks they become.
		constexpr double g_maxLogicalTicks = 1e15;

		void set(LogicalEvent& event, LogicalTarget target, double value) noexcept
		{
			const int whole = static_cast<int>(std::lround(std::clamp(value, -1e9, 1e9)));
			const double ticks = std::clamp(value, -g_maxLogicalTicks, g_maxLogicalTicks);
			switch (target)
			{
			case LogicalTarget::Position:
				event.position = ticks;
				break;
			case LogicalTarget::Length:
				event.length = ticks;
				break;
			case LogicalTarget::Subtype:
				event.subtype = whole;
				break;
			case LogicalTarget::MainValue:
				event.mainValue = whole;
				break;
			case LogicalTarget::Channel:
				event.channel = whole;
				break;
			case LogicalTarget::Type:
				event.type = static_cast<LogicalType>(std::clamp(whole, 0, g_logicalTypes - 1));
				break;
			case LogicalTarget::SecondaryValue:
				event.secondaryValue = whole;
				break;
			case LogicalTarget::Property:  // not reached: actions refuse it
			case LogicalTarget::LastEvent: // neither: a last event line is a filter's
				break;
			}
		}

		bool isNumber(const Json& json)
		{
			return json.is_number();
		}

		double number(const Json& item, const char* key, const std::string& name)
		{
			const auto found = item.find(key);
			if (found == item.end())
				return 0.0;
			if (!isNumber(*found))
				throw std::invalid_argument(name + "." + key + " must be a number");
			const double value = found->get<double>();
			if (!std::isfinite(value) || std::abs(value) > 1e9)
				throw std::invalid_argument(name + "." + key + " is out of range");
			return value;
		}

		int brackets(const Json& item, const char* key, const std::string& name)
		{
			const double value = number(item, key, name);
			if (value != std::floor(value) || value < 0 || value > 3)
				throw std::invalid_argument(name + "." + key + " must be 0 to 3");
			return static_cast<int>(value);
		}

		std::string text(const Json& item, const char* key, const std::string& name, const char* fallback)
		{
			const auto found = item.find(key);
			if (found == item.end())
				return fallback;
			if (!found->is_string())
				throw std::invalid_argument(name + "." + key + " must be a string");
			return found->get<std::string>();
		}

		// A type, as its name.
		double typeValue(const Json& item, const char* key, const std::string& name)
		{
			const auto found = item.find(key);
			if (found == item.end() || !found->is_string())
				throw std::invalid_argument(name + "." + key + " must be an event type");
			return indexOf(g_types, found->get<std::string>(), "event type");
		}

		// A property, as its name.
		double propertyValue(const Json& item, const char* key, const std::string& name)
		{
			const auto found = item.find(key);
			if (found == item.end() || !found->is_string())
				throw std::invalid_argument(name + "." + key + " must be a property");
			const std::string& property = found->get<std::string>();
			for (size_t i = 0; i < g_logicalProperties; ++i)
				if (property == g_properties[i])
					return static_cast<double>(i);
			throw std::invalid_argument(property + " must be a property");
		}

		// A counter, as its name.
		double counterValue(const Json& item, const char* key, const std::string& name)
		{
			const auto found = item.find(key);
			if (found == item.end() || !found->is_string())
				throw std::invalid_argument(name + "." + key + " must be an event counter");
			return indexOf(g_counters, found->get<std::string>(), "event counter");
		}

		void requireObject(const Json& item, const std::string& name)
		{
			if (!item.is_object())
				throw std::invalid_argument(name + " must be an object");
		}

		FilterLine filterFromJson(const Json& item, const std::string& name)
		{
			requireObject(item, name);
			FilterLine line;
			line.open = brackets(item, "open", name);
			line.close = brackets(item, "close", name);
			line.target = static_cast<LogicalTarget>(indexOf(g_targets, text(item, "target", name, ""), "target"));
			line.condition =
				static_cast<LogicalCondition>(indexOf(g_conditions, text(item, "condition", name, ""), "condition"));
			line.join = static_cast<LogicalBool>(indexOf(g_joins, text(item, "join", name, "and"), "join"));
			if (line.target == LogicalTarget::Type)
			{
				if (line.condition != LogicalCondition::Equal && line.condition != LogicalCondition::Unequal)
					throw std::invalid_argument(name + ": type is either equal or unequal");
				line.parameter1 = typeValue(item, "parameter1", name);
			}
			else if (line.target == LogicalTarget::Property)
			{
				if (line.condition != LogicalCondition::PropertyIsSet &&
					line.condition != LogicalCondition::PropertyIsNotSet)
					throw std::invalid_argument(name + ": a property is either set or not set");
				line.parameter1 = propertyValue(item, "parameter1", name);
			}
			else if (line.target == LogicalTarget::LastEvent)
			{
				if (line.condition != LogicalCondition::EveryOther)
					throw std::invalid_argument(name + ": a last event is found by everyOther only");
				line.parameter1 = counterValue(item, "parameter1", name);
				line.parameter2 = number(item, "parameter2", name);
				if (line.parameter2 < 1.0 || line.parameter2 != std::floor(line.parameter2))
					throw std::invalid_argument(name + ".parameter2 must be a whole number of at least 1");
			}
			else
			{
				line.parameter1 = number(item, "parameter1", name);
				line.parameter2 = number(item, "parameter2", name);
			}
			if (line.condition == LogicalCondition::NoteIsEqualTo && line.target != LogicalTarget::Subtype)
				throw std::invalid_argument(name + ": noteIsEqualTo is for the subtype only");
			if ((line.condition == LogicalCondition::PropertyIsSet ||
					line.condition == LogicalCondition::PropertyIsNotSet) &&
				line.target != LogicalTarget::Property)
				throw std::invalid_argument(
					name + ": " + g_conditions[static_cast<size_t>(line.condition)] + " is for the property only");
			if (line.condition == LogicalCondition::EveryOther && line.target != LogicalTarget::LastEvent)
				throw std::invalid_argument(
					name + ": " + g_conditions[static_cast<size_t>(line.condition)] + " is for the last event only");
			if (needsTransport(line.condition) && line.target != LogicalTarget::Position)
				throw std::invalid_argument(
					name + ": " + g_conditions[static_cast<size_t>(line.condition)] + " is for the position only");
			line.timeBase =
				static_cast<LogicalTimeBase>(indexOf(g_timeBases, text(item, "timeBase", name, "ticks"), "time base"));
			if (line.timeBase != LogicalTimeBase::Ticks && line.target != LogicalTarget::Position &&
				line.target != LogicalTarget::Length)
				throw std::invalid_argument(name + ": the time base is for the position and the length only");
			return line;
		}

		ActionLine actionFromJson(const Json& item, const std::string& name)
		{
			requireObject(item, name);
			ActionLine action;
			action.target = static_cast<LogicalTarget>(indexOf(g_targets, text(item, "target", name, ""), "target"));
			if (action.target == LogicalTarget::Property)
				throw std::invalid_argument(name + ": the property is for a filter only");
			if (action.target == LogicalTarget::LastEvent)
				throw std::invalid_argument(name + ": the last event is for a filter only");
			action.operation =
				static_cast<LogicalOperation>(indexOf(g_operations, text(item, "operation", name, ""), "operation"));
			const auto only =
				[&](LogicalOperation operation, std::initializer_list<LogicalTarget> targets, const char* what)
			{
				if (action.operation == operation &&
					std::find(targets.begin(), targets.end(), action.target) == targets.end())
					throw std::invalid_argument(
						name + ": " + g_operations[static_cast<size_t>(operation)] + " is for the " + what + " only");
			};
			only(LogicalOperation::UseSubtype, {LogicalTarget::MainValue}, "main value");
			only(LogicalOperation::UseMainValue, {LogicalTarget::Subtype}, "subtype");
			only(LogicalOperation::TransposeToScale, {LogicalTarget::Subtype}, "subtype");
			only(
				LogicalOperation::Mirror, {LogicalTarget::Subtype, LogicalTarget::MainValue}, "subtype and main value");
			only(LogicalOperation::AddLength, {LogicalTarget::Position}, "position");
			only(LogicalOperation::MoveToCursor, {LogicalTarget::Position}, "position");
			if (action.target == LogicalTarget::Type)
			{
				if (action.operation != LogicalOperation::SetFixed)
					throw std::invalid_argument(name + ": the type can only be set to a fixed value");
				action.parameter1 = typeValue(item, "parameter1", name);
				return action;
			}
			// Move to Cursor sets the position to the cursor, so it has no parameters of its own.
			action.parameter1 =
				action.operation == LogicalOperation::MoveToCursor ? 0.0 : number(item, "parameter1", name);
			if (action.operation == LogicalOperation::TransposeToScale)
			{
				const std::optional<ScaleType> scale = scaleTypeFromName(text(item, "parameter2", name, ""));
				if (!scale)
					throw std::invalid_argument(name + ".parameter2 must be a scale type");
				action.parameter2 = static_cast<double>(*scale);
			}
			else if (action.operation != LogicalOperation::MoveToCursor)
			{
				action.parameter2 = number(item, "parameter2", name);
			}
			return action;
		}

		Json filterJson(const FilterLine& line)
		{
			const auto target = static_cast<size_t>(line.target);
			Json p1 = line.parameter1;
			if (line.target == LogicalTarget::Type)
				p1 = g_types[static_cast<size_t>(line.parameter1)];
			if (line.target == LogicalTarget::Property)
				p1 = g_properties[static_cast<size_t>(line.parameter1)];
			if (line.target == LogicalTarget::LastEvent)
				p1 = g_counters[static_cast<size_t>(line.parameter1)];
			return {{"open", line.open}, {"target", g_targets[target]},
				{"condition", g_conditions[static_cast<size_t>(line.condition)]}, {"parameter1", std::move(p1)},
				{"parameter2", line.parameter2}, {"close", line.close},
				{"join", g_joins[static_cast<size_t>(line.join)]},
				{"timeBase", g_timeBases[static_cast<size_t>(line.timeBase)]}};
		}

		Json actionJson(const ActionLine& action)
		{
			Json p1 = action.parameter1;
			Json p2 = action.parameter2;
			if (action.target == LogicalTarget::Type)
				p1 = g_types[static_cast<size_t>(action.parameter1)];
			if (action.operation == LogicalOperation::TransposeToScale)
				p2 = scaleTypeName(static_cast<ScaleType>(action.parameter2));
			return {{"target", g_targets[static_cast<size_t>(action.target)]},
				{"operation", g_operations[static_cast<size_t>(action.operation)]}, {"parameter1", std::move(p1)},
				{"parameter2", std::move(p2)}};
		}

		// Builders for the factory presets.
		FilterLine is(LogicalType type, LogicalBool join = LogicalBool::And)
		{
			return {0, LogicalTarget::Type, LogicalCondition::Equal, static_cast<double>(type), 0.0, 0, join};
		}

		FilterLine where(LogicalTarget target, LogicalCondition condition, double p1, double p2 = 0.0)
		{
			return {0, target, condition, p1, p2, 0, LogicalBool::And};
		}

		ActionLine change(LogicalTarget target, LogicalOperation operation, double p1, double p2 = 0.0)
		{
			return {target, operation, p1, p2};
		}
	}

	bool operator==(const FilterLine& a, const FilterLine& b)
	{
		return std::tie(a.open, a.target, a.condition, a.parameter1, a.parameter2, a.close, a.join, a.timeBase) ==
			std::tie(b.open, b.target, b.condition, b.parameter1, b.parameter2, b.close, b.join, b.timeBase);
	}

	bool operator==(const ActionLine& a, const ActionLine& b)
	{
		return std::tie(a.target, a.operation, a.parameter1, a.parameter2) ==
			std::tie(b.target, b.operation, b.parameter1, b.parameter2);
	}

	bool operator==(const LogicalRules& a, const LogicalRules& b)
	{
		return a.filters == b.filters && a.function == b.function && a.actions == b.actions;
	}

	bool operator==(const InputTransformerModule& a, const InputTransformerModule& b)
	{
		return a.on == b.on && a.rules == b.rules;
	}

	bool operator==(const InputTransformer& a, const InputTransformer& b)
	{
		return a.mode == b.mode && a.modules == b.modules;
	}

	bool matches(const FilterLine* lines, size_t count, const LogicalEvent& event,
		const LogicalPositionContext& context, LogicalCounters* counters) noexcept
	{
		return evaluateLines(lines, count,
			[&event, &context, counters, lines](const FilterLine& line)
			{
				const auto index = static_cast<size_t>(&line - lines);
				return test(line, event, context, counters, index);
			});
	}

	double timeBaseValue(double ticks, LogicalTimeBase base, const LogicalPositionContext& context) noexcept
	{
		if (base == LogicalTimeBase::Ticks || context.tempo == nullptr)
			return ticks;
		const double at = seconds(ticks, context);
		switch (base)
		{
		case LogicalTimeBase::Seconds:
		case LogicalTimeBase::Ticks:
			break;
		case LogicalTimeBase::Samples:
			return at * context.sampleRate;
		case LogicalTimeBase::Frames:
			return at * context.framesPerSecond;
		}
		return at;
	}

	double inBarValue(double ticks, LogicalTimeBase base, const LogicalPositionContext& context) noexcept
	{
		if (context.signatures == nullptr)
			return timeBaseValue(ticks, base, context);
		const time::Ticks project = std::llround(ticks * g_projectTicksPerLogicalTick);
		const time::Ticks start = context.signatures->barStart(context.signatures->toBarsBeats(project).bar);
		const double barStart = static_cast<double>(start) / g_projectTicksPerLogicalTick;
		// The offset from the bar start, in the line's base: the two positions are in another base than ticks, so
		// their difference is not what converting the offset alone gives while a tempo ramp runs.
		return timeBaseValue(ticks, base, context) - timeBaseValue(barStart, base, context);
	}

	namespace
	{
		// A value in the line's base that a test compares: ticks are whole numbers, as the rule editor's positions
		// are, while the other bases keep it exact, which rounding a tick would move by up to half of one (25 samples
		// at 120 BPM, for an audio event between the grid's lines).
		double measure(double ticks, LogicalTimeBase base, const LogicalPositionContext& context) noexcept
		{
			const double value = timeBaseValue(ticks, base, context);
			return base == LogicalTimeBase::Ticks ? std::round(value) : value;
		}

		// The transport's positions, and so an element's, are whole project samples, as TempoMap::toSamples rounds
		// them: a cursor, a locator or a marker set on a position between two samples then still lies on it.
		double sampleAt(double ticks, const LogicalPositionContext& context) noexcept
		{
			return std::round(timeBaseValue(ticks, LogicalTimeBase::Samples, context));
		}

		// How deep into its bar a position lies, in the line's base, rounded where measure() rounds: the ticks base
		// has whole ticks.
		double inBarMeasure(double ticks, LogicalTimeBase base, const LogicalPositionContext& context) noexcept
		{
			const double offset = inBarValue(ticks, base, context);
			return base == LogicalTimeBase::Ticks ? std::round(offset) : offset;
		}

		// Whether two values in the line's base are the same: samples as whole numbers, which TempoMap::toSamples
		// rounds, and seconds and frames to within half a millisecond, which a position that a tempo map rounds to a
		// sample moves by.
		bool same(double value, double parameter, LogicalTimeBase base, const LogicalPositionContext& context) noexcept
		{
			if (base == LogicalTimeBase::Ticks)
				return value == parameter;
			if (base == LogicalTimeBase::Samples)
				return std::llround(value) == std::llround(parameter);
			const double tolerance = base == LogicalTimeBase::Frames ? 0.0005 * context.framesPerSecond : 0.0005;
			return std::fabs(value - parameter) <= tolerance;
		}

		// The conditions that compare a value with the line's parameters.
		bool compare(LogicalCondition condition, double value, double parameter1, double parameter2,
			LogicalTimeBase base, const LogicalPositionContext& context) noexcept
		{
			switch (condition)
			{
			case LogicalCondition::Equal:
				return same(value, parameter1, base, context);
			case LogicalCondition::Unequal:
				return !same(value, parameter1, base, context);
			case LogicalCondition::Bigger:
				return value > parameter1;
			case LogicalCondition::BiggerOrEqual:
				return value >= parameter1;
			case LogicalCondition::Less:
				return value < parameter1;
			case LogicalCondition::LessOrEqual:
				return value <= parameter1;
			case LogicalCondition::InsideRange:
				return value >= parameter1 && value <= parameter2;
			case LogicalCondition::OutsideRange:
				return value < parameter1 || value > parameter2;
			default: // the positions' own conditions, which need the project
				return false;
			}
		}
	}

	bool matchesTime(LogicalCondition condition, const LogicalSpan& span, double parameter1, double parameter2,
		LogicalTimeBase timeBase, const LogicalPositionContext& context) noexcept
	{
		if (!needsTransport(condition))
			return compare(
				condition, measure(span.start, timeBase, context), parameter1, parameter2, timeBase, context);
		const double p1 = parameter1;
		const double p2 = parameter2;
		const double at = sampleAt(span.start, context);
		switch (condition)
		{
		case LogicalCondition::InsideBarRange:
		{
			const double bar = inBarMeasure(span.start, timeBase, context);
			return bar >= p1 && bar <= p2;
		}
		case LogicalCondition::OutsideBarRange:
		{
			const double bar = inBarMeasure(span.start, timeBase, context);
			return bar < p1 || bar > p2;
		}
		case LogicalCondition::BeforeCursor:
			return at < context.cursor;
		case LogicalCondition::BeyondCursor:
			return at > context.cursor;
		case LogicalCondition::InsideCycle:
			return at >= context.cycleStart && at < context.cycleEnd;
		case LogicalCondition::OutsideCycle:
			return at < context.cycleStart || at >= context.cycleEnd;
		case LogicalCondition::InsideTrackLoop:
			return context.trackLoop && at >= context.trackLoopStart && at < context.trackLoopEnd;
		case LogicalCondition::ExactlyMatchingCycle:
			// The element matches the cycle exactly: it starts where the cycle starts and ends where it ends.
			return at == context.cycleStart && sampleAt(span.start + span.length, context) == context.cycleEnd;
		case LogicalCondition::InsideSelectedMarker:
			return context.selectedMarker && at >= context.markerStart && at < context.markerEnd;
		default: // the values' own conditions, which compare() reads
			break;
		}
		return false;
	}

	bool matchesLength(LogicalCondition condition, const LogicalSpan& span, double parameter1, double parameter2,
		LogicalTimeBase timeBase, const LogicalPositionContext& context) noexcept
	{
		// A length converts from where the element starts: its end's value less its start's, not the value of the
		// length alone, which counts from the project's start and so misses a tempo change in between.
		const double value = timeBase == LogicalTimeBase::Ticks
			? std::round(span.length)
			: timeBaseValue(span.start + span.length, timeBase, context) - timeBaseValue(span.start, timeBase, context);
		return compare(condition, value, parameter1, parameter2, timeBase, context);
	}

	int LogicalRandom::between(int low, int high) noexcept
	{
		if (low > high)
			std::swap(low, high);
		// splitmix64
		uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
		z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
		z ^= z >> 31U;
		const auto range = static_cast<uint64_t>(static_cast<int64_t>(high) - low + 1);
		return static_cast<int>(low + static_cast<int64_t>(z % range));
	}

	uint64_t nextLogicalSeed() noexcept
	{
		// From a random start, so that each session's first Apply gives other values than the last one's did.
		static std::atomic<uint64_t> seeds{[]() noexcept
			{
				try
				{
					std::random_device device;
					return (uint64_t{device()} << 32U) ^ device();
				}
				catch (...)
				{
					return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
				}
			}()};
		return seeds.fetch_add(1, std::memory_order_relaxed);
	}

	bool transform(
		const ActionLine* actions, size_t count, LogicalEvent& event, LogicalRandom& random, double cursor) noexcept
	{
		const double position = event.position;
		const double length = event.length;
		for (size_t i = 0; i < count; ++i)
		{
			const ActionLine& action = actions[i];
			set(event, action.target, apply(action, event, valueOf(event, action.target), random, cursor));
		}
		const bool note = event.type == LogicalType::Note;
		if (note && (event.subtype < 0 || event.subtype > 127))
			return false;
		event.channel = std::clamp(event.channel, 1, 16);
		const bool parameter = isParameterType(event.type);
		event.subtype = std::clamp(event.subtype, 0, parameter ? 16383 : 127);
		event.mainValue = std::clamp(event.mainValue, 0, parameter ? 16383 : 127);
		event.secondaryValue = std::clamp(event.secondaryValue, 0, 127);
		// A note shorter than a tick stays as it is unless an action changed its length.
		if (event.position != position)
			event.position = std::max(event.position, 0.0);
		if (event.length != length)
			event.length = std::max(event.length, 1.0);
		return true;
	}

	void setLogicalValues(LogicalType type, uint16_t number, uint32_t value, LogicalEvent& event) noexcept
	{
		event.type = type;
		event.subtype = isParameterType(type) ? number : number % 128;
		event.mainValue = 0;
		switch (type)
		{
		case LogicalType::Controller:
		case LogicalType::PolyPressure:
			event.mainValue = controllerToMidi1(value);
			break;
		case LogicalType::Aftertouch:
			event.subtype = controllerToMidi1(value);
			break;
		case LogicalType::PitchBend:
		{
			const uint16_t bend = pitchBendToMidi1(value);
			event.subtype = static_cast<int>(bend & 0x7FU);
			event.mainValue = static_cast<int>(bend >> 7U);
			break;
		}
		case LogicalType::Registered:
		case LogicalType::Assignable:
			event.mainValue = static_cast<int>(scaleDown(value, 32, 14));
			break;
		case LogicalType::Program:
		case LogicalType::Note:
			break;
		}
	}

	void logicalValues(
		const LogicalEvent& changed, const LogicalEvent& original, uint16_t& number, uint32_t& value) noexcept
	{
		const bool sameType = changed.type == original.type;
		const bool subtypeSame = sameType && changed.subtype == original.subtype;
		const bool mainSame = sameType && changed.mainValue == original.mainValue;
		const auto main = static_cast<uint8_t>(changed.mainValue);
		const auto subtype = static_cast<uint8_t>(changed.subtype);
		number = subtype;
		switch (changed.type)
		{
		case LogicalType::Registered:
		case LogicalType::Assignable:
			number = static_cast<uint16_t>(changed.subtype);
			if (changed.mainValue != original.mainValue)
				value = scaleUp(static_cast<uint32_t>(changed.mainValue), 14, 32);
			break;
		case LogicalType::Controller:
		case LogicalType::PolyPressure:
			if (!mainSame)
				value = controllerFromMidi1(main);
			break;
		case LogicalType::Program:
			if (!sameType)
				value = 0xFFFFFFFFU; // no bank
			break;
		case LogicalType::Aftertouch:
			number = 0;
			if (!subtypeSame)
				value = controllerFromMidi1(subtype);
			break;
		case LogicalType::PitchBend:
			number = 0;
			if (!subtypeSame || !mainSame)
				value = pitchBendFromMidi1(static_cast<uint16_t>((main << 7U) | subtype));
			break;
		case LogicalType::Note:
			break;
		}
	}

	const char* toString(LogicalType type)
	{
		return g_types[static_cast<size_t>(type)];
	}

	const char* toString(LogicalFunction function)
	{
		return g_functions[static_cast<size_t>(function)];
	}

	Json toJson(const LogicalRules& rules)
	{
		Json filters = Json::array();
		for (const FilterLine& line : rules.filters)
			filters.push_back(filterJson(line));
		Json actions = Json::array();
		for (const ActionLine& action : rules.actions)
			actions.push_back(actionJson(action));
		return {
			{"filters", std::move(filters)}, {"function", toString(rules.function)}, {"actions", std::move(actions)}};
	}

	LogicalRules logicalRulesFromJson(const Json& json)
	{
		requireObject(json, "rules");
		const std::string problem = validate(json, logicalRulesSchema(), "rules");
		if (!problem.empty())
			throw std::invalid_argument(problem);
		LogicalRules rules;
		const Json filters = json.value("filters", Json::array());
		int depth = 0;
		for (size_t i = 0; i < filters.size(); ++i)
		{
			const FilterLine line = filterFromJson(filters[i], "rules.filters[" + std::to_string(i) + "]");
			depth += line.open;
			if (depth > g_maxLogicalBrackets)
				throw std::invalid_argument("rules.filters: brackets nest at most 3 deep");
			depth -= line.close;
			if (depth < 0)
				throw std::invalid_argument("rules.filters: a bracket closes that wasn't opened");
			rules.filters.push_back(line);
		}
		if (depth != 0)
			throw std::invalid_argument("rules.filters: a bracket is opened and not closed");
		rules.function = static_cast<LogicalFunction>(
			indexOf(g_functions, json.value("function", std::string("transform")), "function"));
		const Json actions = json.value("actions", Json::array());
		for (size_t i = 0; i < actions.size(); ++i)
			rules.actions.push_back(actionFromJson(actions[i], "rules.actions[" + std::to_string(i) + "]"));
		return rules;
	}

	Json logicalRulesSchema()
	{
		const Json number = {{"type", "number"}};
		const Json value = {{"type", {"number", "string"}}};
		const Json bracket = {{"type", "integer"}, {"minimum", 0}, {"maximum", 3}};
		const auto choice = [](std::vector<std::string> values) { return Json{{"type", "string"}, {"enum", values}}; };
		const Json filter = {{"type", "object"}, {"additionalProperties", false}, {"required", {"target", "condition"}},
			{"properties",
				{{"open", bracket}, {"target", choice(names(g_targets))}, {"condition", choice(names(g_conditions))},
					{"parameter1", value}, {"parameter2", number}, {"close", bracket}, {"join", choice(names(g_joins))},
					{"timeBase", choice(names(g_timeBases))}}}};
		const Json action = {{"type", "object"}, {"additionalProperties", false}, {"required", {"target", "operation"}},
			{"properties",
				{{"target", choice(names(g_targets))}, {"operation", choice(names(g_operations))},
					{"parameter1", value}, {"parameter2", value}}}};
		return {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"filters", {{"type", "array"}, {"items", filter}}}, {"function", choice(names(g_functions))},
					{"actions", {{"type", "array"}, {"items", action}}}}}};
	}

	const std::vector<LogicalPreset>& factoryLogicalPresets()
	{
		using T = LogicalTarget;
		using C = LogicalCondition;
		using O = LogicalOperation;
		using F = LogicalFunction;
		using Y = LogicalType;
		static const std::vector<LogicalPreset> presets = {
			{"Init", {}},
			{"Delete/Short notes", {{is(Y::Note), where(T::Length, C::Less, 60)}, F::Delete, {}}},
			{"Delete/Soft notes", {{is(Y::Note), where(T::MainValue, C::Less, 20)}, F::Delete, {}}},
			{"Delete/Controllers", {{is(Y::Controller)}, F::Delete, {}}},
			{"Delete/Aftertouch", {{is(Y::Aftertouch, LogicalBool::Or), is(Y::PolyPressure)}, F::Delete, {}}},
			{"Delete/Pitch bend", {{is(Y::PitchBend)}, F::Delete, {}}},
			{"Delete/Program changes", {{is(Y::Program)}, F::Delete, {}}},
			{"Transform/Octave up", {{is(Y::Note)}, F::Transform, {change(T::Subtype, O::Add, 12)}}},
			{"Transform/Octave down", {{is(Y::Note)}, F::Transform, {change(T::Subtype, O::Subtract, 12)}}},
			{"Transform/Mirror pitches around C3", {{is(Y::Note)}, F::Transform, {change(T::Subtype, O::Mirror, 60)}}},
			{"Transform/Fixed velocity 100", {{is(Y::Note)}, F::Transform, {change(T::MainValue, O::SetFixed, 100)}}},
			{"Transform/Velocity +10", {{is(Y::Note)}, F::Transform, {change(T::MainValue, O::Add, 10)}}},
			{"Transform/Velocity -10", {{is(Y::Note)}, F::Transform, {change(T::MainValue, O::Subtract, 10)}}},
			{"Transform/Invert velocities", {{is(Y::Note)}, F::Transform, {change(T::MainValue, O::Mirror, 64)}}},
			{"Transform/Humanize velocities",
				{{is(Y::Note)}, F::Transform, {change(T::MainValue, O::SetRelativeRandom, -10, 10)}}},
			{"Transform/Quantize starts to 1/16", {{}, F::Transform, {change(T::Position, O::RoundBy, 120)}}},
			{"Transform/All to channel 1", {{}, F::Transform, {change(T::Channel, O::SetFixed, 1)}}},
			{"Transform/Aftertouch to modulation",
				{{is(Y::Aftertouch)}, F::Transform,
					{change(T::MainValue, O::UseSubtype, 0), change(T::Subtype, O::SetFixed, 1),
						change(T::Type, O::SetFixed, static_cast<double>(Y::Controller))}}},
			{"Transform/Modulation to aftertouch",
				{{is(Y::Controller), where(T::Subtype, C::Equal, 1)}, F::Transform,
					{change(T::Subtype, O::UseMainValue, 0),
						change(T::Type, O::SetFixed, static_cast<double>(Y::Aftertouch))}}},
			{"Insert/Double an octave up", {{is(Y::Note)}, F::Insert, {change(T::Subtype, O::Add, 12)}}},
			{"Select/Notes above C3", {{is(Y::Note), where(T::Subtype, C::Bigger, 60)}, F::Select, {}}},
			{"Input/Split below C3 to channel 2",
				{{is(Y::Note), where(T::Subtype, C::Less, 60)}, F::Transform, {change(T::Channel, O::SetFixed, 2)}}},
			{"Input/Sustain pedal to bass drum",
				{{is(Y::Controller), where(T::Subtype, C::Equal, 64)}, F::Transform,
					{change(T::Subtype, O::SetFixed, 36), change(T::Type, O::SetFixed, static_cast<double>(Y::Note))}}},
		};
		return presets;
	}

	Json toJson(const InputTransformerModules& modules)
	{
		Json json = Json::array();
		for (const InputTransformerModule& module : modules)
			json.push_back({{"on", module.on}, {"rules", toJson(module.rules)}});
		return json;
	}

	InputTransformerModules inputTransformerModulesFromJson(const Json& json, InputTransformerModules base)
	{
		if (!json.is_array() || json.size() > g_inputTransformerModules)
			throw std::invalid_argument("modules must be an array of at most 4 modules");
		for (size_t i = 0; i < json.size(); ++i)
		{
			const std::string name = "modules[" + std::to_string(i) + "]";
			const Json& item = json[i];
			requireObject(item, name);
			for (const auto& [key, value] : item.items())
				if (key != "on" && key != "rules")
				{
					std::string message = name;
					message += " has no ";
					message += key;
					throw std::invalid_argument(message);
				}
			InputTransformerModule& module = base[i];
			if (item.contains("on"))
			{
				if (!item.at("on").is_boolean())
					throw std::invalid_argument(name + ".on must be a boolean");
				module.on = item.at("on").get<bool>();
			}
			if (item.contains("rules"))
			{
				LogicalRules rules;
				try
				{
					rules = logicalRulesFromJson(item.at("rules"));
				}
				catch (const std::invalid_argument& error)
				{
					throw std::invalid_argument(name + "." + error.what());
				}
				if (rules.function == LogicalFunction::Select)
					throw std::invalid_argument(name + ": input transformers don't select");
				if (makesNewPart(rules.function))
					throw std::invalid_argument(name + ": input transformers don't copy or extract");
				// Live events are in no part: they have no position or length, and no property.
				const auto timed = [](LogicalTarget target)
				{ return target == LogicalTarget::Position || target == LogicalTarget::Length; };
				if (std::any_of(rules.filters.begin(), rules.filters.end(),
						[&timed](const FilterLine& line) { return timed(line.target); }) ||
					std::any_of(rules.actions.begin(), rules.actions.end(),
						[&timed](const ActionLine& line) { return timed(line.target); }))
					throw std::invalid_argument(name + ": input transformers have no position or length");
				const auto property = [](LogicalTarget target) { return target == LogicalTarget::Property; };
				if (std::any_of(rules.filters.begin(), rules.filters.end(),
						[&property](const FilterLine& line) { return property(line.target); }))
					throw std::invalid_argument(name + ": input transformers have no properties");
				// Live input is in no run that a last event line could count.
				const auto counted = [](LogicalTarget target) { return target == LogicalTarget::LastEvent; };
				if (std::any_of(rules.filters.begin(), rules.filters.end(),
						[&counted](const FilterLine& line) { return counted(line.target); }))
					throw std::invalid_argument(name + ": input transformers have no event counter");
				module.rules = std::move(rules);
			}
		}
		return base;
	}

	Json toJson(const InputTransformer& transformer)
	{
		constexpr const char* modes[] = {"off", "track", "project"};
		return {{"mode", modes[static_cast<size_t>(transformer.mode)]}, {"modules", toJson(transformer.modules)}};
	}

	InputTransformer inputTransformerFromJson(const Json& json, InputTransformer base)
	{
		requireObject(json, "inputTransformer");
		for (const auto& [key, value] : json.items())
			if (key != "mode" && key != "modules")
				throw std::invalid_argument("inputTransformer has no " + key);
		if (json.contains("mode"))
		{
			constexpr const char* modes[] = {"off", "track", "project"};
			const Json& mode = json.at("mode");
			if (!mode.is_string())
				throw std::invalid_argument("inputTransformer.mode must be off, track or project");
			base.mode = static_cast<InputTransformerMode>(indexOf(modes, mode.get<std::string>(), "mode"));
		}
		if (json.contains("modules"))
			base.modules = inputTransformerModulesFromJson(json.at("modules"), base.modules);
		return base;
	}
}
