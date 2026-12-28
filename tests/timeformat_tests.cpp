// SPDX-License-Identifier: GPL-3.0-or-later
// Time formats for rulers and position displays (#84): positions read as the engine converts them, and ruler marks
// at the positions the engine has for bars, beats, seconds, frames and samples, also across tempo and signature
// changes; positions and lengths typed into position displays.
#include "engine/schema.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"
#include "ui/timeformat.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using time::g_ticksPerQuarter;

namespace
{
	// 120 BPM in 4/4 for two bars, then 60 BPM in 3/4.
	ui::TimeContext changingContext()
	{
		ui::TimeContext context;
		context.tempo = time::TempoMap({{0, 120.0, false}, {8 * g_ticksPerQuarter, 60.0, false}});
		context.signatures = time::SignatureMap({{0, {4, 4}}, {2, {3, 4}}});
		context.sampleRate = 44100.0;
		return context;
	}

	std::vector<ui::RulerMark> marks(
		ui::TimeFormat format, const ui::TimeContext& context, double from, double to, double minimum)
	{
		std::vector<ui::RulerMark> marks;
		ui::rulerScale(format, context).marks(from, to, minimum, marks);
		return marks;
	}

	std::vector<ui::RulerMark> labelled(const std::vector<ui::RulerMark>& all)
	{
		std::vector<ui::RulerMark> majors;
		for (const ui::RulerMark& mark : all)
			if (!mark.label.empty())
				majors.push_back(mark);
		return majors;
	}
}

TEST_CASE("time formats have names for commands and settings", "[unit]")
{
	for (const ui::TimeFormat format : {ui::TimeFormat::BarsBeats, ui::TimeFormat::Seconds, ui::TimeFormat::Timecode,
			 ui::TimeFormat::Samples, ui::TimeFormat::UserFrames})
		CHECK(ui::timeFormatFromName(ui::timeFormatName(format)) == format);
	CHECK(ui::timeFormatName(ui::TimeFormat::BarsBeats) == "barsBeats");
	CHECK(ui::timeFormatName(ui::TimeFormat::UserFrames) == "userFrames");
	CHECK(!ui::timeFormatFromName("bars").has_value());
}

TEST_CASE("positions read in every time format as the engine converts them", "[unit]")
{
	const ui::TimeContext context = changingContext();
	for (const time::Samples sample : {time::Samples{0}, time::Samples{22050}, time::Samples{176400},
			 time::Samples{176400 + 44100 + 441}, time::Samples{1234567}})
	{
		INFO("sample " << sample);
		const double seconds = static_cast<double>(sample) / context.sampleRate;
		const time::BarsBeats position =
			context.signatures.toBarsBeats(context.tempo.toTicks(sample, context.sampleRate));
		std::array<char, 32> padded{};
		REQUIRE(std::snprintf(padded.data(), padded.size(), "%04lld.%02d.%02d.%03d",
					static_cast<long long>(position.bar + 1), position.beat + 1, position.sixteenth + 1,
					position.tick) > 0);
		CHECK(ui::formatTime(ui::TimeFormat::BarsBeats, seconds, context) == padded.data());
		CHECK(ui::formatTime(ui::TimeFormat::Seconds, seconds, context) == time::formatSeconds(seconds));
		CHECK(ui::formatTime(ui::TimeFormat::Timecode, seconds, context) ==
			time::formatTimecode(time::toTimecode(seconds, time::g_fps25), time::g_fps25));
		CHECK(ui::formatTime(ui::TimeFormat::Samples, seconds, context) == std::to_string(sample));
		CHECK(ui::formatTime(ui::TimeFormat::UserFrames, seconds, context) ==
			time::formatTimecode(time::toTimecode(seconds, {30, false, false}), {30, false, false}));
	}
	// Two bars of 4/4 at 120 BPM take 4 seconds; then a quarter takes a second.
	CHECK(ui::formatTime(ui::TimeFormat::BarsBeats, 4.0, context) == "0003.01.01.000");
	CHECK(ui::formatTime(ui::TimeFormat::BarsBeats, 5.0, context) == "0003.02.01.000");
	CHECK(ui::formatTime(ui::TimeFormat::Seconds, 5.0, context) == "0:00:05.000");
	CHECK(ui::formatTime(ui::TimeFormat::Timecode, 5.5, context) == "00:00:05:12");
	CHECK(ui::formatTime(ui::TimeFormat::Samples, 5.0, context) == "220500");

	// The project's frame rate, e.g. drop-frame timecode, and the user's own.
	ui::TimeContext drop = context;
	drop.frameRate = time::g_fps30PullDownDrop;
	drop.userFramesPerSecond = 24;
	CHECK(ui::formatTime(ui::TimeFormat::Timecode, 60.07, drop) == "00:01:00;02");
	CHECK(ui::formatTime(ui::TimeFormat::UserFrames, 1.5, drop) == "00:00:01:12");
}

TEST_CASE("bars and beats on the ruler are where the tempo and signature maps put them", "[unit]")
{
	const ui::TimeContext context = changingContext();
	// Labels at least 1.5 seconds apart: a label every bar, 2 seconds in 4/4 at 120 BPM, 3 in 3/4 at 60.
	const std::vector<ui::RulerMark> bars = labelled(marks(ui::TimeFormat::BarsBeats, context, 0.0, 12.0, 1.5));
	REQUIRE(bars.size() == 5);
	const std::vector<double> starts{0.0, 2.0, 4.0, 7.0, 10.0};
	for (size_t i = 0; i < bars.size(); ++i)
	{
		CHECK(bars[i].position == Catch::Approx(starts[i]));
		CHECK(bars[i].label == std::to_string(i + 1));
	}
	// Beats between them as minor ticks: four in a bar of 4/4, three in 3/4.
	const std::vector<ui::RulerMark> all = marks(ui::TimeFormat::BarsBeats, context, 0.0, 6.9, 1.5);
	CHECK(all.size() == 4 + 4 + 3);
	CHECK(all[1].position == Catch::Approx(0.5));
	CHECK(all[9].position == Catch::Approx(5.0));

	// Zoomed in, every beat is labelled, the first of a bar with the bar only.
	const std::vector<ui::RulerMark> beats = labelled(marks(ui::TimeFormat::BarsBeats, context, 3.0, 6.5, 0.4));
	REQUIRE(beats.size() == 5);
	CHECK(beats[0].label == "2.3");
	CHECK(beats[1].label == "2.4");
	CHECK(beats[2].label == "3");
	CHECK(beats[3].label == "3.2");
	CHECK(beats[3].position == Catch::Approx(5.0));
	CHECK(beats[4].label == "3.3");

	// Further in: sixteenths, then display ticks.
	const std::vector<ui::RulerMark> sixteenths = labelled(marks(ui::TimeFormat::BarsBeats, context, 0.0, 0.5, 0.1));
	REQUIRE(sixteenths.size() == 4);
	CHECK(sixteenths[1].label == "1.1.2");
	CHECK(sixteenths[1].position == Catch::Approx(0.125));
	const std::vector<ui::RulerMark> ticks = labelled(marks(ui::TimeFormat::BarsBeats, context, 0.0, 0.1, 0.06));
	REQUIRE(ticks.size() >= 2);
	CHECK(ticks[1].label == "1.1.1.60");

	// Zoomed out, every fourth bar (as far apart as the shortest bars at the fastest tempo need), and nothing before
	// the project start.
	const std::vector<ui::RulerMark> far = labelled(marks(ui::TimeFormat::BarsBeats, context, -10.0, 40.0, 5.0));
	REQUIRE(far.size() >= 3);
	CHECK(far[0].position == 0.0);
	CHECK(far[1].label == "5");
	CHECK(far[1].position == Catch::Approx(10.0));
	CHECK(far[2].label == "9");
}

TEST_CASE("seconds, timecode and samples on the ruler step in round units", "[unit]")
{
	const ui::TimeContext context = changingContext();

	const std::vector<ui::RulerMark> seconds = labelled(marks(ui::TimeFormat::Seconds, context, 0.0, 30.0, 4.0));
	REQUIRE(seconds.size() == 6);
	CHECK(seconds[1].position == 5.0);
	CHECK(seconds[1].label == "0:00:05");
	const std::vector<ui::RulerMark> milliseconds = labelled(marks(ui::TimeFormat::Seconds, context, 1.0, 1.1, 0.015));
	REQUIRE(milliseconds.size() >= 4);
	CHECK(milliseconds[1].position == Catch::Approx(1.02));
	CHECK(milliseconds[1].label == "0:00:01.020");

	// Timecode at 25 fps: whole frames, then whole seconds and minutes.
	const std::vector<ui::RulerMark> frames = labelled(marks(ui::TimeFormat::Timecode, context, 0.0, 1.0, 0.15));
	REQUIRE(frames.size() == 5);
	CHECK(frames[1].position == Catch::Approx(0.2));
	CHECK(frames[1].label == "00:00:00:05");
	const std::vector<ui::RulerMark> minutes = labelled(marks(ui::TimeFormat::Timecode, context, 0.0, 300.0, 50.0));
	REQUIRE(minutes.size() == 5);
	CHECK(minutes[1].position == Catch::Approx(60.0));
	CHECK(minutes[1].label == "00:01:00:00");

	// Samples in decimal steps.
	const std::vector<ui::RulerMark> samples = labelled(marks(ui::TimeFormat::Samples, context, 0.0, 1.0, 0.2));
	REQUIRE(samples.size() == 5);
	CHECK(samples[1].label == "10000");
	CHECK(samples[1].position == Catch::Approx(10000.0 / 44100.0));
}

TEST_CASE("a ruler on a quarter-note axis labels its marks in the real times of the tempo map", "[unit]")
{
	// The list editor gives its ruler the scale for an axis in quarter notes, as the event display's time axis is
	// linear in ticks; the marks in a time format are the real times at their positions, so that they follow the
	// tempo (reference manual p. 70), the same times the list editor's columns show there.
	ui::TimeContext context; // 120 BPM
	context.tempo = time::TempoMap(120.0);
	std::vector<ui::RulerMark> quarters;
	ui::rulerScaleInQuarters(ui::TimeFormat::Seconds, context).marks(0.0, 8.0, 2.0, quarters);
	const std::vector<ui::RulerMark> seconds = labelled(quarters);
	REQUIRE(seconds.size() == 4); // every second, 0 to 3, labels 2 quarters (a second at 120 BPM) apart
	for (const ui::RulerMark& mark : seconds)
	{
		const double at = context.tempo.toSecondsExact(mark.position * g_ticksPerQuarter);
		CHECK(ui::formatTime(ui::TimeFormat::Seconds, at, context) == mark.label + ".000"); // the columns' time there
	}
	CHECK(seconds[1].label == "0:00:01");
	CHECK(seconds[1].position == Catch::Approx(2.0)); // two quarters at 120 BPM are one second

	// With a tempo change the marks lie where the tempo map puts them: 8 quarters at 120 BPM take 4 seconds, then a
	// quarter takes a second. A label every second would be only one quarter apart from 8 quarters on, so past the
	// change every other one is a minor tick and the labels stay 2 quarters apart.
	const ui::TimeContext changed = changingContext();
	quarters.clear();
	ui::rulerScaleInQuarters(ui::TimeFormat::Seconds, changed).marks(0.0, 16.0, 2.0, quarters);
	const std::vector<ui::RulerMark> after = labelled(quarters);
	REQUIRE(after.size() == 8); // every second to the change, then every other second: 0 to 4, 6, 8 and 10
	for (const ui::RulerMark& mark : after)
	{
		const double at = changed.tempo.toSecondsExact(mark.position * g_ticksPerQuarter);
		CHECK(ui::formatTime(ui::TimeFormat::Seconds, at, changed) == mark.label + ".000");
	}
	for (size_t i = 1; i < after.size(); ++i)
		CHECK(after[i].position - after[i - 1].position >= 2.0 * (1.0 - 1e-6));
	CHECK(after[5].label == "0:00:06");
	CHECK(after[5].position == Catch::Approx(10.0)); // 8 quarters at 120 BPM, then 2 quarters at 60 BPM

	// Bars and beats still lie where the signatures put them: 4/4, 4/4, then 3/4 from bar 3, so bars 1 to 5 start
	// at quarters 0, 4, 8, 11 and 14.
	quarters.clear();
	ui::rulerScaleInQuarters(ui::TimeFormat::BarsBeats, changed).marks(0.0, 16.0, 3.0, quarters);
	const std::vector<ui::RulerMark> bars = labelled(quarters);
	REQUIRE(bars.size() == 5);
	const std::vector<double> starts{0.0, 4.0, 8.0, 11.0, 14.0};
	for (size_t i = 0; i < bars.size(); ++i)
	{
		CHECK(bars[i].position == Catch::Approx(starts[i]));
		CHECK(bars[i].label == std::to_string(i + 1));
	}
}

TEST_CASE("labelled ruler marks are never closer than asked, across a tempo change", "[unit]")
{
	// A speeding-up and a slowing-down map. On a quarter-note axis, where the marks are made in real seconds, a
	// slower tempo later in the range brings labels closer than asked unless the scale demotes them.
	ui::TimeContext speeding;
	speeding.tempo = time::TempoMap({{0, 60.0, false}, {16 * g_ticksPerQuarter, 240.0, true}});
	ui::TimeContext slowing;
	slowing.tempo = time::TempoMap({{0, 240.0, false}, {16 * g_ticksPerQuarter, 60.0, false}});
	for (const ui::TimeContext& context : {speeding, slowing})
		for (const ui::TimeFormat format : {ui::TimeFormat::BarsBeats, ui::TimeFormat::Seconds,
				 ui::TimeFormat::Timecode, ui::TimeFormat::Samples, ui::TimeFormat::UserFrames})
			for (const double minimum : {0.01, 0.3, 2.0, 45.0})
			{
				INFO(ui::timeFormatName(format) << ", minimum " << minimum);
				const std::vector<ui::RulerMark> majors =
					labelled(marks(format, context, 0.0, 200.0 * minimum, minimum));
				REQUIRE(majors.size() >= 2);
				for (size_t i = 1; i < majors.size(); ++i)
					CHECK(majors[i].position - majors[i - 1].position >= minimum * (1.0 - 1e-6));
				// The same on a quarter-note axis, as the list editor gives its ruler.
				std::vector<ui::RulerMark> inQuarters;
				ui::rulerScaleInQuarters(format, context).marks(0.0, 200.0 * minimum, minimum, inQuarters);
				const std::vector<ui::RulerMark> quarterMajors = labelled(inQuarters);
				REQUIRE(quarterMajors.size() >= 2);
				for (size_t i = 1; i < quarterMajors.size(); ++i)
					CHECK(quarterMajors[i].position - quarterMajors[i - 1].position >= minimum * (1.0 - 1e-6));
			}
}

TEST_CASE("positions typed in every time format read back as the engine converts them", "[unit]")
{
	const ui::TimeContext context = changingContext();
	for (const ui::TimeFormat format : {ui::TimeFormat::BarsBeats, ui::TimeFormat::Seconds, ui::TimeFormat::Timecode,
			 ui::TimeFormat::Samples, ui::TimeFormat::UserFrames})
		for (const double seconds : {0.0, 4.0, 5.4, 61.2}) // on frames and display ticks
		{
			INFO(ui::timeFormatName(format) << " at " << seconds);
			const std::optional<double> typed =
				ui::parseTime(format, ui::formatTime(format, seconds, context), context);
			REQUIRE(typed.has_value());
			CHECK(typed.value_or(-1.0) == Catch::Approx(seconds).margin(1e-6));
		}

	// What is left out counts from the start of the bar, minute or second.
	CHECK(ui::parseTime(ui::TimeFormat::BarsBeats, "3", context) == Catch::Approx(4.0));
	CHECK(ui::parseTime(ui::TimeFormat::BarsBeats, "3.2", context) == Catch::Approx(5.0));
	CHECK(ui::parseTime(ui::TimeFormat::BarsBeats, " 3 2 1 0 ", context) == Catch::Approx(5.0));
	CHECK(ui::parseTime(ui::TimeFormat::Seconds, "5", context) == Catch::Approx(5.0));
	CHECK(ui::parseTime(ui::TimeFormat::Seconds, "1:30.5", context) == Catch::Approx(90.5));
	CHECK(ui::parseTime(ui::TimeFormat::Timecode, "00:00:05:12", context) == Catch::Approx(5.48));
	CHECK(ui::parseTime(ui::TimeFormat::Timecode, "1:00", context) == Catch::Approx(1.0));
	CHECK(ui::parseTime(ui::TimeFormat::Samples, "88200", context) == Catch::Approx(2.0));

	// Text that isn't a position.
	for (const char* text : {"", "abc", "0.1.1.0", "1.0", "-5", "1..2", "1.2.3.4.5"})
	{
		INFO(text);
		CHECK(!ui::parseTime(ui::TimeFormat::BarsBeats, text, context).has_value());
	}
	CHECK(!ui::parseTime(ui::TimeFormat::Seconds, "1:2:3:4", context).has_value());
	CHECK(!ui::parseTime(ui::TimeFormat::Timecode, "00:00:01:25", context).has_value()); // 25 fps: frames 0 to 24
	CHECK(!ui::parseTime(ui::TimeFormat::Samples, "12.5", context).has_value());

	// More hours than a timecode holds aren't cut to fewer (#457): 2^32 + 1 hours aren't one hour.
	CHECK(ui::parseTime(ui::TimeFormat::Timecode, "2147483647:00:00:00", context) ==
		Catch::Approx(2147483647.0 * 3600.0));
	CHECK(!ui::parseTime(ui::TimeFormat::Timecode, "2147483648:00:00:00", context).has_value());
	CHECK(!ui::parseTime(ui::TimeFormat::Timecode, "4294967297:00:00:00", context).has_value());
	CHECK(!ui::parseTime(ui::TimeFormat::UserFrames, "4294967297:00:00:00", context).has_value());
}

TEST_CASE("the ruler's marks count from the project setup's start time and bar offset", "[unit]")
{
	ui::TimeContext context; // 120 BPM in 4/4: a bar every 2 seconds
	context.startTime = 3602.5;
	context.barOffset = -4;

	// Seconds and timecode label their round steps from the start time, which puts them off the project's seconds.
	const std::vector<ui::RulerMark> seconds = labelled(marks(ui::TimeFormat::Seconds, context, 0.0, 30.0, 4.0));
	REQUIRE(seconds.size() >= 2);
	CHECK(seconds[0].position == Catch::Approx(2.5));
	CHECK(seconds[0].label == "1:00:05");
	CHECK(seconds[1].position == Catch::Approx(7.5));
	const std::vector<ui::RulerMark> minutes = labelled(marks(ui::TimeFormat::Timecode, context, 0.0, 300.0, 50.0));
	REQUIRE(minutes.size() >= 2);
	CHECK(minutes[0].position == Catch::Approx(57.5));
	CHECK(minutes[0].label == "01:01:00:00");

	// Bars count from the bar offset, through zero and negative bars, at the bars' own positions.
	const std::vector<ui::RulerMark> bars = labelled(marks(ui::TimeFormat::BarsBeats, context, 0.0, 10.0, 1.5));
	REQUIRE(bars.size() == 5);
	const std::vector<std::string> labels{"-3", "-2", "-1", "0", "1"};
	for (size_t i = 0; i < bars.size(); ++i)
	{
		CHECK(bars[i].position == Catch::Approx(2.0 * static_cast<double>(i)));
		CHECK(bars[i].label == labels[i]);
	}
}

TEST_CASE("bars and beats have the same number of digits everywhere a transport goes (#3162)", "[unit]")
{
	ui::TimeContext context; // 120 BPM, 4/4: a display tick is 1/960 of a second
	const auto text = [&context](double seconds)
	{ return ui::formatTime(ui::TimeFormat::BarsBeats, seconds, context); };
	CHECK(text(0.0) == "0001.01.01.000");
	CHECK(text(3.0 / 960) == "0001.01.01.003");
	CHECK(text(40.0 / 960) == "0001.01.01.040");
	CHECK(text(119.0 / 960) == "0001.01.01.119");
	CHECK(text(2.0 * 9998) == "9999.01.01.000");
	CHECK(text(2.0 * 9999) == "10000.01.01.000"); // longer, but whole
	context.barOffset = -1000;
	CHECK(text(0.0) == "-999.01.01.000");
	CHECK(text(2.0 * 999) == "0000.01.01.000");
	CHECK(text(2.0 * 998) == "-001.01.01.000");
	CHECK(ui::formatLength(ui::TimeFormat::BarsBeats, 0.0, 2.5, context) == "0001.01.00.000");
	context.barOffset = 0;
	CHECK(ui::parseTime(ui::TimeFormat::BarsBeats, "3.2", context) == Catch::Approx(4.5));
	CHECK(ui::parseTime(ui::TimeFormat::BarsBeats, "0003.02.01.000", context) == Catch::Approx(4.5));
}

TEST_CASE("bars before bar 1 of a negative bar offset are typed with a minus sign", "[unit]")
{
	ui::TimeContext context;
	context.barOffset = -4;
	CHECK(ui::formatTime(ui::TimeFormat::BarsBeats, 0.0, context) == "-003.01.01.000");
	for (const double seconds : {0.0, 1.5, 2.0, 7.25, 10.0})
	{
		INFO(seconds);
		const std::optional<double> typed = ui::parseTime(
			ui::TimeFormat::BarsBeats, ui::formatTime(ui::TimeFormat::BarsBeats, seconds, context), context);
		REQUIRE(typed.has_value());
		CHECK(typed.value_or(-1.0) == Catch::Approx(seconds));
	}
	CHECK(ui::parseTime(ui::TimeFormat::BarsBeats, "-3.2", context) == Catch::Approx(0.5));
	CHECK(!ui::parseTime(ui::TimeFormat::BarsBeats, "-4", context).has_value()); // before the project start
	CHECK(!ui::parseTime(ui::TimeFormat::BarsBeats, "-", context).has_value());
	CHECK(!ui::parseTime(ui::TimeFormat::BarsBeats, "1.-2", context).has_value());
	// Lengths have no minus.
	CHECK(!ui::parseLength(ui::TimeFormat::BarsBeats, "-1", 0.0, context).has_value());
}

TEST_CASE("lengths read as bars and beats from their start, or as times in the other formats", "[unit]")
{
	const ui::TimeContext context = changingContext();
	// Five quarters from the third one: a bar and a beat of 4/4 at 120 BPM.
	CHECK(ui::formatLength(ui::TimeFormat::BarsBeats, 1.0, 3.5, context) == "0001.01.00.000");
	CHECK(ui::formatLength(ui::TimeFormat::BarsBeats, 1.0, 1.0, context) == "0000.00.00.000");
	CHECK(ui::formatLength(ui::TimeFormat::Seconds, 1.0, 3.5, context) == "0:00:02.500");
	CHECK(ui::formatLength(ui::TimeFormat::Samples, 1.0, 3.5, context) == "110250");
	CHECK(ui::parseLength(ui::TimeFormat::BarsBeats, "1.1.0.0", 1.0, context) == Catch::Approx(2.5));
	CHECK(ui::parseLength(ui::TimeFormat::BarsBeats, "1", 1.0, context) == Catch::Approx(2.0));
	// Past the tempo change at bar 3 a beat takes a second.
	CHECK(ui::parseLength(ui::TimeFormat::BarsBeats, "0.3", 3.0, context) == Catch::Approx(1.0 + 1.0));
	CHECK(ui::parseLength(ui::TimeFormat::Seconds, "2.5", 2.0, context) == Catch::Approx(2.5));
	CHECK(ui::parseLength(ui::TimeFormat::Timecode, "00:00:01:00", 2.0, context) == Catch::Approx(1.0));
	CHECK(!ui::parseLength(ui::TimeFormat::BarsBeats, "x", 2.0, context).has_value());
}

TEST_CASE("lengths in bars count the bars from their start across signature changes", "[unit]")
{
	// 4/4 for two bars, then 3/4: at 120 BPM bars start at 0, 2 and 4 seconds, then every 1.5 seconds.
	ui::TimeContext context;
	context.signatures = gnubase::time::SignatureMap({{0, {4, 4}}, {2, {3, 4}}});
	// From the third beat of bar 2 to the third beat of bar 4: two bars, one of them 3/4.
	CHECK(ui::formatLength(ui::TimeFormat::BarsBeats, 3.0, 6.5, context) == "0002.00.00.000");
	CHECK(ui::formatLength(ui::TimeFormat::BarsBeats, 3.0, 7.0, context) == "0002.01.00.000");
	CHECK(ui::parseLength(ui::TimeFormat::BarsBeats, "2", 3.0, context) == Catch::Approx(3.5));
	CHECK(ui::parseLength(ui::TimeFormat::BarsBeats, "2.1", 3.0, context) == Catch::Approx(4.0));
}

TEST_CASE("the time context comes from the project as project.get returns it", "[unit]")
{
	const engine::Json project = {{"sampleRate", 44100.0},
		{"tempo",
			{{{"position", 0}, {"bpm", 120.0}, {"ramp", false}},
				{{"position", 8 * g_ticksPerQuarter}, {"bpm", 60.0}, {"ramp", false}}}},
		{"signatures",
			{{{"bar", 0}, {"numerator", 4}, {"denominator", 4}}, {{"bar", 2}, {"numerator", 3}, {"denominator", 4}}}}};
	ui::TimeContext context;
	REQUIRE(ui::readTimeContext(project, context));
	CHECK(context.sampleRate == 44100.0);
	CHECK(context.tempo == changingContext().tempo);
	CHECK(context.signatures == changingContext().signatures);
	CHECK(!ui::readTimeContext(
		{{"sampleRate", 48000.0}, {"tempo", engine::Json::array()}, {"signatures", engine::Json::array()}}, context));
	CHECK(context.sampleRate == 44100.0); // unchanged
	// Without a sample rate, the frame rate, start time and bar offset stay as they were too (#537).
	engine::Json noRate = project;
	noRate.erase("sampleRate");
	noRate["frameRate"] = "30";
	noRate["startTime"] = 10.0;
	noRate["barOffset"] = 2;
	CHECK(!ui::readTimeContext(noRate, context));
	CHECK(context.frameRate.framesPerSecond == 25);
	CHECK(context.startTime == 0.0);
	CHECK(context.barOffset == 0);
}

TEST_CASE("the event colors' Grid Match counts the grid from each bar's start, as quantize does", "[unit]")
{
	// Quantize lays its grid lines from each bar's start (midi/quantize.cpp's addBar), so after a bar whose length
	// isn't a multiple of the grid, a grid line no longer falls on a multiple of the grid from the project's start.
	// A 7/8 bar with a 1/4 grid is the case: its next bar's downbeat lies at 3.5 quarters.
	ui::TimeContext context;
	context.signatures = time::SignatureMap({{0, {7, 8}}, {1, {4, 4}}});
	const int64_t grid = g_ticksPerQuarter;             // 1/4
	const int64_t downbeat = 7 * g_ticksPerQuarter / 2; // the bar after the 7/8 one starts here
	CHECK(downbeat % grid != 0);                        // off the multiples of the grid from the project's start
	// The 7/8 bar's own start and the next bar's downbeat are both on the grid, in their bars' first cells.
	CHECK(ui::gridMatchCell(0, grid, context, 16) == 0);
	CHECK(ui::gridMatchCell(downbeat, grid, context, 16) == 0);
	// A note inside the 7/8 bar that isn't on the grid (an eighth in), and one a tick after the downbeat, are off it.
	CHECK(!ui::gridMatchCell(g_ticksPerQuarter / 2, grid, context, 16).has_value());
	CHECK(!ui::gridMatchCell(downbeat + 1, grid, context, 16).has_value());
	// In the 4/4 bar after it, the cells count from that bar's start.
	const int64_t second = downbeat + (4 * g_ticksPerQuarter);
	CHECK(ui::gridMatchCell(second + (2 * grid), grid, context, 16) == 2);
	CHECK(!ui::gridMatchCell(second + (2 * grid) + 1, grid, context, 16).has_value());
	// A bad grid leaves every position off the grid.
	CHECK(!ui::gridMatchCell(0, 0, context, 16).has_value());
}

TEST_CASE("an editor view's ruler time format follows the project's while it is \"project\"", "[unit]")
{
	// editor.set's timeFormat (reference manual pp. 1132, 69): the view's own, or the project's primary time format
	// (project.get's timeFormat) while it is "project".
	const engine::Json project = {{"timeFormat", "timecode"}};
	CHECK(ui::editorTimeFormat({{"timeFormat", "project"}}, project) == ui::TimeFormat::Timecode);
	CHECK(ui::editorTimeFormat({{"timeFormat", "samples"}}, project) == ui::TimeFormat::Samples);
	CHECK(ui::editorTimeFormat(engine::Json::object(), {{"timeFormat", "userFrames"}}) == ui::TimeFormat::UserFrames);
	// An unknown name in the view falls back to the project's, and none in the project to bars and beats.
	CHECK(ui::editorTimeFormat({{"timeFormat", "bars"}}, project) == ui::TimeFormat::Timecode);
	CHECK(ui::editorTimeFormat({{"timeFormat", "project"}}, engine::Json::object()) == ui::TimeFormat::BarsBeats);
}
