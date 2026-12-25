// SPDX-License-Identifier: GPL-3.0-or-later
// The track list's level meters (#2891, docs/features/track-list.md, reference manual pp. 341, 467), driven with
// ui::Automation as MCP's UI tools drive the app.
#include "ui/automation.h"
#include "ui/widgetutils.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr float g_dark = -200.0F; // a silent meter's value

	// The project window on the dummy device with a sine of -6 dB on its inputs, which record-enabled tracks don't
	// monitor on their own.
	struct Meters
	{
		explicit Meters(bool directMonitoring = false)
		{
			app.appUi().showProject();
			app.call("audio.setDevice",
				{{"blockSize", 64}, {"directMonitoring", directMonitoring},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 1000.0}, {"Level", 0.5}}}}}});
			app.call("settings.set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
			app.call("settings.set", {{"key", "meter.fallback"}, {"value", 100.0}}); // dB per second
		}

		Json addTrack(Json parameters = Json::object())
		{
			parameters["type"] = parameters.value("type", "audio");
			return app.call("track.add", parameters);
		}

		void set(const Json& track, Json parameters)
		{
			parameters["channel"] = track.at("channel").at("id");
			app.call("channel.set", parameters);
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		static std::string meter(const Json& track)
		{
			return ".track-list listitem[value=\"" + std::to_string(track.at("track").at("id").get<uint64_t>()) +
				"\"] .track-meter ";
		}

		std::vector<float> bars(const Json& track)
		{
			std::vector<float> values;
			const Json found = elements(meter(track) + "meter");
			for (const Json& bar : found)
				values.push_back(
					ui::widgets::parse(bar.at("attributes").value("value", std::string())).value_or(1000.0F));
			return values;
		}

		bool clipped(const Json& track) { return !elements(meter(track) + ".track-clip.clipped").empty(); }

		// Plays on until the track's bars show the levels.
		bool shows(const Json& track, const std::vector<float>& expected)
		{
			return app.waitUntil(
				[&]
				{
					app.call("audio.render", {{"frames", 480}});
					return bars(track) == expected;
				});
		}

		test::UiApp app{{1000, 680}};
	};
}

TEST_CASE("a record-enabled track's meter shows its input with monitoring on and off", "[ui]")
{
	const bool direct = GENERATE(false, true);
	CAPTURE(direct);
	Meters meters(direct);
	const Json armed = meters.addTrack();
	const Json other = meters.addTrack();
	REQUIRE(meters.shows(armed, {g_dark, g_dark}));

	// Not monitoring: what it records, whatever its fader does.
	meters.set(armed, {{"recordEnable", true}, {"volume", -6.0}});
	REQUIRE(meters.shows(armed, {-6.0F, -6.0F}));
	CHECK(meters.bars(other) == std::vector<float>{g_dark, g_dark});

	// Monitoring: the channel's meter, after its fader; or the input's while the device plays it past the channel.
	meters.set(armed, {{"monitor", true}});
	if (direct)
		CHECK(meters.shows(armed, {-6.0F, -6.0F}));
	else
		CHECK(meters.shows(armed, {-12.0F, -12.0F}));
	meters.set(armed, {{"recordEnable", false}, {"monitor", false}});
	CHECK(meters.shows(armed, {g_dark, g_dark}));

	// Automatic monitoring as the tape machine does it: while the transport stands, not while it plays.
	meters.app.call("settings.set", {{"key", "audio.autoMonitoring"}, {"value", "tapeMachine"}});
	meters.set(armed, {{"recordEnable", true}});
	if (!direct)
		CHECK(meters.shows(armed, {-12.0F, -12.0F}));
	meters.app.call("transport.play");
	CHECK(meters.shows(armed, {-6.0F, -6.0F}));
	CHECK(meters.bars(other) == std::vector<float>{g_dark, g_dark});
}

TEST_CASE("a mono track's meter is one bar with the channel it records", "[ui]")
{
	Meters meters;
	const Json track = meters.addTrack({{"format", "mono"}});
	// The left channel has no port, the right one the sine.
	meters.app.call("bus.set", {{"bus", track.at("channel").at("input")}, {"ports", {"", "Input 2"}}});
	meters.set(track, {{"recordEnable", true}, {"inputChannel", 1}});
	REQUIRE(meters.shows(track, {-6.0F}));
	meters.set(track, {{"inputChannel", nullptr}}); // records the bus's first channel
	CHECK(meters.shows(track, {g_dark}));
	meters.set(track, {{"inputChannel", 1}});
	CHECK(meters.shows(track, {-6.0F}));

	// Tracks without a channel have no meter, and a MIDI track one bar.
	CHECK(meters.elements(".track-list .track-meter").size() == 1);
	const Json marker = meters.addTrack({{"type", "marker"}});
	const Json midi = meters.addTrack({{"type", "midi"}});
	REQUIRE(meters.app.waitUntil([&] { return meters.bars(midi).size() == 1; }));
	CHECK(meters.elements(Meters::meter(marker)).empty());
}

TEST_CASE("a track meter's clip mark stays until it is clicked", "[ui]")
{
	Meters meters;
	const Json track = meters.addTrack();
	meters.set(track, {{"recordEnable", true}});
	REQUIRE(meters.shows(track, {-6.0F, -6.0F}));
	CHECK(!meters.clipped(track));
	const Json bus = track.at("channel").at("input");
	meters.app.call("bus.set", {{"bus", bus}, {"pre", {{"gain", 12.0}}}});
	const auto clips = [&]
	{
		return meters.app.waitUntil(
			[&]
			{
				meters.app.call("audio.render", {{"frames", 480}});
				return meters.clipped(track);
			});
	};
	REQUIRE(clips());
	meters.set(track, {{"recordEnable", false}});
	REQUIRE(meters.shows(track, {g_dark, g_dark}));
	CHECK(meters.clipped(track));

	// The click resets it and is no click on the row.
	meters.app.ui().click(
		std::nullopt, {Meters::meter(track) + ".track-clip", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(meters.app.waitUntil([&] { return !meters.clipped(track); }));
	REQUIRE(meters.shows(track, {g_dark, g_dark}));
	CHECK(!meters.clipped(track));
	CHECK(meters.app.appUi().trackList()->selection().empty());

	// It lights again.
	meters.set(track, {{"recordEnable", true}});
	CHECK(clips());
}

TEST_CASE("only the meters of the rows in view are read", "[ui]")
{
	Meters meters;
	Json commands = Json::array();
	for (int i = 0; i < 30; ++i)
		commands.push_back({{"command", "track.add"}, {"parameters", {{"type", "audio"}}}});
	const Json added =
		meters.app.call("history.transaction", {{"description", "Add tracks"}, {"commands", commands}}).at("results");
	const Json& first = added.at(0);
	const Json& last = added.at(29);
	REQUIRE(meters.app.waitUntil([&] { return meters.bars(first).size() == 2; }));
	CHECK(meters.elements(".track-list .track-meter").size() == 30);
	CHECK(meters.elements(".track-list .track-meter meter").size() < 60);
	CHECK(meters.bars(last).empty());

	// Scrolled into view by selecting down to it, it shows its level.
	meters.set(last, {{"recordEnable", true}});
	meters.app.appUi().trackList()->select({added.at(28).at("track").at("id").get<uint64_t>()});
	meters.app.appUi().trackList()->actions().at("track.selectNext")();
	CHECK(meters.shows(last, {-6.0F, -6.0F}));
}

TEST_CASE("the track list draws the meters at the rows' right edge", "[ui]")
{
	Meters meters;
	test::UiApp& app = meters.app;
	app.setDpRatio(1.0F);
	app.call("settings.set", {{"key", "meter.fallback"}, {"value", 1.0}}); // stands still while the image is taken
	const Json stereo = meters.addTrack({{"name", "Stereo"}});
	const Json mono = meters.addTrack({{"name", "Mono"}, {"format", "mono"}});
	meters.addTrack({{"name", "Dark"}});
	for (const Json* track : {&stereo, &mono})
		meters.set(*track, {{"recordEnable", true}});
	REQUIRE(meters.shows(stereo, {-6.0F, -6.0F}));
	REQUIRE(meters.shows(mono, {-6.0F}));

	const ui::Image window = app.screenshot("track-list-meters-window", {1000, 680});
	const Json area = meters.elements(".track-list .track-rows").at(0).at("box");
	const int x = area.at("x").get<int>();
	const int y = area.at("y").get<int>();
	ui::Image rows{area.at("width").get<int>(), 120, {}};
	REQUIRE(x + rows.width <= window.width);
	REQUIRE(y + rows.height <= window.height);
	for (int line = y; line < y + rows.height; ++line)
	{
		const auto begin = window.pixels.begin() + (((static_cast<std::ptrdiff_t>(line) * window.width) + x) * 4);
		rows.pixels.insert(rows.pixels.end(), begin, begin + (static_cast<std::ptrdiff_t>(rows.width) * 4));
	}
	test::UiApp::checkGolden("track-list-meters", rows, 200); // 140 pixels beside the meters on lavapipe
}
