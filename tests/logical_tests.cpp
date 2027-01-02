// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/graph/events.h"
#include "engine/midi/logical.h"
#include "engine/midi/midivalues.h"
#include "engine/processors/midieffects.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using namespace gnubase::engine::midi;
using Catch::Matchers::ContainsSubstring;

namespace
{
	// 120 BPM at 48 kHz: a beat is 24000 samples. Project ticks per logical tick (480 to a quarter).
	constexpr int64_t g_beatTicks = 1720320;
	constexpr int64_t g_tick = g_beatTicks / 480;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	Json filter(const char* target, const char* condition, Json p1, double p2 = 0.0)
	{
		return {{"target", target}, {"condition", condition}, {"parameter1", std::move(p1)}, {"parameter2", p2}};
	}

	Json action(const char* target, const char* operation, Json p1 = 0, Json p2 = 0)
	{
		return {
			{"target", target}, {"operation", operation}, {"parameter1", std::move(p1)}, {"parameter2", std::move(p2)}};
	}

	Json rules(std::vector<Json> filters, const char* function, std::vector<Json> actions = {})
	{
		return {{"filters", Json(std::move(filters))}, {"function", function}, {"actions", Json(std::move(actions))}};
	}

	LogicalRules parsed(const Json& json)
	{
		return logicalRulesFromJson(json);
	}

	bool found(const Json& json, const LogicalEvent& event, LogicalCounters* counters = nullptr)
	{
		const LogicalRules r = parsed(json);
		return matches(r.filters.data(), r.filters.size(), event, {}, counters);
	}

	LogicalEvent note(int pitch, int velocity = 100, int channel = 1)
	{
		LogicalEvent event;
		event.type = LogicalType::Note;
		event.subtype = pitch;
		event.mainValue = velocity;
		event.channel = channel;
		event.length = 120;
		return event;
	}

	LogicalEvent cc(int number, int value, int channel = 1)
	{
		LogicalEvent event;
		event.type = LogicalType::Controller;
		event.subtype = number;
		event.mainValue = value;
		event.channel = channel;
		return event;
	}

	Json readJson(const std::filesystem::path& path)
	{
		std::ifstream in(path);
		return Json::parse(in);
	}
}

TEST_CASE("filter lines: conditions, and before or, and brackets", "[unit]")
{
	const Json isNote = filter("type", "equal", "note");
	CHECK(found(rules({}, "transform"), cc(1, 2))); // no filter finds everything
	CHECK(found(rules({isNote}, "transform"), note(60)));
	CHECK(!found(rules({isNote}, "transform"), cc(1, 2)));
	CHECK(found(rules({filter("type", "unequal", "note")}, "transform"), cc(1, 2)));

	const LogicalEvent c3 = note(60, 64, 2);
	CHECK(found(rules({filter("subtype", "equal", 60)}, "transform"), c3));
	CHECK(found(rules({filter("subtype", "unequal", 61)}, "transform"), c3));
	CHECK(found(rules({filter("mainValue", "bigger", 63)}, "transform"), c3));
	CHECK(!found(rules({filter("mainValue", "bigger", 64)}, "transform"), c3));
	CHECK(found(rules({filter("mainValue", "biggerOrEqual", 64)}, "transform"), c3));
	CHECK(found(rules({filter("channel", "less", 3)}, "transform"), c3));
	CHECK(found(rules({filter("channel", "lessOrEqual", 2)}, "transform"), c3));
	CHECK(found(rules({filter("subtype", "insideRange", 60, 72)}, "transform"), c3));
	CHECK(!found(rules({filter("subtype", "outsideRange", 60, 72)}, "transform"), c3));
	CHECK(found(rules({filter("length", "equal", 120)}, "transform"), c3));
	CHECK(found(rules({filter("subtype", "noteIsEqualTo", 0)}, "transform"), note(84)));
	CHECK(!found(rules({filter("subtype", "noteIsEqualTo", 0)}, "transform"), note(85)));

	// note and C3 or channel 2: (note and C3) or channel 2, so a controller on channel 2 is found.
	Json pitch = filter("subtype", "equal", 60);
	pitch["join"] = "or";
	const Json channel2 = filter("channel", "equal", 2);
	CHECK(found(rules({isNote, pitch, channel2}, "transform"), cc(60, 0, 2)));
	CHECK(!found(rules({isNote, pitch, channel2}, "transform"), cc(60, 0, 1)));
	// note and (C3 or channel 2): only notes.
	Json bracketed = pitch;
	bracketed["open"] = 1;
	Json closing = channel2;
	closing["close"] = 1;
	CHECK(!found(rules({isNote, bracketed, closing}, "transform"), cc(60, 0, 2)));
	CHECK(found(rules({isNote, bracketed, closing}, "transform"), note(61, 100, 2)));
	CHECK(found(rules({isNote, bracketed, closing}, "transform"), note(60, 100, 1)));
	CHECK(!found(rules({isNote, bracketed, closing}, "transform"), note(61, 100, 1)));
	// Nested: ((C3 or D3) and channel 1) or channel 3.
	Json c = filter("subtype", "equal", 60);
	c["open"] = 2;
	c["join"] = "or";
	Json d = filter("subtype", "equal", 62);
	d["close"] = 1;
	Json one = filter("channel", "equal", 1);
	one["close"] = 1;
	one["join"] = "or";
	const Json three = filter("channel", "equal", 3);
	const Json nested = rules({c, d, one, three}, "transform");
	CHECK(found(nested, note(62, 100, 1)));
	CHECK(!found(nested, note(62, 100, 2)));
	CHECK(found(nested, note(70, 100, 3)));
}

TEST_CASE("the property target finds the events that have a property set", "[unit]")
{
	// The properties the engine knows of an event (reference manual p. 1411), which a line finds with Property is Set
	// and Property is Not Set: the flags of a note or a controller in a part.
	const auto finds = [](const char* property, const LogicalEvent& event, bool set = true)
	{
		return found(
			rules({filter("property", set ? "propertyIsSet" : "propertyIsNotSet", property)}, "transform"), event);
	};
	const LogicalEvent plain = note(60);
	for (const char* property : {"isMuted", "isQuantized", "hasArticulation", "hasExpression"})
	{
		INFO(property);
		CHECK(!finds(property, plain));
		CHECK(finds(property, plain, false));
	}

	// A muted part mutes its events, a note's own Mute mutes that one, and a controller that quantizing moved is
	// quantized as a note that it moved is.
	LogicalEvent muted = note(60);
	muted.properties = propertyBit(LogicalProperty::IsMuted);
	CHECK(finds("isMuted", muted));
	CHECK(!finds("isMuted", muted, false));
	CHECK(!finds("isQuantized", muted));
	const LogicalEvent quantizedController = cc(64, 127);
	LogicalEvent moved = quantizedController;
	moved.properties = propertyBit(LogicalProperty::IsQuantized);
	CHECK(finds("isQuantized", moved));
	CHECK(!finds("hasArticulation", moved));
	CHECK(!finds("hasExpression", moved));

	// A note has both of its own, and a line that asks for one of two properties finds it with or.
	LogicalEvent played = note(60);
	played.properties = propertyBit(LogicalProperty::HasArticulation) | propertyBit(LogicalProperty::HasExpression);
	CHECK(finds("hasArticulation", played));
	CHECK(finds("hasExpression", played));
	CHECK(finds("isMuted", played, false));
	Json orLine = filter("property", "propertyIsSet", "hasExpression");
	orLine["join"] = "or";
	CHECK(found(rules({orLine, filter("property", "propertyIsSet", "isMuted")}, "transform"), played));
	CHECK(!found(rules({orLine, filter("property", "propertyIsSet", "isMuted")}, "transform"), plain));

	// The property's name is what its line shows, so it goes through JSON as the type does.
	const LogicalRules property = parsed(rules({filter("property", "propertyIsSet", "hasExpression")}, "transform"));
	REQUIRE(property.filters.size() == 1);
	CHECK(property.filters[0].target == LogicalTarget::Property);
	CHECK(static_cast<LogicalProperty>(property.filters[0].parameter1) == LogicalProperty::HasExpression);
	CHECK(toJson(property)["filters"][0]["parameter1"] == "hasExpression");
	CHECK(logicalRulesFromJson(toJson(property)) == property);
}

TEST_CASE("the last event target finds every x-th of the events the rules test", "[unit]")
{
	// A last event line reads a place in the run that the rules make, not a value of the event (reference manual
	// pp. 1411, 1415): Every Other Event finds the 2nd, the 4th and so on of the events that reach the line, and
	// eventCounter is the counter it reads. Live input is in no run, so a line finds none of it.
	const auto finds = [](uint64_t counter, double every)
	{
		LogicalCounters counters(1);
		for (uint64_t place = 1; place < counter; ++place)
			counters.reached(0);
		return found(rules({filter("lastEvent", "everyOther", "eventCounter", every)}, "transform"), note(60),
			counter == 0 ? nullptr : &counters);
	};
	CHECK(finds(1, 1));
	CHECK(finds(2, 1));
	CHECK(!finds(1, 2));
	CHECK(finds(2, 2));
	CHECK(!finds(3, 2));
	CHECK(finds(4, 2));
	CHECK(finds(3, 3));
	CHECK(!finds(4, 3));
	CHECK(!finds(0, 1)); // live input, which no run counts

	// The counter's name is what its line shows, as the property's is, and it goes through JSON.
	const LogicalRules lastEvent = parsed(rules({filter("lastEvent", "everyOther", "eventCounter", 2)}, "transform"));
	REQUIRE(lastEvent.filters.size() == 1);
	CHECK(lastEvent.filters[0].target == LogicalTarget::LastEvent);
	CHECK(static_cast<LogicalCounter>(lastEvent.filters[0].parameter1) == LogicalCounter::EventCounter);
	CHECK(lastEvent.filters[0].parameter2 == 2);
	CHECK(toJson(lastEvent)["filters"][0]["parameter1"] == "eventCounter");
	CHECK(logicalRulesFromJson(toJson(lastEvent)) == lastEvent);

	// The condition is the target's own, and the target has no other condition and no action.
	const auto refused = [](const Json& json, const std::string& message)
	{
		INFO(json.dump());
		CHECK_THROWS_WITH(logicalRulesFromJson(json), ContainsSubstring(message));
	};
	refused(rules({filter("subtype", "everyOther", 60)}, "transform"), "for the last event only");
	refused(rules({filter("lastEvent", "equal", "eventCounter")}, "transform"), "everyOther only");
	refused(rules({filter("lastEvent", "everyOther", "noteCounter", 2)}, "transform"), "noteCounter is unknown");
	refused(rules({filter("lastEvent", "everyOther", 1, 2)}, "transform"), "must be an event counter");
	refused(rules({filter("lastEvent", "everyOther", "eventCounter", 0)}, "transform"), "at least 1");
	refused(rules({filter("lastEvent", "everyOther", "eventCounter", 2.5)}, "transform"), "at least 1");
	refused(rules({}, "transform", {action("lastEvent", "setFixed", 2)}), "filter only");
}

TEST_CASE("a last event line counts only the events that reach it", "[unit]")
{
	// Each last event line has a counter of its own, and the lines before it in its And group let an event through or
	// stop it, the lines being read from left to right and stopping at the first one that doesn't hold
	// (docs/features/midi-rules.md, our reading: the manual doesn't say).
	const Json isNote = filter("type", "equal", "note");
	const Json everyOther = filter("lastEvent", "everyOther", "eventCounter", 2);
	const auto finds = [](const LogicalRules& parsed, LogicalCounters& counters, const LogicalEvent& event)
	{ return matches(parsed.filters.data(), parsed.filters.size(), event, {}, &counters); };

	SECTION("Type is Note and then every 2nd event counts the notes alone")
	{
		const LogicalRules noteFirst = parsed(rules({isNote, everyOther}, "delete"));
		LogicalCounters counters(noteFirst.filters.size());
		CHECK(!finds(noteFirst, counters, note(60))); // the first note
		CHECK(!finds(noteFirst, counters, cc(7, 64)));
		CHECK(finds(noteFirst, counters, note(62))); // the second note, the controller never reaching the line
		CHECK(!finds(noteFirst, counters, note(64)));
		CHECK(finds(noteFirst, counters, note(65)));
	}

	SECTION("a last event line before Type is Note counts every event")
	{
		const LogicalRules countFirst = parsed(rules({everyOther, isNote}, "delete"));
		LogicalCounters counters(countFirst.filters.size());
		CHECK(!finds(countFirst, counters, note(60)));
		CHECK(!finds(countFirst, counters, cc(7, 64))); // the second event, which goes for a controller
		CHECK(!finds(countFirst, counters, note(62)));
		CHECK(finds(countFirst, counters, note(64))); // the fourth event, a note
	}

	SECTION("in an Or each side counts on its own, also after one that holds")
	{
		Json first = isNote;
		first["join"] = "or";
		const LogicalRules eitherSide = parsed(rules({first, everyOther}, "delete"));
		LogicalCounters counters(eitherSide.filters.size());
		CHECK(finds(eitherSide, counters, note(60)));   // found by the note's side
		CHECK(finds(eitherSide, counters, cc(7, 64)));  // the second event
		CHECK(!finds(eitherSide, counters, cc(7, 65))); // the third: the notes count on the other side too
	}
}

TEST_CASE("positions and lengths in a time base, and the conditions that need the transport", "[unit]")
{
	// 120 BPM at 48 kHz: a quarter note is half a second, 24000 samples and half of 25 frames, so a tick of 480 to a
	// quarter note is 1/960 of a second, and the note at 480 is at half a second.
	const gnubase::time::TempoMap tempo{120.0};
	const gnubase::time::SignatureMap signatures{};
	LogicalPositionContext context;
	context.tempo = &tempo;
	context.signatures = &signatures;
	context.sampleRate = 48000.0;
	context.framesPerSecond = 25.0;
	const auto finds = [&context](const Json& json, const LogicalEvent& event)
	{
		const LogicalRules r = parsed(json);
		return matches(r.filters.data(), r.filters.size(), event, context);
	};
	const auto at = [](double position, double length = 120.0)
	{
		LogicalEvent event = note(60);
		event.position = position;
		event.length = length;
		return event;
	};
	const auto inBase = [](const char* condition, double p1, double p2, const char* base)
	{
		Json line = filter("position", condition, p1, p2);
		line["timeBase"] = base;
		return line;
	};

	SECTION("the parameters of a position are in the line's time base")
	{
		const LogicalEvent half = at(480);
		CHECK(finds(rules({filter("position", "equal", 480)}, "transform"), half));
		CHECK(finds(rules({inBase("equal", 0.5, 0.0, "seconds")}, "transform"), half));
		CHECK(finds(rules({inBase("equal", 24000, 0.0, "samples")}, "transform"), half));
		CHECK(finds(rules({inBase("equal", 12.5, 0.0, "frames")}, "transform"), half));
		CHECK(!finds(rules({inBase("equal", 480, 0.0, "seconds")}, "transform"), half));
		CHECK(finds(rules({inBase("insideRange", 0.25, 0.75, "seconds")}, "transform"), half));
		CHECK(!finds(rules({inBase("insideRange", 0.6, 0.75, "seconds")}, "transform"), half));
		// Lengths too, which are read in ticks of 480 to a quarter note unless the line says otherwise.
		Json length = filter("length", "equal", 0.0625);
		length["timeBase"] = "seconds";
		CHECK(finds(rules({length}, "transform"), at(0, 60)));
	}

	SECTION("bar ranges test how deep into its bar a position is")
	{
		// 4/4: the bar is 1920 ticks long, so the note at 1440 is on the fourth beat of the first bar.
		const LogicalEvent fourth = at(1440);
		CHECK(finds(rules({filter("position", "insideBarRange", 960, 1440)}, "transform"), fourth));
		CHECK(!finds(rules({filter("position", "insideBarRange", 0, 959)}, "transform"), fourth));
		CHECK(finds(rules({filter("position", "outsideBarRange", 0, 959)}, "transform"), fourth));
		// The next bar starts its zone anew.
		CHECK(finds(rules({filter("position", "insideBarRange", 960, 1440)}, "transform"), at(1440 + 1920)));
		// A signature change moves the bar lines: in 5/4 a bar is 2400 ticks long, so 2160 is its last beat.
		const gnubase::time::SignatureMap fiveFour{
			{gnubase::time::SignatureChange{0, gnubase::time::TimeSignature{5, 4}, {}}}};
		context.signatures = &fiveFour;
		CHECK(finds(rules({filter("position", "insideBarRange", 1920, 2400)}, "transform"), at(2160)));
		CHECK(!finds(rules({filter("position", "insideBarRange", 1920, 2400)}, "transform"), at(1200)));
		// The second bar's zone starts at its own start: 2400 + 2160 is as deep into it.
		CHECK(finds(rules({filter("position", "insideBarRange", 1920, 2400)}, "transform"), at(2400 + 2160)));
		context.signatures = &signatures;
	}

	SECTION("the cursor")
	{
		context.cursor = 24000.0; // half a second, where the note at 480 starts
		CHECK(finds(rules({filter("position", "beforeCursor", 0)}, "transform"), at(479)));
		CHECK(!finds(rules({filter("position", "beforeCursor", 0)}, "transform"), at(480)));
		CHECK(finds(rules({filter("position", "beyondCursor", 0)}, "transform"), at(481)));
		CHECK(!finds(rules({filter("position", "beyondCursor", 0)}, "transform"), at(480)));
	}

	SECTION("the locators")
	{
		context.cycleStart = 24000.0;
		context.cycleEnd = 48000.0;
		CHECK(finds(rules({filter("position", "insideCycle", 0)}, "transform"), at(480)));
		CHECK(!finds(rules({filter("position", "insideCycle", 0)}, "transform"), at(0)));
		CHECK(finds(rules({filter("position", "insideCycle", 0)}, "transform"), at(959))); // up to the right one
		CHECK(!finds(rules({filter("position", "insideCycle", 0)}, "transform"), at(960)));
		CHECK(finds(rules({filter("position", "outsideCycle", 0)}, "transform"), at(0)));
		CHECK(!finds(rules({filter("position", "outsideCycle", 0)}, "transform"), at(480)));
		// Exactly Matching Cycle wants the whole element in the cycle (reference manual pp. 1415, 1437): the note
		// from 480 to 600 lies in it, but the cycle runs to 960.
		CHECK(!finds(rules({filter("position", "exactlyMatchingCycle", 0)}, "transform"), at(480)));
		CHECK(finds(rules({filter("position", "exactlyMatchingCycle", 0)}, "transform"), at(480, 480)));
		CHECK(!finds(rules({filter("position", "exactlyMatchingCycle", 0)}, "transform"), at(481, 479)));
	}

	SECTION("a tempo whose positions fall between samples")
	{
		// 137 BPM at 48 kHz: a quarter note is 21021.8978 samples long, so the note at 480 lies at 21021.898, which a
		// cursor, both locators and a marker that sit there round to 21022, as TempoMap::toSamples does; its end,
		// 960, is at 42043.796, and 42044.
		const gnubase::time::TempoMap other{137.0};
		context.tempo = &other;
		context.cursor = 21022.0;
		context.cycleStart = 21022.0;
		context.cycleEnd = 42044.0;
		context.selectedMarker = true;
		context.markerStart = 21022.0;
		context.markerEnd = 42044.0;
		context.trackLoop = true;
		context.trackLoopStart = 21022.0;
		context.trackLoopEnd = 42044.0;
		const LogicalEvent beat = at(480, 480);
		CHECK(!finds(rules({filter("position", "beforeCursor", 0)}, "transform"), beat));
		CHECK(finds(rules({filter("position", "beforeCursor", 0)}, "transform"), at(0)));
		CHECK(finds(rules({filter("position", "beyondCursor", 0)}, "transform"), at(960)));
		CHECK(finds(rules({filter("position", "insideCycle", 0)}, "transform"), beat));
		CHECK(!finds(rules({filter("position", "insideCycle", 0)}, "transform"), at(960)));
		CHECK(finds(rules({filter("position", "outsideCycle", 0)}, "transform"), at(960)));
		CHECK(finds(rules({filter("position", "insideSelectedMarker", 0)}, "transform"), beat));
		CHECK(finds(rules({filter("position", "insideTrackLoop", 0)}, "transform"), beat));
		CHECK(finds(rules({filter("position", "exactlyMatchingCycle", 0)}, "transform"), beat));
		context.tempo = &tempo;
	}

	SECTION("a length converts from where the element starts")
	{
		// 120 BPM up to a bar in, then 60: the note at 1920 starts at 2 s, and a quarter note lasts a second there,
		// while a quarter note of its own lasts half a second. Converting the length alone would count from the
		// project's start.
		const gnubase::time::TempoMap slowing{
			{{0, 120.0, false}, {4 * static_cast<int64_t>(gnubase::time::g_ticksPerQuarter), 60.0, false}}};
		context.tempo = &slowing;
		Json seconds = filter("length", "equal", 1.0);
		seconds["timeBase"] = "seconds";
		CHECK(finds(rules({seconds}, "transform"), at(1920, 480)));
		CHECK(!finds(rules({seconds}, "transform"), at(0, 480)));
		Json samples = filter("length", "equal", 48000.0);
		samples["timeBase"] = "samples";
		CHECK(finds(rules({samples}, "transform"), at(1920, 480)));
		Json frames = filter("length", "equal", 25.0);
		frames["timeBase"] = "frames";
		CHECK(finds(rules({frames}, "transform"), at(1920, 480)));
		context.tempo = &tempo;
	}

	SECTION("equal reads samples as whole numbers and seconds and frames with a tolerance")
	{
		// A quarter note and a quarter of a tick, as an audio event between the grid's lines: 24012.5 samples and
		// 0.50026 seconds, which the editor and TempoMap::toSamples round.
		const LogicalEvent between = at(480.25);
		CHECK(finds(rules({inBase("equal", 24013, 0.0, "samples")}, "transform"), between));
		CHECK(finds(rules({inBase("unequal", 24012, 0.0, "samples")}, "transform"), between));
		CHECK(finds(rules({inBase("equal", 0.5, 0.0, "seconds")}, "transform"), between));
		CHECK(finds(rules({inBase("equal", 12.5, 0.0, "frames")}, "transform"), between));
		CHECK(!finds(rules({inBase("equal", 0.51, 0.0, "seconds")}, "transform"), between));
		// Ticks stay whole numbers, and a position that is one there is no other.
		CHECK(finds(rules({filter("position", "equal", 480)}, "transform"), between));
		CHECK(!finds(rules({filter("position", "unequal", 480)}, "transform"), between));
	}

	SECTION("the track loop and the selected cycle marker")
	{
		CHECK(!finds(rules({filter("position", "insideTrackLoop", 0)}, "transform"), at(480)));
		context.trackLoop = true;
		context.trackLoopStart = 24000.0;
		context.trackLoopEnd = 48000.0;
		CHECK(finds(rules({filter("position", "insideTrackLoop", 0)}, "transform"), at(480)));
		CHECK(!finds(rules({filter("position", "insideTrackLoop", 0)}, "transform"), at(0)));
		CHECK(!finds(rules({filter("position", "insideSelectedMarker", 0)}, "transform"), at(480)));
		context.selectedMarker = true;
		context.markerStart = 0.0;
		context.markerEnd = 24000.0;
		CHECK(finds(rules({filter("position", "insideSelectedMarker", 0)}, "transform"), at(0)));
		CHECK(!finds(rules({filter("position", "insideSelectedMarker", 0)}, "transform"), at(480)));
	}

	SECTION("a line keeps its time base and its condition in JSON")
	{
		const Json line = inBase("insideBarRange", 0, 480, "seconds");
		const LogicalRules parsedRules = logicalRulesFromJson(rules({line}, "transform"));
		REQUIRE(parsedRules.filters.size() == 1);
		CHECK(parsedRules.filters[0].timeBase == LogicalTimeBase::Seconds);
		CHECK(parsedRules.filters[0].condition == LogicalCondition::InsideBarRange);
		CHECK(logicalRulesFromJson(toJson(parsedRules)) == parsedRules);
		// The conditions that need the transport are for the position, and the time base for positions and lengths.
		const auto refused = [](const Json& json, const std::string& message)
		{
			INFO(json.dump());
			CHECK_THROWS_WITH(logicalRulesFromJson(json), ContainsSubstring(message));
		};
		refused(rules({filter("length", "beforeCursor", 0)}, "transform"), "position only");
		refused(rules({filter("channel", "insideCycle", 0)}, "transform"), "position only");
		Json subtype = filter("subtype", "equal", 60);
		subtype["timeBase"] = "seconds";
		refused(rules({subtype}, "transform"), "time base is for the position and the length only");
	}
}

TEST_CASE("actions: operations, ranges and repeatable random values", "[unit]")
{
	const auto changed =
		[](const std::vector<Json>& actions, LogicalEvent event, uint64_t seed = 0, double cursor = 0.0)
	{
		const LogicalRules r = parsed(rules({}, "transform", actions));
		LogicalRandom random{seed};
		const bool kept = transform(r.actions.data(), r.actions.size(), event, random, cursor);
		return std::make_pair(kept, event);
	};
	CHECK(changed({action("subtype", "add", 12)}, note(60)).second.subtype == 72);
	CHECK(changed({action("subtype", "subtract", 12)}, note(60)).second.subtype == 48);
	CHECK(changed({action("mainValue", "multiplyBy", 0.5)}, note(60, 100)).second.mainValue == 50);
	CHECK(changed({action("mainValue", "divideBy", 4)}, note(60, 100)).second.mainValue == 25);
	CHECK(changed({action("mainValue", "divideBy", 0)}, note(60, 100)).second.mainValue == 100);
	CHECK(changed({action("mainValue", "roundBy", 16)}, note(60, 100)).second.mainValue == 96);
	CHECK(changed({action("channel", "setFixed", 5)}, note(60)).second.channel == 5);
	CHECK(changed({action("mainValue", "useSubtype")}, note(60, 100)).second.mainValue == 60);
	CHECK(changed({action("subtype", "useMainValue")}, note(60, 100)).second.subtype == 100);
	CHECK(changed({action("subtype", "mirror", 60)}, note(64)).second.subtype == 56);
	CHECK(changed({action("subtype", "transposeToScale", 0, "major")}, note(61)).second.subtype == 60);
	CHECK(changed({action("subtype", "transposeToScale", 2, "major")}, note(60)).second.subtype == 59); // B or C#
	CHECK(changed({action("type", "setFixed", "aftertouch")}, cc(1, 5)).second.type == LogicalType::Aftertouch);
	LogicalEvent moved = note(60);
	moved.position = 480;
	CHECK(changed({action("position", "addLength")}, moved).second.position == 600);
	CHECK(changed({action("position", "roundBy", 120)}, moved).second.position == 480);
	// Move to Cursor sets the position to the cursor, whether it lies before or after the note, never before the start.
	CHECK(changed({action("position", "moveToCursor")}, moved, 0, 960).second.position == 960);
	CHECK(changed({action("position", "moveToCursor")}, moved, 0, 120).second.position == 120);
	CHECK(changed({action("position", "moveToCursor")}, moved, 0, -100).second.position == 0);
	CHECK(changed({action("position", "moveToCursor")}, moved).second.position == 0);

	// Ranges: pitches beyond MIDI's delete the note, other values stay in theirs.
	CHECK(!changed({action("subtype", "add", 12)}, note(120)).first);
	CHECK(changed({action("subtype", "add", 12)}, cc(120, 0)).second.subtype == 127);
	CHECK(changed({action("mainValue", "add", 100)}, note(60, 100)).second.mainValue == 127);
	CHECK(changed({action("channel", "add", 30)}, note(60)).second.channel == 16);
	CHECK(changed({action("length", "setFixed", -5)}, note(60)).second.length == 1);
	// A note shorter than a tick keeps its length unless an action changes it (#966).
	LogicalEvent tiny = note(60);
	tiny.length = 0.25;
	CHECK(changed({action("subtype", "add", 12)}, tiny).second.length == 0.25);
	CHECK(changed({action("length", "multiplyBy", 2)}, tiny).second.length == 1);
	// Positions and lengths stay finite, so that multiplying by 0 afterwards gives 0.
	const std::vector<Json> far(5, action("position", "multiplyBy", 1e9));
	const double farthest = changed(far, moved).second.position;
	CHECK(std::isfinite(farthest));
	CHECK(farthest > 1e12);
	std::vector<Json> back = far;
	back.push_back(action("position", "multiplyBy", 0));
	CHECK(changed(back, moved).second.position == 0);

	// The same seed gives the same values; they lie in the range given in either order.
	std::set<int> values;
	for (uint64_t seed = 0; seed < 200; ++seed)
	{
		const int value = changed({action("mainValue", "setRandom", 90, 80)}, note(60), seed).second.mainValue;
		CHECK(value == changed({action("mainValue", "setRandom", 80, 90)}, note(60), seed).second.mainValue);
		CHECK(value >= 80);
		CHECK(value <= 90);
		values.insert(value);
		const int relative =
			changed({action("mainValue", "setRelativeRandom", -3, 3)}, note(60, 50), seed).second.mainValue;
		CHECK(relative >= 47);
		CHECK(relative <= 53);
	}
	CHECK(values.size() == 11);
}

TEST_CASE("rules as JSON: every factory preset round-trips, and wrong rules are refused", "[unit]")
{
	std::set<std::string> names;
	for (const LogicalPreset& preset : factoryLogicalPresets())
	{
		INFO(preset.name);
		CHECK(names.insert(preset.name).second);
		const Json json = toJson(preset.rules);
		CHECK(logicalRulesFromJson(json) == preset.rules);
		CHECK(toJson(logicalRulesFromJson(json)) == json);
	}
	CHECK(names.count("Init") == 1);

	const auto refused = [](const Json& json, const std::string& message)
	{
		INFO(json.dump());
		CHECK_THROWS_WITH(logicalRulesFromJson(json), ContainsSubstring(message));
	};
	Json open = filter("subtype", "equal", 60);
	open["open"] = 1;
	refused(rules({open}, "transform"), "not closed");
	Json close = filter("subtype", "equal", 60);
	close["close"] = 1;
	refused(rules({close}, "transform"), "wasn't opened");
	// Up to three brackets nest (#966).
	Json three = filter("subtype", "equal", 60);
	three["open"] = 3;
	three["close"] = 3;
	CHECK_NOTHROW(logicalRulesFromJson(rules({three}, "transform")));
	Json outer = filter("subtype", "equal", 60);
	outer["open"] = 3;
	Json inner = filter("subtype", "equal", 61);
	inner["open"] = 1;
	inner["close"] = 1;
	Json last = filter("subtype", "equal", 62);
	last["close"] = 3;
	refused(rules({outer, inner, last}, "transform"), "at most 3 deep");
	refused(rules({filter("type", "bigger", "note")}, "transform"), "equal or unequal");
	refused(rules({filter("type", "equal", "chord")}, "transform"), "chord is unknown");
	refused(rules({filter("type", "equal", 3)}, "transform"), "event type");
	refused(rules({filter("mainValue", "noteIsEqualTo", 3)}, "transform"), "subtype only");
	refused(rules({filter("subtype", "equal", "C3")}, "transform"), "must be a number");
	refused(rules({}, "transform", {action("mainValue", "useMainValue")}), "subtype only");
	refused(rules({}, "transform", {action("subtype", "useSubtype")}), "main value only");
	refused(rules({}, "transform", {action("type", "add", 1)}), "fixed value");
	refused(rules({}, "transform", {action("subtype", "transposeToScale", 0, "nope")}), "scale type");
	refused(rules({}, "transform", {action("mainValue", "moveToCursor")}), "position only");
	// The property target tests whether a named property is set (reference manual pp. 1411, 1415).
	refused(rules({filter("property", "equal", "isSelected")}, "transform"), "set or not set");
	refused(rules({filter("property", "propertyIsSet", "isPlaying")}, "transform"), "isPlaying must be a property");
	refused(rules({filter("property", "propertyIsSet", 1)}, "transform"), "must be a property");
	refused(rules({}, "transform", {action("property", "add", "isMuted")}), "filter only");
	refused(rules({}, "shuffle"), "rules.function must be one of");
	refused(Json{{"filters", Json::array()}, {"extra", 1}}, "extra");
}

TEST_CASE("factory presets find the events they are meant for", "[unit]")
{
	const auto event = [](LogicalType type, int subtype = 0, int mainValue = 0, double length = 0.0)
	{
		LogicalEvent e;
		e.type = type;
		e.subtype = subtype;
		e.mainValue = mainValue;
		e.length = length;
		return e;
	};
	const auto finds = [](const std::string& name, const LogicalEvent& e)
	{
		for (const LogicalPreset& preset : factoryLogicalPresets())
			if (preset.name == name)
				return matches(preset.rules.filters.data(), preset.rules.filters.size(), e);
		INFO("no factory preset " << name);
		CHECK(false);
		return false;
	};
	using Y = LogicalType;
	CHECK(finds("Delete/Short notes", event(Y::Note, 60, 100, 30)));
	CHECK(!finds("Delete/Short notes", event(Y::Note, 60, 100, 60)));
	CHECK(finds("Delete/Soft notes", event(Y::Note, 60, 10)));
	CHECK(!finds("Delete/Soft notes", event(Y::Note, 60, 20)));
	CHECK(finds("Delete/Controllers", event(Y::Controller, 7, 100)));
	CHECK(finds("Delete/Aftertouch", event(Y::Aftertouch, 50)));
	CHECK(finds("Delete/Aftertouch", event(Y::PolyPressure, 60, 50)));
	CHECK(!finds("Delete/Aftertouch", event(Y::Controller, 1, 50)));
	CHECK(finds("Delete/Pitch bend", event(Y::PitchBend, 0, 64)));
	CHECK(finds("Delete/Program changes", event(Y::Program, 5)));
	CHECK(finds("Transform/Octave up", event(Y::Note, 60, 100)));
	CHECK(!finds("Transform/Octave up", event(Y::Controller, 60, 100)));
	CHECK(finds("Transform/Aftertouch to modulation", event(Y::Aftertouch, 50)));
	CHECK(finds("Transform/Modulation to aftertouch", event(Y::Controller, 1, 50)));
	CHECK(!finds("Transform/Modulation to aftertouch", event(Y::Controller, 7, 50)));
	CHECK(finds("Select/Notes above C3", event(Y::Note, 61, 100)));
	CHECK(!finds("Select/Notes above C3", event(Y::Note, 60, 100)));
	CHECK(finds("Input/Split below C3 to channel 2", event(Y::Note, 59, 100)));
	CHECK(!finds("Input/Split below C3 to channel 2", event(Y::Note, 60, 100)));
	CHECK(finds("Input/Sustain pedal to bass drum", event(Y::Controller, 64, 127)));
	CHECK(!finds("Input/Sustain pedal to bass drum", event(Y::Controller, 1, 127)));
}

namespace
{
	// An instrument track with a part of four beats from 0, its instrument the note probe.
	struct Fixture
	{
		explicit Fixture(const std::filesystem::path& settings = {}) : engine(gnubase::audio::makeBackends(), settings)
		{
			const Json added = run(client, "track.add", {{"type", "instrument"}});
			channel = added.at("channel").at("id").get<ObjectId>();
			track = added.at("track").at("id").get<ObjectId>();
			part = run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_beatTicks}})
					   .at("part")
					   .at("id")
					   .get<ObjectId>();
		}

		// Notes at a position and length in logical ticks, with pitch and MIDI 1.0 velocity; returns their ids.
		std::vector<ObjectId> add(const std::vector<std::vector<int>>& notes)
		{
			Json list = Json::array();
			for (const std::vector<int>& n : notes)
				list.push_back({{"position", n[0] * g_tick}, {"length", n[1] * g_tick}, {"pitch", n[2]},
					{"velocity", n[3] / 127.0}});
			std::vector<ObjectId> ids;
			const Json added = run(client, "note.add", {{"part", part}, {"notes", std::move(list)}});
			for (const Json& n : added.at("notes"))
				ids.push_back(n.at("id").get<ObjectId>());
			return ids;
		}

		Json partJson() { return partJson(part); }

		Json partJson(ObjectId id)
		{
			const Json project = run(client, "project.get");
			for (const Json& p : project.at("midiParts"))
				if (p.at("id") == id)
					return p;
			return {};
		}

		// The part's notes as "pitch/MIDI velocity@position" in logical ticks, in id order.
		std::vector<std::string> notes() { return notes(part); }

		std::vector<std::string> notes(ObjectId id)
		{
			std::vector<std::string> result;
			const Json json = partJson(id);
			for (const Json& n : json.at("notes"))
			{
				const int velocity = static_cast<int>(std::lround(n.at("velocity").get<double>() * 127.0));
				result.push_back(std::to_string(n.at("pitch").get<int>()) + "/" + std::to_string(velocity) + "@" +
					std::to_string(n.at("position").get<int64_t>() / g_tick));
			}
			return result;
		}

		// The project's tracks from top to bottom, and the parts on them.
		Json projectJson() { return run(client, "project.get"); }

		Engine engine;
		Client client{engine};
		ObjectId channel = 0;
		ObjectId track = 0;
		ObjectId part = 0;
	};
}

TEST_CASE("the MIDI rule commands tell callers how deep brackets nest", "[integration]")
{
	// The generated Lua and MCP references show the refusal callers can get (#1203).
	const Fixture f;
	std::vector<std::string> described;
	for (const CommandInfo& info : f.engine.commands())
		if (info.description.find("nest at most 3 deep") != std::string::npos)
			described.push_back(info.name);
	for (const char* name : {"midi.applyRules", "midi.findByRules", "midi.setInputTransformer"})
	{
		INFO(name);
		CHECK(std::find(described.begin(), described.end(), name) != described.end());
	}
}

TEST_CASE("the MIDI rule commands' descriptions name the property a property line tests", "[integration]")
{
	// A property line's parameter1 is text in the schema, so the four properties and what each means are only in the
	// commands' words, which MCP's tools and Lua's reference show (#3375).
	const Fixture f;
	const auto description = [&f](const std::string& name)
	{
		for (const CommandInfo& info : f.engine.commands())
			if (info.name == name)
				return info.description;
		return std::string();
	};
	for (const char* name : {"midi.applyRules", "midi.findByRules", "midi.setInputTransformer"})
	{
		INFO(name);
		const std::string text = description(name);
		for (const char* word :
			{"propertyIsSet", "propertyIsNotSet", "isMuted", "isQuantized", "hasArticulation", "hasExpression"})
		{
			CAPTURE(word);
			CHECK(text.find(word) != std::string::npos);
		}
		// Live input is in no part, which has the properties: the input transformer's rules have no property line.
		CHECK(text.find("input transformers have none") != std::string::npos);
	}
}

TEST_CASE("midi.applyRules applies rules and presets to parts in one undo step", "[integration]")
{
	Fixture f;
	const std::vector<ObjectId> ids = f.add({{0, 30, 60, 100}, {120, 240, 64, 50}, {240, 120, 67, 10}});
	const Json isNote = filter("type", "equal", "note");

	SECTION("a factory preset deletes short notes")
	{
		const Json result =
			run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"preset", "Delete/Short notes"}});
		CHECK(result.at("parts") == Json::array({f.part}));
		CHECK(result.at("found") == 1);
		CHECK(f.notes() == std::vector<std::string>{"64/50@120", "67/10@240"});
		run(f.client, "history.undo");
		CHECK(f.notes().size() == 3);
	}
	SECTION("transform changes what the filters find")
	{
		run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})},
				{"rules",
					rules({isNote, filter("mainValue", "less", 60)}, "transform",
						{action("subtype", "add", 12), action("mainValue", "setFixed", 90)})}});
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "76/90@120", "79/90@240"});
	}
	SECTION("positions are project positions in ticks of 480 to a quarter note")
	{
		run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})},
				{"rules",
					rules({filter("position", "biggerOrEqual", 120)}, "transform", {action("position", "add", 60)})}});
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/50@180", "67/10@300"});
		run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})},
				{"rules", rules({}, "transform", {action("position", "subtract", 1000)})}});
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/50@0", "67/10@0"}); // not before the part
	}
	SECTION("insert adds changed copies, insert exclusive deletes what it doesn't find")
	{
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"preset", "Insert/Double an octave up"}});
		CHECK(f.notes() ==
			std::vector<std::string>{"60/100@0", "64/50@120", "67/10@240", "72/100@0", "76/50@120", "79/10@240"});
		run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})},
				{"rules", rules({filter("subtype", "bigger", 70)}, "insertExclusive", {action("subtype", "add", 1)})}});
		CHECK(f.notes() == std::vector<std::string>{"73/100@0", "77/50@120", "80/10@240"});
	}
	SECTION("only the notes given")
	{
		run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})}, {"notes", Json::array({ids[1]})}, {"preset", "Transform/Octave up"}});
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "76/50@120", "67/10@240"});
	}
	SECTION("pitches beyond MIDI's delete notes; random values repeat with the seed")
	{
		run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})}, {"rules", rules({}, "transform", {action("subtype", "add", 62)})}});
		CHECK(f.notes() == std::vector<std::string>{"122/100@0", "126/50@120"});
		const Json humanize = {
			{"parts", Json::array({f.part})}, {"preset", "Transform/Humanize velocities"}, {"seed", 7}};
		run(f.client, "midi.applyRules", humanize);
		const std::vector<std::string> first = f.notes();
		run(f.client, "history.undo");
		run(f.client, "midi.applyRules", humanize);
		CHECK(f.notes() == first);
	}
	SECTION("without a seed, each Apply gives new random values")
	{
		// Three velocities humanized by up to 10 agree between two Applies about once in 8,400: of four Applies, the
		// last three agree with the first about once in 6 * 10^11 (#1203). An Apply that changes nothing, such as
		// three offsets of 0, records no undo step, so only an Apply that changed something is undone.
		const Json humanize = {{"parts", Json::array({f.part})}, {"preset", "Transform/Humanize velocities"}};
		std::vector<std::vector<std::string>> applied;
		for (int i = 0; i < 4; ++i)
		{
			const Json result = run(f.client, "midi.applyRules", humanize);
			applied.push_back(f.notes());
			if (!result.at("parts").empty())
				run(f.client, "history.undo");
		}
		CHECK(std::any_of(applied.begin() + 1, applied.end(),
			[&applied](const std::vector<std::string>& notes) { return notes != applied.front(); }));
	}
	SECTION("very short notes keep their length; positions stop at the longest project")
	{
		const Json added = run(f.client, "note.add",
			{{"part", f.part},
				{"notes", Json::array({{{"position", 0}, {"length", 1}, {"pitch", 50}, {"velocity", 0.5}}})}});
		const auto tiny = added.at("notes")[0].at("id").get<ObjectId>();
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"preset", "Transform/Octave up"}});
		const auto noteOf = [&f](ObjectId id)
		{
			const Json part = f.partJson();
			for (const Json& n : part.at("notes"))
				if (n.at("id") == id)
					return n;
			return Json();
		};
		CHECK(noteOf(tiny).at("pitch") == 62);
		CHECK(noteOf(tiny).at("length") == 1);
		const std::vector<Json> far(4, action("position", "multiplyBy", 1e9));
		run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})}, {"notes", Json::array({ids[1]})},
				{"rules", rules({}, "transform", far)}});
		// 2^48 samples at 48 kHz and 120 BPM.
		const double longest = std::ldexp(1.0, 48) / 48000.0 * 2.0 * static_cast<double>(g_beatTicks);
		const auto position = noteOf(ids[1]).at("position").get<int64_t>();
		CHECK(static_cast<double>(position) <= longest);
		CHECK(static_cast<double>(position) > longest - static_cast<double>(g_beatTicks));
	}
	SECTION("type changes that parts refuse leave the events as they are")
	{
		const Json toController =
			rules({isNote}, "transform", {action("subtype", "setFixed", 1), action("type", "setFixed", "controller")});
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", toController}});
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/50@120", "67/10@240"});
		Json copies = toController;
		copies["function"] = "insert";
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", copies}});
		CHECK(f.notes().size() == 3);
		run(f.client, "controller.add",
			{{"part", f.part},
				{"controllers", {{{"position", 0}, {"type", "controller"}, {"number", 64}, {"value", 1.0}}}}});
		run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})}, {"preset", "Input/Sustain pedal to bass drum"}});
		const Json controllers = f.partJson().at("controllers");
		REQUIRE(controllers.size() == 1);
		CHECK(controllers[0].at("number") == 64);
		CHECK(f.notes().size() == 3);
	}
	SECTION("select finds and changes nothing")
	{
		const Json result =
			run(f.client, "midi.findByRules", {{"parts", Json::array({f.part})}, {"preset", "Select/Notes above C3"}});
		CHECK(result.at("notes") == Json{ids[1], ids[2]});
		CHECK(result.at("controllers") == Json::array());
		CHECK(f.notes().size() == 3);
		CHECK_THAT(reject(f.client, "midi.applyRules",
					   {{"parts", Json::array({f.part})}, {"preset", "Select/Notes above C3"}}),
			ContainsSubstring("midi.findByRules"));
	}
	SECTION("refused")
	{
		CHECK_THAT(reject(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}}),
			ContainsSubstring("rules or preset"));
		CHECK_THAT(reject(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"preset", "Nope"}}),
			ContainsSubstring("no MIDI rule preset"));
		CHECK_THAT(
			reject(f.client, "midi.applyRules",
				{{"parts", Json::array({f.part})}, {"rules", rules({filter("type", "less", "note")}, "delete")}}),
			ContainsSubstring("equal or unequal"));
		CHECK_THAT(reject(f.client, "midi.applyRules", {{"parts", Json::array({999})}, {"preset", "Init"}}),
			ContainsSubstring("no MIDI part"));
	}
}

// #3375: Copy, Extract to Track and Extract to Lanes (reference manual p. 1419) put the events they find into a part
// of their own: on a new MIDI track below, or on a new lane of the track they are on. Copy leaves them where they are,
// the extracts move them.
TEST_CASE("midi.applyRules copies what it finds to a new part, or extracts it to a track or a lane", "[integration]")
{
	Fixture f;
	f.add({{0, 30, 60, 100}, {120, 240, 64, 50}, {240, 120, 67, 10}});
	const auto extracted = [&f](const char* function)
	{
		const Json result = run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})},
				{"rules",
					rules({filter("type", "equal", "note"), filter("subtype", "biggerOrEqual", 64)}, function,
						{action("subtype", "add", 12)})}});
		REQUIRE(result.at("added").size() == 1);
		return result.at("added")[0].get<ObjectId>();
	};

	SECTION("copy leaves the events where they are, and a new MIDI track takes the changed copies")
	{
		const ObjectId copy = extracted("copy");
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/50@120", "67/10@240"});
		CHECK(f.notes(copy) == std::vector<std::string>{"76/50@120", "79/10@240"});
		const Json project = f.projectJson();
		REQUIRE(project.at("tracks").size() == 2); // the fixture's instrument track, and the new one below it
		CHECK(project.at("tracks")[1].at("id") == f.partJson(copy).at("track"));
		CHECK(project.at("tracks")[1].at("type") == "midi");
		// The copy spans the part it came from, in its own track's time base, and shows its name.
		const Json source = f.partJson();
		CHECK(f.partJson(copy).at("position") == source.at("position"));
		CHECK(f.partJson(copy).at("length") == source.at("length"));
		// Nothing found, nothing added.
		const Json foundNothing = run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})}, {"rules", rules({filter("subtype", "bigger", 120)}, "copy")}});
		CHECK(foundNothing.at("added") == Json::array());
	}

	SECTION("extract to track moves the events to the new track")
	{
		const ObjectId moved = extracted("extractToTrack");
		CHECK(f.notes() == std::vector<std::string>{"60/100@0"});
		CHECK(f.notes(moved) == std::vector<std::string>{"76/50@120", "79/10@240"});
		CHECK(f.partJson(moved).at("track").get<ObjectId>() != f.track);
	}

	SECTION("extract to lanes moves them to a new lane of their own track")
	{
		const ObjectId moved = extracted("extractToLanes");
		CHECK(f.projectJson().at("tracks").size() == 1);
		CHECK(f.partJson(moved).at("track") == f.track);
		CHECK(f.partJson(moved).at("lane") == 1);
		CHECK(f.partJson().at("lane") == 0);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0"});
		CHECK(f.notes(moved) == std::vector<std::string>{"76/50@120", "79/10@240"});
	}

	SECTION("controllers go too, and one undo step puts everything back")
	{
		run(f.client, "controller.add",
			{{"part", f.part},
				{"controllers",
					Json::array({{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 0.5}}})}});
		const Json result = run(
			f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({}, "extractToTrack")}});
		REQUIRE(result.at("added").size() == 1);
		const auto moved = result.at("added")[0].get<ObjectId>();
		CHECK(f.notes().empty());
		CHECK(f.partJson().at("controllers").empty());
		CHECK(f.notes(moved).size() == 3);
		CHECK(f.partJson(moved).at("controllers").size() == 1);
		run(f.client, "history.undo");
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/50@120", "67/10@240"});
		CHECK(f.partJson().at("controllers").size() == 1);
		CHECK(f.projectJson().at("tracks").size() == 1);
	}
}

// #3375: one new track takes the parts of every part of a track that something was found in, and one new lane
// (reference manual pp. 1419-1420), each of them where the part it came from lies.
TEST_CASE("midi.applyRules puts the parts of one track into one new track, or one new lane", "[integration]")
{
	Fixture f;
	f.add({{0, 30, 60, 100}, {120, 240, 64, 50}});
	const auto second = [&f]
	{
		const ObjectId part = run(
			f.client, "midiPart.add", {{"track", f.track}, {"position", 8 * g_beatTicks}, {"length", 2 * g_beatTicks}})
								  .at("part")
								  .at("id")
								  .get<ObjectId>();
		run(f.client, "note.add",
			{{"part", part},
				{"notes",
					Json::array({{{"position", 480 * g_tick}, {"length", 120 * g_tick}, {"pitch", 67},
						{"velocity", 50 / 127.0}}})}});
		return part;
	};
	// Both parts of the track, so that both have something found in them.
	const auto extracted = [&f](const char* function, ObjectId other)
	{
		return run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part, other})}, {"rules", rules({filter("subtype", "bigger", 60)}, function)}});
	};

	SECTION("one new track takes what the two parts that something was found in hold")
	{
		const ObjectId other = second();
		const Json result = extracted("copy", other);
		REQUIRE(result.at("added").size() == 2);
		const Json first = f.partJson(result.at("added")[0].get<ObjectId>());
		const Json next = f.partJson(result.at("added")[1].get<ObjectId>());
		CHECK(first.at("track") == next.at("track"));
		CHECK(f.projectJson().at("tracks").size() == 2); // the fixture's track, and one new one
		CHECK(f.partJson(other).at("track") == f.track);
		// Each new part lies where its own does, and no lane is made: they all belong to the track.
		CHECK(first.at("position") == f.partJson().at("position"));
		CHECK(next.at("position") == f.partJson(other).at("position"));
		CHECK(first.at("lane") == 0);
		CHECK(next.at("lane") == 0);
		CHECK(f.partJson(other).at("notes").size() == 1);
	}

	SECTION("one new lane takes them on their own track")
	{
		const ObjectId other = second();
		const Json result = extracted("extractToLanes", other);
		REQUIRE(result.at("added").size() == 2);
		const Json first = f.partJson(result.at("added")[0].get<ObjectId>());
		const Json next = f.partJson(result.at("added")[1].get<ObjectId>());
		CHECK(f.projectJson().at("tracks").size() == 1);
		CHECK(first.at("track") == f.track);
		CHECK(next.at("track") == f.track);
		CHECK(first.at("lane") == 1);
		CHECK(next.at("lane") == 1);
		CHECK(f.partJson().at("position") == first.at("position"));
		CHECK(f.partJson(other).at("position") == next.at("position"));
		// The notes that something was found in are on the new lane now, the others stay where they were.
		CHECK(f.notes() == std::vector<std::string>{"60/100@0"});
		CHECK(f.notes(other).empty());
		CHECK(f.notes(result.at("added")[0].get<ObjectId>()) == std::vector<std::string>{"64/50@120"});
		CHECK(f.notes(result.at("added")[1].get<ObjectId>()) == std::vector<std::string>{"67/50@480"});
	}
}

// #3375: the new part lies where the part its events came from does and is as long, in the track's own time base: the
// position and the length are the part's own, not a conversion to samples and back.
TEST_CASE("midi.applyRules keeps the position and the length of the part the events came from", "[integration]")
{
	Fixture f;
	const auto part = [&f](int64_t position, int64_t length)
	{
		const ObjectId id =
			run(f.client, "midiPart.add", {{"track", f.track}, {"position", position}, {"length", length}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		run(f.client, "note.add",
			{{"part", id},
				{"notes", Json::array({{{"position", 0}, {"length", length}, {"pitch", 60}, {"velocity", 0.5}}})}});
		return id;
	};
	const auto extracted = [&f](ObjectId id)
	{
		const Json result = run(f.client, "midi.applyRules",
			{{"parts", Json::array({id})}, {"rules", rules({filter("type", "equal", "note")}, "extractToTrack")}});
		REQUIRE(result.at("added").size() == 1);
		return f.partJson(result.at("added")[0].get<ObjectId>());
	};

	SECTION("130 BPM, a part on beat 5")
	{
		run(f.client, "tempo.add", {{"position", 0}, {"bpm", 130.0}, {"ramp", false}});
		const ObjectId id = part(5 * g_beatTicks, 4 * g_beatTicks);
		const Json added = extracted(id);
		CHECK(added.at("position") == f.partJson(id).at("position"));
		CHECK(added.at("position") == 5 * g_beatTicks);
		CHECK(added.at("length") == f.partJson(id).at("length"));
		CHECK(added.at("length") == 4 * g_beatTicks);
	}

	SECTION("a tempo change before the part")
	{
		// The part starts at 120 BPM, which the tempo change at beat 2 makes, so its beats are shorter before it.
		run(f.client, "tempo.add", {{"position", 0}, {"bpm", 60.0}, {"ramp", false}});
		run(f.client, "tempo.add", {{"position", 2 * g_beatTicks}, {"bpm", 120.0}, {"ramp", false}});
		const ObjectId id = part(4 * g_beatTicks, 2 * g_beatTicks);
		const Json added = extracted(id);
		CHECK(added.at("position") == 4 * g_beatTicks);
		CHECK(added.at("length") == 2 * g_beatTicks);
		CHECK(added.at("notes").size() == 1);
	}
}

// #3375: the new part plays what the part its events came from plays (reference manual pp. 414-421, 1107): with its
// transpose and velocity, its root key, its global transposition, its mute and its color, and the new track with its
// track's drum map and name list.
TEST_CASE("midi.applyRules keeps the settings of the part the events came from", "[integration]")
{
	Fixture f;
	f.add({{0, 120, 60, 100}});

	SECTION("the part's own settings")
	{
		run(f.client, "midiPart.set",
			{{"part", f.part}, {"transpose", 12}, {"velocity", -20}, {"rootKey", "D"},
				{"globalTranspose", "independent"}});
		run(f.client, "event.set", {{"events", Json::array({f.part})}, {"mute", true}, {"color", "#123456"}});
		const Json result = run(
			f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({}, "extractToLanes")}});
		REQUIRE(result.at("added").size() == 1);
		const Json added = f.partJson(result.at("added")[0].get<ObjectId>());
		CHECK(added.at("transpose") == 12);
		CHECK(added.at("velocity") == -20);
		CHECK(added.at("rootKey") == "D");
		CHECK(added.at("globalTranspose") == "independent");
		CHECK(added.at("mute") == true);
		CHECK(added.at("color") == "#123456");
		// The part the events came from keeps them too.
		CHECK(f.partJson().at("transpose") == 12);
		CHECK(f.partJson().at("mute") == true);
	}

	SECTION("a part that keeps the defaults takes none")
	{
		const Json result =
			run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({}, "copy")}});
		REQUIRE(result.at("added").size() == 1);
		const Json added = f.partJson(result.at("added")[0].get<ObjectId>());
		CHECK(added.at("transpose") == 0);
		CHECK(added.at("velocity") == 0);
		CHECK(added.at("rootKey") == "");
		CHECK(added.at("globalTranspose") == "follow");
		CHECK(added.at("mute") == false);
		CHECK(added.at("color") == nullptr);
	}

	SECTION("the new track plays its notes as the one they came from")
	{
		const Json map = run(f.client, "drumMap.add", {{"track", f.track}});
		const Json articulations = run(f.client, "articulationMap.add", {{"name", "Brass"}});
		run(f.client, "track.set",
			{{"track", f.track}, {"articulationMap", articulations.at("map").at("id")}, {"nameList", "gm"}});
		const Json result =
			run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({}, "copy")}});
		REQUIRE(result.at("added").size() == 1);
		const ObjectId track = f.partJson(result.at("added")[0].get<ObjectId>()).at("track").get<ObjectId>();
		REQUIRE(track != f.track);
		const Json tracks = f.projectJson().at("tracks");
		const auto added = std::find_if(
			tracks.begin(), tracks.end(), [track](const Json& each) { return each.at("id").get<ObjectId>() == track; });
		REQUIRE(added != tracks.end());
		CHECK(added->at("drumMap") == map.at("map").at("id"));
		CHECK(added->at("articulationMap") == articulations.at("map").at("id"));
		CHECK(added->at("nameList") == "gm");
	}
}

TEST_CASE("midi.applyRules finds the properties of a part's events", "[integration]")
{
	Fixture f;
	const std::vector<ObjectId> ids = f.add({{0, 120, 60, 100}, {240, 120, 64, 100}});
	const Json muted = filter("property", "propertyIsSet", "isMuted");

	SECTION("a muted part mutes every event in it")
	{
		run(f.client, "event.set", {{"events", Json::array({f.part})}, {"mute", true}});
		const Json result =
			run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({muted}, "delete")}});
		CHECK(result.at("found") == 2);
		CHECK(f.notes().empty());
	}

	SECTION("a note's own Mute mutes that note")
	{
		run(f.client, "note.set", {{"part", f.part}, {"notes", Json::array({{{"id", ids.front()}, {"mute", true}}})}});
		const Json result =
			run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({muted}, "delete")}});
		CHECK(result.at("found") == 1);
		CHECK(f.notes() == std::vector<std::string>{"64/100@240"});
	}

	SECTION("what is not muted is found the other way round")
	{
		run(f.client, "note.set", {{"part", f.part}, {"notes", Json::array({{{"id", ids.front()}, {"mute", true}}})}});
		const Json result = run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})},
				{"rules", rules({filter("property", "propertyIsNotSet", "isMuted")}, "delete")}});
		CHECK(result.at("found") == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0"});
	}

	SECTION("quantizing marks the note it moved, and not the one beside it")
	{
		// The first note starts on the grid, and the grid moves the second one from 1230 on to 1440: a quarter note
		// is 480 ticks.
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({}, "delete")}});
		const std::vector<ObjectId> two = f.add({{0, 120, 60, 100}, {1230, 120, 64, 100}});
		run(f.client, "quantize.apply", {{"parts", Json::array({f.part})}, {"settings", {{"grid", "1/4"}}}});
		const auto found = [&f](const char* condition)
		{
			return run(f.client, "midi.findByRules",
				{{"parts", Json::array({f.part})},
					{"rules", rules({filter("property", condition, "isQuantized")}, "select")}})
				.at("notes");
		};
		CHECK(found("propertyIsSet") == Json::array({two[1]}));
		CHECK(found("propertyIsNotSet") == Json::array({two[0]}));
		const Json result = run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})},
				{"rules", rules({filter("property", "propertyIsSet", "isQuantized")}, "delete")}});
		CHECK(result.at("found") == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0"});
	}

	SECTION("a note's articulation and its note expression are properties of their own")
	{
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({}, "delete")}});
		const Json added = run(f.client, "note.add",
			{{"part", f.part},
				{"notes",
					Json::array({{{"position", 0}, {"length", 120 * g_tick}, {"pitch", 60}, {"velocity", 100 / 127.0}},
						{{"position", 240 * g_tick}, {"length", 120 * g_tick}, {"pitch", 64}, {"velocity", 100 / 127.0},
							{"articulations", Json::array({"Pizzicato"})}},
						{{"position", 480 * g_tick}, {"length", 120 * g_tick}, {"pitch", 67}, {"velocity", 100 / 127.0},
							{"expressions",
								Json::array({{{"type", "volume"}, {"position", 120}, {"value", 0.5}}})}}})}})
							   .at("notes");
		const ObjectId plain = added.at(0).at("id").get<ObjectId>();
		const ObjectId articulated = added.at(1).at("id").get<ObjectId>();
		const ObjectId expressed = added.at(2).at("id").get<ObjectId>();
		const auto found = [&f](const char* property, const char* condition)
		{
			return run(f.client, "midi.findByRules",
				{{"parts", Json::array({f.part})},
					{"rules", rules({filter("property", condition, property)}, "select")}})
				.at("notes");
		};
		// One property each, and the note that has neither has both of them not set.
		CHECK(found("hasArticulation", "propertyIsSet") == Json::array({articulated}));
		CHECK(found("hasExpression", "propertyIsSet") == Json::array({expressed}));
		CHECK(found("hasArticulation", "propertyIsNotSet") == Json::array({plain, expressed}));
		CHECK(found("hasExpression", "propertyIsNotSet") == Json::array({plain, articulated}));
		// Neither is the other, and neither is Mute or quantizing.
		CHECK(found("isMuted", "propertyIsNotSet").size() == 3);
		CHECK(found("isQuantized", "propertyIsNotSet").size() == 3);
	}

	SECTION("quantizing moves a controller with its note, which marks it")
	{
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", rules({}, "delete")}});
		f.add({{1230, 120, 64, 100}});
		run(f.client, "controller.add",
			{{"part", f.part},
				{"controllers",
					{{{"position", 1260 * g_tick}, {"type", "controller"}, {"number", 7}, {"value", 0.5}}}}});
		run(f.client, "quantize.apply",
			{{"parts", Json::array({f.part})}, {"settings", {{"grid", "1/4"}, {"moveControllers", true}}}});
		const Json controllers = run(f.client, "midi.findByRules",
			{{"parts", Json::array({f.part})},
				{"rules", rules({filter("property", "propertyIsSet", "isQuantized")}, "select")}})
									 .at("controllers");
		CHECK(controllers.size() == 1); // the note at 1230 moved on to 1440, and its controller with it
		// Deleting what quantizing moved takes the note and the controller it moved.
		const Json result = run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part})},
				{"rules", rules({filter("property", "propertyIsSet", "isQuantized")}, "delete")}});
		CHECK(result.at("found") == 2);
		CHECK(f.notes().empty());
		CHECK(f.partJson().at("controllers").empty());
	}
}

TEST_CASE("midi.applyRules counts the events its last event line tests", "[integration]")
{
	// Each last event line counts the events that reach it, in the order they sound over all the parts the call names
	// (docs/features/midi-rules.md, our reading: the manual doesn't say).
	Fixture f;
	const Json everyOther = filter("lastEvent", "everyOther", "eventCounter", 2);
	const Json isNote = filter("type", "equal", "note");
	const auto addNote = [&f](ObjectId part, int64_t position, int pitch)
	{
		run(f.client, "note.add",
			{{"part", part},
				{"notes",
					Json::array({{{"position", position}, {"length", 120 * g_tick}, {"pitch", pitch},
						{"velocity", 100 / 127.0}}})}});
	};
	const auto addController = [&f](ObjectId part, int64_t position)
	{
		run(f.client, "controller.add",
			{{"part", part},
				{"controllers",
					Json::array({{{"position", position}, {"type", "controller"}, {"number", 7}, {"value", 0.5}}})}});
	};
	const auto partOn = [&f](ObjectId track, int64_t position = 0)
	{
		return run(f.client, "midiPart.add", {{"track", track}, {"position", position}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	};
	const auto deletes = [&f](const std::vector<ObjectId>& parts, const Json& lines)
	{
		return run(f.client, "midi.applyRules", {{"parts", Json(parts)}, {"rules", rules({lines}, "delete")}})
			.at("found")
			.get<size_t>();
	};

	SECTION("the notes count in the order they sound, not in the order they were made")
	{
		// The third note first, then the first, the fourth and the second: every 2nd finds the second and the fourth in
		// time, not the ones that come second and fourth in the part.
		f.add({{240, 120, 67, 100}, {0, 120, 60, 100}, {360, 120, 72, 100}, {120, 120, 64, 100}});
		CHECK(deletes({f.part}, everyOther) == 2);
		CHECK(f.notes() == std::vector<std::string>{"67/100@240", "60/100@0"});
		run(f.client, "history.undo");
		CHECK(f.notes().size() == 4);
	}

	SECTION("the events of the parts count in the order they sound, and only those that reach the line")
	{
		// Two parts that start together, the first with controllers besides its notes:
		//
		//   0: note 60    120: CC 7    240: note 67    480: note 64    600: CC 7    720: note 72
		//   (the first part)           (the second)    (the first)     (the first)  (the second)
		f.add({{0, 120, 60, 100}, {480, 120, 64, 100}});
		addController(f.part, 120 * g_tick);
		addController(f.part, 600 * g_tick);
		const ObjectId second = partOn(f.track);
		addNote(second, 240 * g_tick, 67);
		addNote(second, 720 * g_tick, 72);

		// Every 2nd event, controllers among them: the controller at 120, the note at 480 and the note at 720 go.
		CHECK(deletes({f.part, second}, everyOther) == 3);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0"});
		CHECK(f.notes(second) == std::vector<std::string>{"67/100@240"});
		CHECK(f.partJson().at("controllers").size() == 1);
		run(f.client, "history.undo");

		// Type is Note and then every 2nd event: the controllers never reach the line, so it is every second note over
		// both parts, and they stay.
		Json lines = isNote;
		lines["join"] = "and";
		const Json found = run(f.client, "midi.applyRules",
			{{"parts", Json::array({f.part, second})}, {"rules", rules({lines, everyOther}, "delete")}});
		CHECK(found.at("found") == 2);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/100@480"});
		CHECK(f.notes(second).empty());
		CHECK(f.partJson().at("controllers").size() == 2);
	}

	SECTION("two parts given in the wrong order count as if they were given in the right one")
	{
		// The second track's part comes first in the call, but its track comes after the first one in the track list,
		// so the events are the first track's at 0, the second's at 0, the first's at 240 and the second's at 240:
		// every 2nd finds the second track's notes.
		const ObjectId track =
			run(f.client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
		addNote(f.part, 0, 60);
		addNote(f.part, 240 * g_tick, 64);
		const ObjectId second = partOn(track);
		addNote(second, 0, 67);
		addNote(second, 240 * g_tick, 72);
		CHECK(deletes({second, f.part}, everyOther) == 2);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/100@240"});
		CHECK(f.notes(second).empty());
		run(f.client, "history.undo");
		// And in the order the track list has them.
		CHECK(deletes({f.part, second}, everyOther) == 2);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/100@240"});
		CHECK(f.notes(second).empty());
	}

	SECTION("two parts of one track that have events at the same position go by their position, then their id")
	{
		// Two parts of one track, each with a note at the same position: their ids decide, so the part made first
		// counts first whichever order the call names them in.
		const ObjectId second = partOn(f.track);
		addNote(f.part, 240 * g_tick, 60);
		addNote(second, 240 * g_tick, 67);
		CHECK(deletes({second, f.part}, everyOther) == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@240"});
		CHECK(f.notes(second).empty());
		run(f.client, "history.undo");
		CHECK(deletes({f.part, second}, everyOther) == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@240"});
		CHECK(f.notes(second).empty());
		run(f.client, "history.undo");
		// A part that starts later, with its note where the first part's note is: the part that starts earlier
		// counts first.
		const ObjectId later = partOn(f.track, 240 * g_tick);
		addNote(later, 0, 67);
		CHECK(deletes({later, f.part}, everyOther) == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@240"});
		CHECK(f.notes(later).empty());
		run(f.client, "history.undo");
		CHECK(deletes({f.part, later}, everyOther) == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@240"});
		CHECK(f.notes(later).empty());
	}
}
TEST_CASE("midi.applyRules reads positions by the transport and in other time bases", "[integration]")
{
	// 120 BPM at 48 kHz: a quarter note (480 ticks) is half a second.
	Fixture f;
	const Json isNote = filter("type", "equal", "note");
	const auto deletes = [&f, &isNote](const Json& line, const Json& extra = Json::object())
	{
		Json parameters = {{"parts", Json::array({f.part})}, {"rules", rules({isNote, line}, "delete")}};
		for (const auto& [key, value] : extra.items())
			parameters[key] = value;
		return run(f.client, "midi.applyRules", parameters).at("found").get<size_t>();
	};

	SECTION("a time base other than ticks")
	{
		f.add({{0, 120, 60, 100}, {480, 120, 64, 50}, {960, 120, 67, 10}});
		for (const char* base : {"seconds", "samples", "frames"})
		{
			INFO(base);
			const std::string name = base;
			Json line = filter("position", "equal", 0.5);
			if (name == "samples")
				line = filter("position", "equal", 24000);
			else if (name == "frames")
				line = filter("position", "equal", 12.5);
			line["timeBase"] = base;
			CHECK(deletes(line) == 1);
			CHECK(f.notes() == std::vector<std::string>{"60/100@0", "67/10@960"});
			run(f.client, "history.undo");
		}
		CHECK(f.notes().size() == 3);
	}

	SECTION("before and beyond the cursor")
	{
		f.add({{0, 120, 60, 100}, {480, 120, 64, 50}, {960, 120, 67, 10}});
		run(f.client, "transport.locate", {{"position", 24000}}); // half a second
		CHECK(deletes(filter("position", "beforeCursor", 0)) == 1);
		CHECK(f.notes() == std::vector<std::string>{"64/50@480", "67/10@960"});
		run(f.client, "history.undo");
		CHECK(deletes(filter("position", "beyondCursor", 0)) == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/50@480"});
		run(f.client, "history.undo");
	}

	SECTION("Move to Cursor moves the notes found to the transport's cursor")
	{
		f.add({{0, 120, 60, 100}, {480, 120, 64, 50}, {960, 120, 67, 10}});
		// A quarter note in, which is 480 ticks at 120 BPM: the notes above C3 go there, C3 stays where it is.
		run(f.client, "transport.locate", {{"position", 24000}});
		const Json move = rules({filter("subtype", "bigger", 60)}, "transform", {action("position", "moveToCursor")});
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"rules", move}});
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/50@480", "67/10@480"});
		run(f.client, "history.undo");
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "64/50@480", "67/10@960"});
	}

	SECTION("the cycle")
	{
		// The note at 480 lasts a quarter note, so it ends where the locators end, at 960: it matches the cycle
		// exactly, while one that is shorter doesn't.
		f.add({{0, 120, 60, 100}, {480, 480, 64, 50}, {960, 120, 67, 10}});
		run(f.client, "transport.set", {{"left", 24000}, {"right", 48000}});
		CHECK(deletes(filter("position", "insideCycle", 0)) == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "67/10@960"});
		run(f.client, "history.undo");
		CHECK(deletes(filter("position", "outsideCycle", 0)) == 2);
		CHECK(f.notes() == std::vector<std::string>{"64/50@480"});
		run(f.client, "history.undo");
		CHECK(deletes(filter("position", "exactlyMatchingCycle", 0)) == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "67/10@960"});
		run(f.client, "history.undo");
	}

	SECTION("the cycle marker the command names")
	{
		f.add({{0, 120, 60, 100}, {480, 120, 64, 50}, {960, 120, 67, 10}});
		const ObjectId track = run(f.client, "track.add", {{"type", "marker"}}).at("track").at("id").get<ObjectId>();
		const ObjectId marker = run(f.client, "marker.add",
			{{"type", "cycle"}, {"track", track}, {"position", 0}, {"end", 24000}, {"name", "Verse"}})
									.at("marker")
									.at("id")
									.get<ObjectId>();
		// Without the marker the condition finds nothing.
		CHECK(deletes(filter("position", "insideSelectedMarker", 0)) == 0);
		CHECK(f.notes().size() == 3);
		CHECK(deletes(filter("position", "insideSelectedMarker", 0), {{"marker", marker}}) == 1);
		CHECK(f.notes() == std::vector<std::string>{"64/50@480", "67/10@960"});
	}

	SECTION("bar ranges find the notes on one beat")
	{
		f.add({{0, 120, 60, 100}, {480, 120, 64, 50}, {960, 120, 67, 10}});
		// 4/4: the note at 480 is on the second beat, and the one at 960 on the third.
		CHECK(deletes(filter("position", "insideBarRange", 480, 479)) == 0);
		CHECK(deletes(filter("position", "insideBarRange", 480, 480)) == 1);
		CHECK(f.notes() == std::vector<std::string>{"60/100@0", "67/10@960"});
	}
}

TEST_CASE("midi.applyRules changes controllers, pressure and pitch bend, and their types", "[integration]")
{
	Fixture f;
	run(f.client, "controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "channelPressure"}, {"value", 0.5}},
					{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 1.0}},
					{{"position", 0}, {"type", "pitchBend"}, {"value", 0.5}}}}});
	run(f.client, "midi.applyRules",
		{{"parts", Json::array({f.part})}, {"preset", "Transform/Aftertouch to modulation"}});
	run(f.client, "midi.applyRules",
		{{"parts", Json::array({f.part})},
			{"rules", rules({filter("type", "equal", "pitchBend")}, "transform", {action("mainValue", "add", 1)})}});
	run(f.client, "midi.applyRules",
		{{"parts", Json::array({f.part})}, {"preset", "Delete/Controllers"}, {"notes", Json::array()}});
	const Json controllers = f.partJson().at("controllers");
	REQUIRE(controllers.size() == 3); // with notes given, controllers stay
	std::set<std::string> seen;
	for (const Json& c : controllers)
		seen.insert(c.at("type").get<std::string>() + " " + std::to_string(c.value("number", 0)));
	CHECK(seen == std::set<std::string>{"controller 1", "controller 7", "pitchBend 0"});
	run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"preset", "Delete/Controllers"}});
	REQUIRE(f.partJson().at("controllers").size() == 1);
	CHECK(f.partJson().at("controllers")[0].at("value").get<double>() > 0.5); // the bend went up a step
}

TEST_CASE("the rule editor sees registered and assignable controllers", "[integration]")
{
	// #737, #177: their parameter number is the subtype, 0-16383, and their 14-bit value the main value.
	Fixture f;
	const Json added = run(f.client, "controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "registered"}, {"number", 7}, {"value", 0.5}, {"channel", 2}},
					{{"position", 0}, {"type", "assignable"}, {"number", 300}, {"value", 1.0}},
					{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 1.0}}}}});
	const uint64_t registered = added.at("controllers").at(0).at("id").get<uint64_t>();
	const uint64_t assignable = added.at("controllers").at(1).at("id").get<uint64_t>();
	const auto event = [&](uint64_t id)
	{
		const Json part = f.partJson();
		for (const Json& each : part.at("controllers"))
			if (each.at("id") == id)
				return each;
		return Json();
	};

	const Json selected = run(f.client, "midi.findByRules",
		{{"parts", Json::array({f.part})}, {"rules", rules({filter("type", "equal", "assignable")}, "select")}});
	CHECK(selected.at("controllers").size() == 1);
	const Json byNumber = run(f.client, "midi.findByRules",
		{{"parts", Json::array({f.part})},
			{"rules",
				rules({filter("type", "equal", "registered"), filter("subtype", "equal", 7),
						  filter("channel", "equal", 3)},
					"select")}});
	CHECK(byNumber.at("controllers").size() == 1);

	// The main value is 14 bits: set to the top it is the controller's full value, and the number moves.
	run(f.client, "midi.applyRules",
		{{"parts", Json::array({f.part})},
			{"rules",
				rules({filter("type", "equal", "registered")}, "transform",
					{action("mainValue", "setFixed", 16383), action("subtype", "add", 1000)})}});
	CHECK(event(registered).at("value") == 1.0);
	CHECK(event(registered).at("number") == 1007);
	CHECK(event(registered).at("channel") == 2);
	CHECK(event(assignable).at("number") == 300); // the other kind is not found

	// A registered controller becomes an assignable one, which keeps its number and value; it doesn't become a
	// control change, or the other way round.
	run(f.client, "midi.applyRules",
		{{"parts", Json::array({f.part})},
			{"rules",
				rules({filter("type", "equal", "registered")}, "transform",
					{action("type", "setFixed", "assignable")})}});
	CHECK(event(registered).at("type") == "assignable");
	CHECK(event(registered).at("number") == 1007);
	run(f.client, "midi.applyRules",
		{{"parts", Json::array({f.part})},
			{"rules",
				rules({filter("type", "equal", "assignable")}, "transform",
					{action("type", "setFixed", "controller")})}});
	CHECK(event(registered).at("type") == "assignable");
	run(f.client, "midi.applyRules",
		{{"parts", Json::array({f.part})},
			{"rules",
				rules({filter("type", "equal", "controller")}, "transform",
					{action("type", "setFixed", "registered")})}});
	const Json remaining = f.partJson().at("controllers");
	CHECK(remaining.size() == 3);
	for (const Json& each : remaining)
		CHECK(each.at("type") != "registered");

	// Delete.
	run(f.client, "midi.applyRules",
		{{"parts", Json::array({f.part})}, {"rules", rules({filter("type", "equal", "assignable")}, "delete")}});
	CHECK(f.partJson().at("controllers").size() == 1);
}

TEST_CASE("the rules' values for registered and assignable controllers keep their 14 bits", "[unit]")
{
	LogicalEvent event;
	setLogicalValues(LogicalType::Registered, 12345, 0x80000000U, event);
	CHECK(event.type == LogicalType::Registered);
	CHECK(event.subtype == 12345);
	CHECK(event.mainValue == 8192);
	// Values the rules left alone keep their full resolution; one they changed is 14 bits.
	uint16_t number = 0;
	uint32_t value = 0x80000001U;
	logicalValues(event, event, number, value);
	CHECK(number == 12345);
	CHECK(value == 0x80000001U);
	LogicalEvent changed = event;
	changed.subtype = 5;
	changed.mainValue = 16383;
	logicalValues(changed, event, number, value);
	CHECK(number == 5);
	CHECK(value == 0xFFFFFFFFU);
	// Transforming clamps to the parameter range, not MIDI 1.0's 127.
	const LogicalRules parameterRules =
		parsed(rules({}, "transform", {action("subtype", "setFixed", 20000), action("mainValue", "setFixed", 20)}));
	LogicalRandom random;
	REQUIRE(transform(parameterRules.actions.data(), parameterRules.actions.size(), changed, random));
	CHECK(changed.subtype == 16383);
	CHECK(changed.mainValue == 20);
}

TEST_CASE("midi.applyRules: Delete/Aftertouch removes channel pressure and poly pressure", "[integration]")
{
	Fixture f;
	run(f.client, "controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "channelPressure"}, {"value", 0.5}},
					{{"position", 0}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.5}},
					{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 1.0}}}}});
	const Json result =
		run(f.client, "midi.applyRules", {{"parts", Json::array({f.part})}, {"preset", "Delete/Aftertouch"}});
	CHECK(result.at("found") == 2);
	const Json controllers = f.partJson().at("controllers");
	REQUIRE(controllers.size() == 1);
	CHECK(controllers[0].at("type") == "controller");
}

TEST_CASE("MIDI rule presets: factory presets, and the user's kept in the settings folder", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "midi-rule-presets.json";
	const Json octave = rules({filter("type", "equal", "note")}, "transform", {action("subtype", "add", 12)});
	{
		Fixture f(dir.path());
		const Json listed = run(f.client, "midiRules.presets");
		CHECK(listed.at("presets").size() == factoryLogicalPresets().size());
		CHECK(listed.at("presets")[0].at("name") == "Init");
		CHECK(listed.at("presets")[0].at("factory") == true);
		CHECK(listed.at("readOnly") == false);
		CHECK(!std::filesystem::exists(file)); // factory presets aren't written

		run(f.client, "midiRules.savePreset", {{"name", "Mine/Up"}, {"rules", octave}});
		run(f.client, "midiRules.savePreset", {{"name", "Gone"}, {"rules", rules({}, "delete")}});
		run(f.client, "midiRules.removePreset", {{"name", "Gone"}});
		CHECK_THAT(reject(f.client, "midiRules.savePreset", {{"name", "Init"}, {"rules", octave}}),
			ContainsSubstring("factory preset"));
		CHECK_THAT(
			reject(f.client, "midiRules.savePreset", {{"name", ""}, {"rules", octave}}), ContainsSubstring("empty"));
		CHECK_THAT(reject(f.client, "midiRules.removePreset", {{"name", "Init"}}), ContainsSubstring("factory"));
		CHECK_THAT(
			reject(f.client, "midiRules.removePreset", {{"name", "Gone"}}), ContainsSubstring("no MIDI rule preset"));
		CHECK_THAT(reject(f.client, "midiRules.savePreset",
					   {{"name", "Bad"}, {"rules", rules({filter("type", "less", "note")}, "delete")}}),
			ContainsSubstring("equal or unequal"));
	}
	const Json stored = readJson(file).at("values").at("midiRules.presets");
	REQUIRE(stored.size() == 1);
	CHECK(stored[0].at("name") == "Mine/Up");

	// A preset this GNUbase can't read is skipped and stays in the file.
	Json document = readJson(file);
	document["values"]["midiRules.presets"].push_back({{"name", "Broken"}, {"rules", {{"function", "shuffle"}}}});
	std::ofstream(file) << document.dump();
	{
		Fixture next(dir.path());
		const Json listed = run(next.client, "midiRules.presets");
		const Json& last = listed.at("presets").back();
		CHECK(last.at("name") == "Mine/Up");
		CHECK(last.at("factory") == false);
		CHECK(last.at("rules") == toJson(logicalRulesFromJson(octave)));
		REQUIRE(listed.at("problems").size() == 1);
		CHECK_THAT(listed.at("problems")[0].get<std::string>(), ContainsSubstring("skipped preset 2"));
		next.add({{0, 120, 60, 100}});
		run(next.client, "midi.applyRules", {{"parts", Json::array({next.part})}, {"preset", "Mine/Up"}});
		CHECK(next.notes() == std::vector<std::string>{"72/100@0"});
		run(next.client, "midiRules.savePreset", {{"name", "Mine/Down"}, {"rules", octave}});
	}
	CHECK(readJson(file).at("values").at("midiRules.presets").size() == 3); // Broken stays
}

TEST_CASE(
	"midi.findByRules finds what a user preset's filters find, as the editors' Focus menu applies one", "[integration]")
{
	// The list editor's Focus menu applies a user preset's filter aspect with this command (p. 1250,
	// docs/features/list-editor.md): only the events it finds stay in the list.
	const gnubase::test::TempDir dir;
	Fixture f(dir.path());
	const std::vector<ObjectId> ids = f.add({{0, 120, 60, 100}, {120, 120, 64, 90}, {240, 120, 67, 80}});
	run(f.client, "controller.add",
		{{"part", f.part}, {"controllers", Json::array({{{"position", 0}, {"number", 7}, {"value", 1.0}}})}});
	run(f.client, "midiRules.savePreset",
		{{"name", "High notes"}, {"rules", rules({filter("subtype", "bigger", 63)}, "select")}});
	const Json found = run(f.client, "midi.findByRules", {{"parts", Json::array({f.part})}, {"preset", "High notes"}});
	CHECK(found.at("notes") == Json::array({ids[1], ids[2]}));
	CHECK(found.at("controllers") == Json::array());
	CHECK(f.notes().size() == 3); // it changes nothing
	run(f.client, "midiRules.removePreset", {{"name", "High notes"}});
	CHECK_THAT(reject(f.client, "midi.findByRules", {{"parts", Json::array({f.part})}, {"preset", "High notes"}}),
		ContainsSubstring("no MIDI rule preset"));
}

namespace
{
	// Plays MIDI into the fixture's track and reads what its instrument played.
	struct LiveFixture : Fixture
	{
		LiveFixture()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
			run(client, "midi.capture", {{"start", true}});
		}

		// Injects the messages at frame 0 and 100, renders and returns what the instrument played, a line per message
		// in hex.
		std::string play(std::vector<std::vector<int>> first, std::vector<std::vector<int>> second = {})
		{
			Json messages = Json::array();
			for (std::vector<int>& bytes : first)
				messages.push_back({{"position", 0}, {"bytes", std::move(bytes)}});
			for (std::vector<int>& bytes : second)
				messages.push_back({{"position", 100}, {"bytes", std::move(bytes)}});
			run(client, "midi.inject", {{"channel", channel}, {"messages", messages}});
			run(client, "audio.render", {{"frames", 256}});
			std::string text;
			const Json capture = run(client, "midi.capture");
			for (const Json& c : capture.at("captured"))
			{
				for (const int byte : c.at("bytes").get<std::vector<int>>())
				{
					char hex[4] = {};
					std::snprintf(hex, sizeof hex, "%02x ", byte);
					text += hex;
				}
				text.back() = '\n';
			}
			return text;
		}

		void transformer(const Json& json)
		{
			run(client, "channel.set", {{"channel", channel}, {"inputTransformer", json}});
		}
	};

	Json module(Json rules, bool on = true)
	{
		return {{"on", on}, {"rules", std::move(rules)}};
	}
}

TEST_CASE("an input transformer that inserts past its buffers' capacity ends every note it plays", "[unit]")
{
	using graph::ProcessEvent;
	constexpr size_t capacity = 16;
	processors::InputTransformerProcessor processor(capacity);
	graph::EventBuffer events(capacity);
	const std::vector<LogicalRules> modules = {
		logicalRulesFromJson(rules({filter("type", "equal", "note")}, "insert", {action("subtype", "add", 1)}))};
	const auto event = [](ProcessEvent::Type type, int pitch)
	{
		ProcessEvent e;
		e.type = type;
		e.key = static_cast<uint8_t>(pitch);
		e.velocity = 40000;
		return e;
	};
	// Twice as many notes as fit, played back in reverse order.
	for (int pitch = 0; pitch < static_cast<int>(capacity); ++pitch)
		events.add(event(ProcessEvent::Type::NoteOn, pitch * 2));
	processor.process(events, modules);
	std::multiset<int> on;
	for (const ProcessEvent& e : events)
		if (e.type == ProcessEvent::Type::NoteOn)
			on.insert(e.key);
	CHECK(on.size() == capacity);
	events.clear();
	for (int pitch = static_cast<int>(capacity) - 1; pitch >= 0; --pitch)
		events.add(event(ProcessEvent::Type::NoteOff, pitch * 2));
	processor.process(events, modules);
	std::multiset<int> off;
	for (const ProcessEvent& e : events)
		if (e.type == ProcessEvent::Type::NoteOff)
			off.insert(e.key);
	CHECK(off == on);
}

TEST_CASE("a note's expression follows the note the input transformer made of it, also after its note-off", "[unit]")
{
	using graph::ProcessEvent;
	processors::InputTransformerProcessor processor(16);
	const Json isNote = filter("type", "equal", "note");
	// What the modules make of the events, one line each: "on 1 72", "expression 1 72".
	const auto played = [&processor](const std::vector<LogicalRules>& modules,
							const std::vector<std::pair<ProcessEvent::Type, int>>& in)
	{
		graph::EventBuffer events(16);
		for (const auto& [type, pitch] : in)
		{
			ProcessEvent e;
			e.type = type;
			e.channel = 1;
			e.key = static_cast<uint8_t>(pitch);
			e.velocity = 40000;
			e.parameterValue = 1.0;
			events.add(e);
		}
		processor.process(events, modules);
		std::vector<std::string> lines;
		for (const ProcessEvent& e : events)
		{
			std::string name = "expression";
			if (e.type == ProcessEvent::Type::NoteOn)
				name = "on";
			else if (e.type == ProcessEvent::Type::NoteOff)
				name = "off";
			lines.push_back(name + " " + std::to_string(e.channel) + " " + std::to_string(e.key));
		}
		return lines;
	};
	using Lines = std::vector<std::string>;
	constexpr ProcessEvent::Type on = ProcessEvent::Type::NoteOn;
	constexpr ProcessEvent::Type off = ProcessEvent::Type::NoteOff;
	constexpr ProcessEvent::Type expression = ProcessEvent::Type::NoteExpression;
	SECTION("transposed and on another channel")
	{
		const std::vector<LogicalRules> modules = {
			logicalRulesFromJson(rules({isNote}, "transform", {action("subtype", "add", 12)})),
			logicalRulesFromJson(rules({isNote}, "transform", {action("channel", "setFixed", 3)}))};
		CHECK(played(modules, {{on, 60}, {expression, 60}}) == Lines{"on 2 72", "expression 2 72"});
		// Released, it still fades where it sounds.
		CHECK(played(modules, {{off, 60}, {expression, 60}}) == Lines{"off 2 72", "expression 2 72"});
		// A key without a note-on through the rules: a note from before them, which plays as it came.
		CHECK(played(modules, {{expression, 61}}) == Lines{"expression 1 61"});
	}
	SECTION("inserted: the note and the one the rules add")
	{
		const std::vector<LogicalRules> modules = {
			logicalRulesFromJson(rules({isNote}, "insert", {action("subtype", "add", 7)}))};
		CHECK(played(modules, {{on, 60}, {expression, 60}}) ==
			Lines{"on 1 60", "on 1 67", "expression 1 60", "expression 1 67"});
	}
	SECTION("filtered out: no note, no expression")
	{
		const std::vector<LogicalRules> modules = {logicalRulesFromJson(rules({isNote}, "delete"))};
		CHECK(played(modules, {{on, 60}, {expression, 60}, {off, 60}, {expression, 60}}).empty());
	}
}

TEST_CASE("the input transformer drops a released key's expression once another key starts its note", "[unit]")
{
	using graph::ProcessEvent;
	processors::InputTransformerProcessor processor(16);
	// Every note on channel 3 (2): keys of channels 1 and 2 play the same note.
	const std::vector<LogicalRules> modules = {logicalRulesFromJson(
		rules({filter("type", "equal", "note")}, "transform", {action("channel", "setFixed", 3)}))};
	const auto played = [&processor, &modules](ProcessEvent::Type type, uint8_t channel)
	{
		graph::EventBuffer events(16);
		ProcessEvent e;
		e.type = type;
		e.channel = channel;
		e.key = 60;
		e.velocity = 40000;
		e.parameterValue = 1.0;
		events.add(e);
		processor.process(events, modules);
		std::vector<int> channels;
		for (const ProcessEvent& each : events)
			channels.push_back(each.channel);
		return channels;
	};
	CHECK(played(ProcessEvent::Type::NoteOn, 0) == std::vector<int>{2});
	CHECK(played(ProcessEvent::Type::NoteOff, 0) == std::vector<int>{2});
	CHECK(played(ProcessEvent::Type::NoteExpression, 0) == std::vector<int>{2}); // while it fades
	CHECK(played(ProcessEvent::Type::NoteOn, 1) == std::vector<int>{2});
	// The first key's release has ended: its expression would change the new note.
	CHECK(played(ProcessEvent::Type::NoteExpression, 0).empty());
	CHECK(played(ProcessEvent::Type::NoteExpression, 1) == std::vector<int>{2});
}

TEST_CASE("input transformers change what a track's MIDI input plays", "[integration]")
{
	LiveFixture f;
	const Json isNote = filter("type", "equal", "note");
	const Json up = rules({isNote}, "transform", {action("subtype", "add", 12)});

	SECTION("off by default; on in track mode, the note-off following its note-on")
	{
		CHECK(f.play({{0x90, 60, 100}}, {{0x80, 60, 0}}) == "90 3c 64\n80 3c 00\n");
		f.transformer({{"mode", "track"}, {"modules", Json::array({module(up)})}});
		CHECK(f.play({{0x90, 60, 100}}) == "90 48 64\n");
		// The note changes while it is held: its note-off still ends the note it started.
		f.transformer(
			{{"modules", Json::array({module(rules({isNote}, "transform", {action("subtype", "add", 1)}))})}});
		CHECK(f.play({}, {{0x80, 60, 0}}) == "80 48 00\n");
		f.transformer({{"mode", "off"}});
		CHECK(f.play({{0x90, 60, 100}}, {{0x80, 60, 0}}) == "90 3c 64\n80 3c 00\n");
	}
	SECTION("modules in order, those that are off left out")
	{
		f.transformer({{"mode", "track"},
			{"modules",
				{module(up), module(rules({isNote}, "transform", {action("subtype", "add", 1)}), false),
					module(rules({isNote}, "transform", {action("channel", "setFixed", 2)}))}}});
		CHECK(f.play({{0x90, 60, 100}}, {{0x80, 60, 0}}) == "91 48 64\n81 48 00\n");
	}
	SECTION("filter (delete), insert and insert exclusive")
	{
		f.transformer({{"mode", "track"},
			{"modules", Json::array({module(rules({filter("type", "equal", "pitchBend")}, "delete"))})}});
		CHECK(f.play({{0xE0, 0, 80}, {0xB0, 1, 5}}) == "b0 01 05\n");
		f.transformer({{"modules", Json::array({module(rules({isNote}, "insert", {action("subtype", "add", 7)}))})}});
		CHECK(f.play({{0x90, 60, 100}}, {{0x80, 60, 0}}) == "90 3c 64\n90 43 64\n80 3c 00\n80 43 00\n");
		f.transformer({{"modules",
			Json::array({module(rules({isNote}, "insertExclusive", {action("mainValue", "setFixed", 1)}))})}});
		CHECK(f.play({{0x90, 60, 100}, {0xB0, 1, 5}}, {{0x80, 60, 0}}) == "90 3c 01\n80 3c 00\n");
	}
	SECTION("an event a rule turns into a registered or assignable controller stays as it is: live input has none")
	{
		f.transformer({{"mode", "track"},
			{"modules",
				Json::array({module(rules({filter("type", "equal", "controller")}, "transform",
					{action("type", "setFixed", "registered")}))})}});
		CHECK(f.play({{0xB0, 1, 5}, {0x90, 60, 100}}) == "b0 01 05\n90 3c 64\n");
		f.transformer({{"modules",
			Json::array({module(rules(
				{filter("type", "equal", "pitchBend")}, "transform", {action("type", "setFixed", "assignable")}))})}});
		CHECK(f.play({{0xE0, 0, 80}}) == "e0 00 50\n");
	}
	SECTION("the rules filter the poly pressure of a held note, which otherwise follows its note-on")
	{
		f.transformer({{"mode", "track"},
			{"modules", Json::array({module(rules({filter("type", "equal", "polyPressure")}, "delete"))})}});
		CHECK(f.play({{0x90, 60, 100}}, {{0xA0, 60, 50}}) == "90 3c 64\n");
		CHECK(f.play({{0xA0, 60, 50}}, {{0x80, 60, 0}}) == "80 3c 00\n");
		f.transformer({{"modules", Json::array({module(up)})}});
		CHECK(f.play({{0x90, 60, 100}}, {{0xA0, 60, 50}}) == "90 48 64\na0 48 32\n");
		CHECK(f.play({}, {{0x80, 60, 0}}) == "80 48 00\n");
	}
	SECTION("a last event line counts the live events the lines before it let through")
	{
		// Every 2nd of the events the line sees, over the modules' events together: the lines go from left to
		// right, so Type is Note leaves the controllers out and the count finds the 2nd, 4th and 6th note
		// (docs/features/midi-rules.md, our reading: the manual leaves it open).
		const Json everySecond = rules({isNote, filter("lastEvent", "everyOther", "eventCounter", 2)}, "delete");
		f.transformer({{"mode", "track"}, {"modules", Json::array({module(everySecond)})}});
		CHECK(f.play({{0x90, 60, 100}, {0x90, 62, 100}, {0xB0, 1, 5}, {0x90, 64, 100}, {0x90, 65, 100}}) ==
			"90 3c 64\nb0 01 05\n90 40 64\n");
		// The count goes on over the modules' events: the 6th note of the run is the next one that comes.
		CHECK(f.play({{0x90, 67, 100}, {0x90, 69, 100}}) == "90 43 64\n");
		// Switching the module off and on starts it again, as changing its rules does.
		f.transformer({{"modules", Json::array({module(everySecond, false)})}});
		f.transformer({{"modules", Json::array({module(everySecond)})}});
		CHECK(f.play({{0x90, 60, 100}, {0x90, 62, 100}}) == "90 3c 64\n");
		f.transformer(
			{{"modules", Json::array({module(rules({isNote}, "transform", {action("subtype", "add", 1)}))})}});
		f.transformer({{"modules", Json::array({module(everySecond)})}});
		CHECK(f.play({{0x90, 60, 100}, {0x90, 62, 100}}) == "90 3c 64\n");
	}
	SECTION("presets turn events into others: a sustain pedal plays a bass drum, aftertouch modulation")
	{
		const Json presets = run(f.client, "midiRules.presets").at("presets");
		const auto preset = [&presets](const std::string& name)
		{
			for (const Json& p : presets)
				if (p.at("name") == name)
					return p.at("rules");
			return Json();
		};
		f.transformer(
			{{"mode", "track"}, {"modules", Json::array({module(preset("Input/Sustain pedal to bass drum"))})}});
		CHECK(f.play({{0xB0, 64, 127}}, {{0xB0, 64, 0}}) == "90 24 7f\n80 24 40\n");
		f.transformer({{"modules", Json::array({module(preset("Transform/Aftertouch to modulation"))})}});
		CHECK(f.play({{0xD0, 99}}) == "b0 01 63\n");
	}
	SECTION("project mode shares the project's modules, which are part of the project")
	{
		run(f.client, "midi.setInputTransformer", {{"modules", Json::array({module(up)})}});
		f.transformer({{"mode", "project"}, {"modules", Json::array({module(rules({}, "delete"))})}});
		CHECK(f.play({{0x90, 60, 100}}, {{0x80, 60, 0}}) == "90 48 64\n80 48 00\n");
		const Json project = run(f.client, "project.get");
		CHECK(project.at("inputTransformer")[0].at("rules") == toJson(logicalRulesFromJson(up)));
		run(f.client, "history.undo"); // the track's mode
		run(f.client, "history.undo"); // the project's modules
		CHECK(run(f.client, "project.get").at("inputTransformer")[0].at("on") == false);
		CHECK_THAT(
			reject(f.client, "midi.setInputTransformer", {{"modules", Json::array({module(rules({}, "select"))})}}),
			ContainsSubstring("don't select"));
		// Live input makes no parts, so it has no Copy or Extract either (#3375).
		for (const char* function : {"copy", "extractToTrack", "extractToLanes"})
		{
			INFO(function);
			CHECK_THAT(
				reject(f.client, "midi.setInputTransformer", {{"modules", Json::array({module(rules({}, function))})}}),
				ContainsSubstring("don't copy or extract"));
		}
		CHECK_THAT(reject(f.client, "midi.setInputTransformer",
					   {{"modules", Json::array({module(up), module(up), module(up), module(up), module(up)})}}),
			ContainsSubstring("at most 4"));
		// The message names the module that the engine refuses (#1143).
		Json unclosed = filter("type", "equal", "note");
		unclosed["open"] = 1;
		CHECK_THAT(reject(f.client, "midi.setInputTransformer",
					   {{"modules", Json::array({module(up), module(rules({unclosed}, "delete"))})}}),
			ContainsSubstring("modules[1].rules.filters: a bracket is opened and not closed"));
		// Live events have no position or length.
		for (const Json& timed :
			{rules({filter("length", "less", 60)}, "delete"), rules({filter("position", "bigger", 0)}, "delete"),
				rules({}, "transform", {action("position", "roundBy", 120)}),
				rules({}, "transform", {action("length", "setFixed", 60)})})
		{
			INFO(timed.dump());
			CHECK_THAT(reject(f.client, "midi.setInputTransformer", {{"modules", Json::array({module(timed)})}}),
				ContainsSubstring("no position or length"));
			CHECK_THAT(reject(f.client, "channel.set",
						   {{"channel", f.channel},
							   {"inputTransformer", {{"mode", "track"}, {"modules", Json::array({module(timed)})}}}}),
				ContainsSubstring("no position or length"));
		}
		// A last event line counts live input too, from when the modules are published: the input transformers take
		// one, and a count of 0, which finds nothing, is no.
		const Json counted = rules({filter("lastEvent", "everyOther", "eventCounter", 2)}, "delete");
		CHECK_NOTHROW(run(f.client, "midi.setInputTransformer", {{"modules", Json::array({module(counted)})}}));
		CHECK(run(f.client, "project.get").at("inputTransformer")[0].at("rules") ==
			toJson(logicalRulesFromJson(counted)));
		CHECK_THAT(
			reject(f.client, "midi.setInputTransformer",
				{{"modules",
					Json::array({module(rules({filter("lastEvent", "everyOther", "eventCounter", 0)}, "delete"))})}}),
			ContainsSubstring("parameter2"));
	}
	SECTION("saved with the project")
	{
		const gnubase::test::TempDir dir;
		const std::string path = (dir.path() / "t.dawproject").u8string();
		run(f.client, "midi.setInputTransformer", {{"modules", Json::array({module(up)})}});
		f.transformer({{"mode", "track"}, {"modules", Json::array({Json::object(), module(up)})}});
		const Json before = run(f.client, "project.get");
		run(f.client, "project.save", {{"path", path}});
		run(f.client, "project.new");
		run(f.client, "project.load", {{"path", path}});
		const Json after = run(f.client, "project.get");
		CHECK(after.at("inputTransformer") == before.at("inputTransformer"));
		for (const Json& channel : after.at("channels"))
			if (channel.at("id") == f.channel)
				CHECK(channel.at("inputTransformer").at("modules")[1] == module(toJson(logicalRulesFromJson(up))));
	}
	SECTION("only MIDI and instrument tracks have one")
	{
		const ObjectId audio = run(f.client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		CHECK_THAT(reject(f.client, "channel.set", {{"channel", audio}, {"inputTransformer", {{"mode", "track"}}}}),
			ContainsSubstring("only MIDI and instrument tracks"));
		CHECK_THAT(
			reject(f.client, "channel.set", {{"channel", f.channel}, {"inputTransformer", {{"mode", "sometimes"}}}}),
			ContainsSubstring("sometimes"));
	}
}
