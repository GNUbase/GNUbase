// SPDX-License-Identifier: GPL-3.0-or-later
// The mixer's value controls in the channel settings window (docs/features/mixer-window.md), driven with
// ui::Automation as MCP's UI tools drive them: the volume scale of faders and send levels, the values that knobs show
// and take typed, the equalizer's curve display and the gain reduction bars.
#include "testutils/layoutprobe.h"
#include "ui/automation.h"
#include "ui/mixer.h"
#include "uiapp.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;

namespace
{
	// An audio track that monitors a sine on the device input, rendered offline, and an effect track, with the audio
	// track's channel in the channel settings window, which shows all sections.
	struct Settings
	{
		test::UiApp app{{1200, 900}};
		uint64_t track = 0;
		uint64_t channel = 0;
		uint64_t effect = 0;
		std::optional<ui::WindowId> window;

		Settings()
		{
			app.appUi().showProject();
			app.call("audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 60},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 1000.0}, {"Level", 0.5}}}}}});
			const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}});
			track = added.at("track").at("id").get<uint64_t>();
			channel = added.at("channel").at("id").get<uint64_t>();
			effect = app.call("track.add", {{"type", "effect"}}).at("channel").at("id").get<uint64_t>();
			set({{"monitor", true}});
			REQUIRE(app.waitUntil([&]
				{ return !app.ui().dom({}, "[track=\"" + std::to_string(track) + "\"]", 0).at("elements").empty(); }));
			REQUIRE(app.appUi().openChannelSettings(track) != nullptr);
			window = app.appUi().channelSettingsWindow();
			REQUIRE(app.waitUntil([&] { return found("fader") == 1; }));
			app.setDpRatio(1.0F);
		}

		size_t found(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements").size(); }

		Json element(const std::string& selector)
		{
			const Json elements = app.ui().dom(window, selector, 0).at("elements");
			INFO(selector);
			REQUIRE(elements.size() == 1);
			return elements.at(0);
		}

		std::string text(const std::string& selector) { return element(selector).at("text").get<std::string>(); }
		double value(const std::string& selector) { return test::controlValue(app, window, selector); }

		// How much of a strip module's gain reduction bar shows, in pixels.
		double reduction(const std::string& module)
		{
			const std::string shown = ".mixer-reduction[module=" + module + "]";
			const auto end = [this](const std::string& selector)
			{
				const Json box = element(selector).at("box");
				return box.at("x").get<double>() + box.at("width").get<double>();
			};
			return end(shown + " .mixer-reduction-bar") - element(shown).at("box").at("x").get<double>();
		}

		void set(Json parameters)
		{
			parameters["channel"] = channel;
			app.call("channel.set", parameters);
		}

		Json engineChannel()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("channels"))
				if (each.at("id") == channel)
					return each;
			FAIL("no channel " << channel);
		}

		double volume() { return engineChannel().at("volume").get<double>(); }

		size_t steps() { return app.call("history.get").at("position").get<size_t>(); }

		ui::Point middle(const std::string& selector)
		{
			const Json box = element(selector).at("box");
			return {static_cast<int>(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0)),
				static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0))};
		}

		void drag(const std::string& selector, int dx, int dy, const std::vector<std::string>& modifiers = {})
		{
			const ui::Point from = middle(selector);
			app.ui().drag(window, {"", 0, from}, {"", 0, ui::Point{from.x + dx, from.y + dy}}, modifiers);
		}

		void wheel(const std::string& selector, float lines)
		{
			app.ui().wheel(window, {selector, 0, std::nullopt}, 0.0F, lines);
		}

		void ctrlClick(const std::string& selector)
		{
			app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
		}

		// The peak of the main output's left channel over 100 ms, after as much that lets changes settle.
		double renderedPeak()
		{
			app.call("audio.render", {{"frames", 9600}});
			const auto frames = app.call("audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
			return app.call("audio.analyze", {{"channels", {0}}, {"start", frames - 4800}, {"frames", 4800}})
				.at("channels")
				.at(0)
				.at("peak")
				.get<double>();
		}
	};
}

TEST_CASE("a mixer fader goes down to silence and has 0 dB at three quarters of its travel", "[ui]")
{
	Settings f;
	const std::string fader = "fader";
	// Where the cap's centre is in the travel, 0 at the bottom to 1 at the top.
	const auto position = [&f]
	{
		const Json travel = f.element("fader .fader-travel").at("box");
		return 1.0 -
			((f.middle("fader .fader-cap").y - travel.at("y").get<double>()) / travel.at("height").get<double>());
	};
	const double height = f.element("fader .fader-travel").at("box").at("height").get<double>();
	const auto at = [&](double volume)
	{
		f.set({{"volume", volume}});
		REQUIRE(f.app.waitUntil([&] { return f.value(fader) == Approx(volume); }));
		return position();
	};
	const double pixel = 1.5 / height;
	// Its marks, from the maximum volume down, are where the cap is at their levels.
	const auto checkMarks = [&](const std::vector<double>& levels)
	{
		const Json marks = f.app.ui().dom(f.window, ".mixer-fader-scale span", 0).at("elements");
		REQUIRE(marks.size() == levels.size());
		for (size_t i = 0; i < levels.size(); ++i)
		{
			CAPTURE(levels[i]);
			CHECK(std::stod(marks.at(i).at("text").get<std::string>()) == levels[i]);
			at(levels[i]);
			const Json& box = marks.at(i).at("box");
			CHECK(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0) ==
				Approx(f.middle("fader .fader-cap").y).margin(1.5));
		}
	};
	checkMarks({6.0, 0.0, -6.0, -12.0, -24.0, -48.0});
	f.app.call("project.set", {{"maxVolume", 12.0}});
	REQUIRE(f.app.waitUntil([&] { return f.element(fader).at("attributes").at("max") == "12"; }));
	checkMarks({12.0, 0.0, -6.0, -12.0, -24.0, -48.0});
	f.app.call("project.set", {{"maxVolume", 6.0}});
	REQUIRE(f.app.waitUntil([&] { return f.element(fader).at("attributes").at("max") == "6"; }));
	CHECK(at(-12.0) == Approx(0.42).margin(pixel));
	CHECK(at(-60.0) == Approx(0.03).margin(pixel));
	CHECK(at(-144.0) == Approx(0.0).margin(pixel));
	CHECK(at(6.0) == Approx(1.0).margin(pixel));
	CHECK(at(0.0) == Approx(0.75).margin(pixel));
	CHECK(f.renderedPeak() > 0.1);

	// A drag to the bottom, past it, is silence, as one undo step.
	const size_t before = f.steps();
	f.drag("fader .fader-cap", 0, 600);
	REQUIRE(f.app.waitUntil([&] { return f.volume() == -144.0; }));
	CHECK(f.text(".mixer-volume") == "-inf");
	CHECK(f.steps() == before + 1);
	CHECK(f.renderedPeak() == 0.0);

	// The wheel turns it from silence to -60 dB and back in one step, and by 0.1 dB above.
	f.wheel(fader, -1.0F);
	REQUIRE(f.app.waitUntil([&] { return f.volume() == Approx(-60.0); }));
	f.wheel(fader, -1.0F);
	REQUIRE(f.app.waitUntil([&] { return f.volume() == Approx(-59.9).margin(1e-4); }));
	f.wheel(fader, 2.0F);
	REQUIRE(f.app.waitUntil([&] { return f.volume() == -144.0; }));

	// Ctrl-click sets 0 dB; a quarter of the travel up is the top, and Shift makes a drag ten times finer.
	f.ctrlClick(fader);
	REQUIRE(f.app.waitUntil([&] { return f.volume() == 0.0; }));
	const int tenth = static_cast<int>(std::lround(height / 10.0));
	f.drag("fader .fader-cap", 0, -tenth, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.volume() == Approx(6.0 / 25.0).margin(0.02); }));
	f.drag("fader .fader-cap", 0, -600);
	REQUIRE(f.app.waitUntil([&] { return f.volume() == 6.0; }));
}

TEST_CASE("linked channels keep their offsets when a fader or a send level knob goes to silence and back", "[ui]")
{
	Settings f;
	const auto other = f.app.call("track.add", {{"type", "audio"}}).at("channel").at("id").get<uint64_t>();
	f.app.call("channel.set",
		{{"channel", other}, {"volume", -10.0}, {"sends", Json::array({Json{{"send", 1}, {"level", -10.0}}})}});
	f.app.call("linkGroup.add", {{"channels", Json::array({f.channel, other})}, {"volume", true}, {"sends", true}});
	// The link group's line takes room beside the sections: without the equalizer the fader stays in the window.
	f.app.appUi().docking().setSectionHidden("channelSettings", "channel", "eq", true);
	REQUIRE(f.app.waitUntil([&] { return f.element(".mixer-eq").at("visible") == false; }));
	const auto levels = [&](bool send)
	{
		std::pair<double, double> found; // the shown channel's and the linked one's
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("channels"))
		{
			const double level = (send ? each.at("sends").at(0).at("level") : each.at("volume")).get<double>();
			if (each.at("id") == f.channel)
				found.first = level;
			else if (each.at("id") == other)
				found.second = level;
		}
		return found;
	};
	const auto check = [&](bool send, const std::string& control, const std::string& handle, double travel)
	{
		CAPTURE(control);
		REQUIRE(f.app.waitUntil([&] { return f.value(control) == 0.0; }));
		// To the bottom and back in one drag.
		const ui::Point from = f.middle(handle);
		f.app.ui().press(f.window, {"", 0, from}, ui::MouseButton::Left);
		f.app.ui().move(f.window, {"", 0, ui::Point{from.x, from.y + static_cast<int>(travel * 0.4)}});
		f.app.ui().move(f.window, {"", 0, ui::Point{from.x, from.y + static_cast<int>(travel * 0.8)}});
		REQUIRE(f.app.waitUntil([&] { return levels(send).first == -144.0; }));
		f.app.ui().move(f.window, {"", 0, ui::Point{from.x, from.y + static_cast<int>(travel * 0.1)}});
		REQUIRE(f.app.waitUntil([&] { return levels(send).first > -10.0; }));
		f.app.ui().release(f.window, {}, ui::MouseButton::Left);
		const auto [back, linked] = levels(send);
		CHECK(linked - back == Approx(-10.0).margin(1e-3));

		// Into silence and out of it with the wheel.
		const Json bottom =
			send ? Json{{"sends", Json::array({Json{{"send", 1}, {"level", -60.0}}})}} : Json{{"volume", -60.0}};
		f.set(bottom);
		REQUIRE(f.app.waitUntil([&] { return f.value(control) == -60.0; }));
		const double before = levels(send).second;
		CHECK(before == Approx(-70.0).margin(1e-3));
		f.wheel(control, 1.0F);
		REQUIRE(f.app.waitUntil([&] { return levels(send).first == -144.0; }));
		f.wheel(control, -1.0F);
		REQUIRE(f.app.waitUntil([&] { return levels(send).first == Approx(-60.0); }));
		CHECK(levels(send).second == Approx(before).margin(1e-3));
	};
	check(false, "fader", "fader .fader-cap", f.element("fader .fader-travel").at("box").at("height").get<double>());
	const std::string knob = "[param=\"sends.1.level\"]";
	check(true, knob, knob, 200.0);
}

TEST_CASE("a knob's tooltip shows its value while the mouse rests on it and while it changes", "[ui]")
{
	Settings f;
	const auto shows = [&f](const std::string& text)
	{
		const bool shown = f.app.waitUntil(
			[&]
			{
				const Json tooltip = f.element("tooltip");
				return tooltip.at("visible") == true && tooltip.at("text") == text;
			});
		INFO("the tooltip shows " << f.text("tooltip"));
		CHECK(shown);
	};
	const std::string gain = "[param=\"eq.bands.2.gain\"]";
	const std::string level = "[param=\"sends.1.level\"]";
	const std::string pan = "[param=\"pan\"]";
	const auto move = [&f](ui::Point at) { f.app.ui().move(f.window, {"", 0, at}); };

	// At rest, with what another client sets.
	const ui::Point at = f.middle(gain);
	move(at);
	shows("Gain: 0.0 dB");
	f.set({{"eq", {{"bands", {{{"band", 2}, {"gain", 3.0}}}}}}});
	shows("Gain: 3.0 dB");

	// During a drag, also once the mouse left the knob: 48 dB in 200 dp.
	f.app.ui().press(f.window, {}, ui::MouseButton::Left);
	move({at.x, at.y - 10});
	shows("Gain: 5.4 dB");
	move({at.x, at.y - 50});
	shows("Gain: 15.0 dB");
	f.app.ui().release(f.window, {}, ui::MouseButton::Left);

	// A send level and the pan dragged: 200 dp are the send level's scale, and the pan's from L100 to R100.
	const auto dragBy = [&](const std::string& knob, int up, const std::string& text, const auto& arrived)
	{
		const ui::Point from = f.middle(knob);
		move(from);
		f.app.ui().press(f.window, {}, ui::MouseButton::Left);
		move({from.x, from.y - (up / 2)});
		move({from.x, from.y - up});
		shows(text);
		f.app.ui().release(f.window, {}, ui::MouseButton::Left);
		REQUIRE(f.app.waitUntil(arrived)); // the drag's last step is in the engine
	};
	dragBy(level, -66, "Send Level: -12.0 dB",
		[&f] { return f.engineChannel().at("sends").at(0).at("level").get<double>() == Approx(-12.0).margin(0.01); });
	dragBy(pan, 20, "Pan: R20", [&f] { return f.engineChannel().at("pan").get<double>() == Approx(0.2); });
	f.set({{"pan", 0.0}, {"sends", {{{"send", 1}, {"level", 0.0}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.value(pan) == 0.0 && f.value(level) == 0.0; }));
	move({2, 2});

	// The pan as L, C and R, turned by the wheel; a send level, and silence as -inf.
	move(f.middle(pan));
	shows("Pan: C");
	f.wheel(pan, 2.0F);
	shows("Pan: L2");
	f.wheel(pan, -5.0F);
	shows("Pan: R3");
	move(f.middle(level));
	shows("Send Level: 0.0 dB");
	f.set({{"sends", {{{"send", 1}, {"level", -144.0}}}}});
	shows("Send Level: -inf dB");

	// The keyboard, with the mouse elsewhere: the value shows under the knob, and goes a moment after the key.
	f.app.ui().click(f.window, {level, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	move({2, 2});
	REQUIRE(f.app.waitUntil([&] { return f.element("tooltip").at("visible") == false; }));
	f.app.ui().key(f.window, "Up");
	shows("Send Level: -60.0 dB");
	CHECK(f.element("tooltip").at("box").at("y").get<int>() > f.middle(level).y);
	CHECK(f.app.waitUntil([&] { return f.element("tooltip").at("visible") == false; }));

	// A held key's repeats keep the value, also at the end of the range, where they don't change it any more. Other
	// keys hide it.
	f.app.ui().key(f.window, "Down", ui::KeyAction::Down);
	shows("Send Level: -inf dB");
	for (int repeat = 0; repeat < 3; ++repeat)
	{
		f.app.ui().key(f.window, "Down", ui::KeyAction::Repeat);
		CHECK(f.element("tooltip").at("visible") == true);
	}
	CHECK(
		!f.app.waitUntil([&] { return f.element("tooltip").at("visible") == false; }, std::chrono::milliseconds(1300)));
	f.app.ui().key(f.window, "Down", ui::KeyAction::Up);
	CHECK(f.app.waitUntil([&] { return f.element("tooltip").at("visible") == false; }));

	// The ratio and the Q.
	move(f.middle("[param=\"strip.compressor.ratio\"]"));
	shows("Ratio: 4.0:1");
	move(f.middle("[param=\"eq.bands.1.q\"]"));
	shows("Q-Factor: 0.71");
}

TEST_CASE("a double click types the value of a knob and of the fader's dB text", "[ui]")
{
	Settings f;
	const auto type = [&f](const std::string& selector, const std::string& typed, const std::string& key)
	{
		f.app.ui().click(f.window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		f.app.ui().key(f.window, "Mod+A");
		f.app.ui().text(f.window, typed);
		f.app.ui().key(f.window, key);
	};
	const std::string gain = "[param=\"eq.bands.2.gain\"]";
	const auto engineGain = [&f] { return f.engineChannel().at("eq").at("bands")[1].at("gain").get<double>(); };

	// Enter takes it, as one undo step.
	size_t before = f.steps();
	type(gain, "-7.5", "Enter");
	REQUIRE(f.app.waitUntil([&] { return engineGain() == -7.5; }));
	CHECK(f.steps() == before + 1);
	// Escape keeps the value, and so does text that isn't one; a value out of the range is clamped.
	type(gain, "3", "Escape");
	type(gain, "loud", "Enter");
	CHECK(f.value(gain) == -7.5);
	type(gain, "99 dB", "Enter");
	REQUIRE(f.app.waitUntil([&] { return engineGain() == 24.0; }));

	const auto pan = [&f] { return f.engineChannel().at("pan").get<double>(); };
	type("[param=\"pan\"]", "L50", "Enter");
	REQUIRE(f.app.waitUntil([&] { return pan() == Approx(-0.5); }));
	type("[param=\"pan\"]", "20 r", "Enter");
	REQUIRE(f.app.waitUntil([&] { return pan() == Approx(0.2); }));
	type("[param=\"pan\"]", "C", "Enter");
	REQUIRE(f.app.waitUntil([&] { return pan() == 0.0; }));

	const auto level = [&f] { return f.engineChannel().at("sends")[0].at("level").get<double>(); };
	type("[param=\"sends.1.level\"]", "-inf", "Enter");
	REQUIRE(f.app.waitUntil([&] { return level() == -144.0; }));

	// The dB text under the fader.
	before = f.steps();
	type(".mixer-volume", "-12", "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.volume() == -12.0; }));
	CHECK(f.steps() == before + 1);
	CHECK(f.value("fader") == -12.0);
	CHECK(f.text(".mixer-volume") == "-12.0");
	type(".mixer-volume", "5", "Escape");
	type(".mixer-volume", "loud", "Enter");
	CHECK(f.volume() == -12.0);
	CHECK(f.text(".mixer-volume") == "-12.0");
	type(".mixer-volume", "20", "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.volume() == 6.0; }));
	type(".mixer-volume", "-inf", "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.volume() == -144.0; }));
	CHECK(f.text(".mixer-volume") == "-inf");
}

TEST_CASE("a send level knob goes down to silence on the faders' scale", "[ui]")
{
	Settings f;
	f.set({{"sends", {{{"send", 1}, {"destination", f.effect}, {"on", true}, {"level", 0.0}}}}});
	const std::string knob = "[param=\"sends.1.level\"]";
	const auto level = [&f] { return f.engineChannel().at("sends")[0].at("level").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return f.value(knob) == 0.0; }));
	// From three quarters of the 200 dp of its range, 66 dp down is at 0.42: -12 dB.
	f.drag(knob, 0, 66);
	REQUIRE(f.app.waitUntil([&] { return level() == Approx(-12.0).margin(0.01); }));
	f.set({{"volume", -144.0}}); // so that only the send, before the fader, could sound
	f.set({{"sends", {{{"send", 1}, {"preFader", true}}}}});
	CHECK(f.renderedPeak() > 0.01);
	f.drag(knob, 0, 300);
	REQUIRE(f.app.waitUntil([&] { return level() == -144.0; }));
	CHECK(f.renderedPeak() == 0.0);
	f.wheel(knob, -1.0F);
	REQUIRE(f.app.waitUntil([&] { return level() == Approx(-60.0); }));
}

TEST_CASE("the equalizer's curve display sets its bands with the mouse", "[ui]")
{
	Settings f;
	const std::string display = "eqdisplay";
	const auto point = [](int band) { return "eqdisplay .eq-point[band=\"" + std::to_string(band) + "\"]"; };
	const auto band = [&f](int number)
	{ return f.engineChannel().at("eq").at("bands").at(static_cast<size_t>(number) - 1); };
	const auto shown = [&f](const std::string& selector)
	{ return f.found(selector) == 1 && f.element(selector).at("visible") == true; };
	const Json box = f.element(display).at("box");
	const auto width = box.at("width").get<double>();
	const auto height = box.at("height").get<double>();
	// Where a frequency and a gain are: 20 Hz to 20 kHz over the width, 60 dB over the height.
	const auto at = [&](double frequency, double gain)
	{
		return ui::Point{
			static_cast<int>(std::lround(box.at("x").get<double>() + (std::log10(frequency / 20.0) / 3.0 * width))),
			static_cast<int>(std::lround(box.at("y").get<double>() + ((0.5 - (gain / 60.0)) * height)))};
	};
	const double decibelsPerPixel = 60.0 / height;
	const auto click = [&f](ui::Point to, int count)
	{ f.app.ui().click(f.window, {"", 0, to}, ui::MouseButton::Left, count, {}); };
	CHECK(f.found("eqdisplay .eq-point") == 0);

	// A click turns on the band that is nearest in frequency, there.
	size_t before = f.steps();
	click(at(600.0, 12.0), 1);
	REQUIRE(f.app.waitUntil([&] { return band(2).at("on") == true && shown(point(2)); }));
	CHECK(f.steps() == before + 1);
	CHECK(band(2).at("frequency").get<double>() == Approx(600.0).epsilon(0.05));
	CHECK(band(2).at("gain").get<double>() == Approx(12.0).margin(decibelsPerPixel));

	// A drag moves its frequency and gain, as one undo step.
	before = f.steps();
	f.drag(point(2), static_cast<int>(std::lround(width / 6.0)), static_cast<int>(std::lround(height / 5.0)));
	const auto gain = [&] { return band(2).at("gain").get<double>(); };
	const auto frequency = [&] { return band(2).at("frequency").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return gain() == Approx(0.0).margin(2.0 * decibelsPerPixel); }));
	CHECK(frequency() == Approx(600.0 * std::sqrt(10.0)).epsilon(0.1));
	CHECK(f.steps() == before + 1);

	// Only the gain with Ctrl, only the frequency with Alt, and the Q-factor with Shift.
	double kept = frequency();
	double old = gain();
	f.drag(point(2), 30, -20, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return gain() == Approx(old + (20.0 * decibelsPerPixel)).margin(0.01); }));
	CHECK(frequency() == kept);
	old = gain();
	f.drag(point(2), -20, 20, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return frequency() < kept * 0.9; }));
	CHECK(gain() == old);
	kept = frequency();
	f.drag(point(2), 20, -20, {"shift"});
	REQUIRE(f.app.waitUntil(
		[&] { return band(2).at("q").get<double>() == Approx(std::pow(120.0, 20.0 / height)).epsilon(0.01); }));
	CHECK(frequency() == kept);
	CHECK(gain() == old);

	// A double click on the point turns the band off, one elsewhere leaves the band it turned on.
	const ui::Point middle = f.middle(point(2));
	click(middle, 2);
	REQUIRE(f.app.waitUntil([&] { return band(2).at("on") == false && !shown(point(2)); }));
	click(at(8000.0, -10.0), 2);
	REQUIRE(f.app.waitUntil([&] { return band(4).at("on") == true && shown(point(4)); }));
	f.app.ui().click(f.window, {"[param=\"eq.bypass\"]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.engineChannel().at("eq").at("bypass") == true; }));
	CHECK(band(4).at("on") == true); // whatever the double click sent came before
}

TEST_CASE("the equalizer's curve display follows other clients and draws the curve", "[ui]")
{
	Settings f;
	const auto left = [&f](int band)
	{ return f.middle("eqdisplay .eq-point[band=\"" + std::to_string(band) + "\"]").x; };
	const auto shows = [&f](size_t points)
	{ return f.app.waitUntil([&] { return f.found("eqdisplay .eq-point") == points; }); };
	f.set(Json::parse(R"({"eq": {"bands": [{"band": 2, "on": true, "frequency": 300.0, "gain": 9.0, "q": 1.5},
		{"band": 4, "on": true, "frequency": 5000.0, "gain": -12.0}]},
		"pre": {"lowCut": {"on": true, "frequency": 60.0, "slope": 24}}})"));
	REQUIRE(shows(2));
	f.app.ui().move(f.window, {"", 0, ui::Point{2, 2}});
	test::UiApp::checkGolden("equalizer-curve", f.app.ui().screenshot(f.window, {"eqdisplay", 0, std::nullopt}));

	// Another client moves a band during a drag of another one, and takes the dragged one after its last change.
	const int still = left(4);
	const ui::Point from = f.middle("eqdisplay .eq-point[band=\"2\"]");
	f.app.ui().press(f.window, {"", 0, from}, ui::MouseButton::Left);
	f.app.ui().move(f.window, {"", 0, ui::Point{from.x + 20, from.y}});
	const auto frequency = [&f] { return f.engineChannel().at("eq").at("bands").at(1).at("frequency").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return frequency() > 400.0; }));
	f.set(Json::parse(R"({"eq": {"bands": [{"band": 2, "frequency": 100.0}, {"band": 4, "frequency": 1000.0}]}})"));
	REQUIRE(f.app.waitUntil([&] { return left(4) < still; }));
	CHECK(left(2) == from.x + 20);
	f.app.ui().release(f.window, {}, ui::MouseButton::Left);
	REQUIRE(f.app.waitUntil([&] { return left(2) < from.x; }));
	CHECK(frequency() == 100.0);

	// A bypassed equalizer is told apart.
	CHECK(f.found("eqdisplay .eq-point.bypassed") == 0);
	f.set({{"eq", {{"bypass", true}}}});
	CHECK(f.app.waitUntil([&] { return f.found("eqdisplay .eq-point.bypassed") == 2; }));
}

TEST_CASE("the strip's gain reduction bars move while playing and clear when a module is off", "[ui]")
{
	Settings f;
	const double full = f.element(".mixer-reduction[module=limiter]").at("box").at("width").get<double>();
	const auto plays = [&](const std::string& module, double decibels)
	{
		return f.app.waitUntil(
			[&]
			{
				f.app.call("audio.render", {{"frames", 4800}});
				return f.reduction(module) == Approx(full * decibels / 30.0).margin(1.5);
			});
	};
	for (const std::string module : {"gate", "compressor", "limiter"})
		CHECK(f.reduction(module) == 0.0);
	// The input's sine is at -6 dB.
	f.set({{"strip", {{"limiter", {{"on", true}, {"threshold", -21.0}}}}}});
	CHECK(plays("limiter", 15.0));
	CHECK(f.reduction("gate") == 0.0);
	f.set({{"strip", {{"limiter", {{"threshold", -9.0}}}}}}); // it falls back
	CHECK(plays("limiter", 3.0));
	f.set({{"strip", {{"gate", {{"on", true}, {"threshold", -1.0}, {"range", -24.0}}}}}});
	CHECK(plays("gate", 24.0));
	f.set({{"strip", {{"gate", {{"on", false}}}, {"limiter", {{"on", false}}}}}});
	CHECK(plays("gate", 0.0));
	CHECK(plays("limiter", 0.0));
}

TEST_CASE("the Strip section shows the controls of the types that play, and its lists, switches and knobs change them",
	"[ui]")
{
	Settings f;
	const auto control = [](const std::string& param) { return "[param=\"strip." + param + "\"]"; };
	const auto shows = [&](const std::string& param) { return f.element(control(param)).value("visible", false); };
	const auto strip = [&f] { return f.engineChannel().at("strip"); };
	REQUIRE(f.app.waitUntil([&] { return shows("deEsser.threshold") && !shows("envelopeShaper.attack"); }));
	CHECK(shows("saturation.dual"));
	CHECK(shows("limiter.threshold"));
	CHECK(!shows("maximizer.optimize"));

	// The tools' list chooses the envelope shaper.
	const std::string type = control("tools.type");
	f.app.ui().click(f.window, {type, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.ui().key(f.window, "Down");
	f.app.ui().click(f.window, {type, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return strip().at("tools").at("type") == "envelopeShaper"; }));
	REQUIRE(f.app.waitUntil([&] { return shows("envelopeShaper.attack") && !shows("deEsser.threshold"); }));

	// Other clients' types show too, and undo brings the controls back.
	f.set({{"strip", {{"saturation", {{"type", "tube"}}}, {"limiter", {{"type", "maximizer"}}}}}});
	REQUIRE(f.app.waitUntil([&] { return shows("maximizer.optimize") && !shows("limiter.threshold"); }));
	CHECK(!shows("saturation.dual"));
	CHECK(shows("saturation.drive"));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return shows("limiter.threshold") && !shows("maximizer.optimize"); }));
	CHECK(shows("saturation.dual"));

	f.app.ui().click(f.window, {control("saturation.on"), 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return strip().at("saturation").at("on") == true; }));
	const size_t before = f.steps();
	for (int turn = 0; turn < 3; ++turn)
		f.wheel(control("saturation.drive"), -1.0F);
	REQUIRE(f.app.waitUntil([&] { return strip().at("saturation").at("drive") > 6.0; }));
	CHECK(f.steps() == before + 1);

	// The curve of the saturation takes the more off the more it is driven: its bar shows how much.
	const double full = f.element(".mixer-reduction[module=saturation]").at("box").at("width").get<double>();
	f.set({{"strip", {{"saturation", {{"drive", 24.0}}}}}});
	CHECK(f.app.waitUntil(
		[&]
		{
			f.app.call("audio.render", {{"frames", 4800}});
			return f.reduction("saturation") == Approx(full * 18.0 / 30.0).margin(1.5);
		}));
	CHECK(f.reduction("tools") == 0.0);
}

TEST_CASE("the Strip section's compressor and its side-chain are set up in the channel settings window", "[ui]")
{
	Settings f;
	const auto control = [](const std::string& param) { return "[param=\"strip." + param + "\"]"; };
	const auto shows = [&](const std::string& param) { return f.element(control(param)).value("visible", false); };
	const auto strip = [&f] { return f.engineChannel().at("strip"); };
	const auto click = [&f](const std::string& selector, ui::MouseButton button = ui::MouseButton::Left)
	{ f.app.ui().click(f.window, {selector, 0, std::nullopt}, button, 1, {}); };
	REQUIRE(f.app.waitUntil([&] { return shows("compressor.threshold") && !shows("tubeCompressor.input"); }));
	const std::string type = control("compressor.type");
	click(type);
	f.app.ui().key(f.window, "Down");
	click(type);
	REQUIRE(f.app.waitUntil([&] { return strip().at("compressor").at("type") == "tube"; }));
	REQUIRE(f.app.waitUntil([&] { return shows("tubeCompressor.input") && !shows("compressor.threshold"); }));
	CHECK(!shows("vintageCompressor.input"));
	click(control("tubeCompressor.filter"));
	REQUIRE(f.app.waitUntil([&] { return strip().at("tubeCompressor").at("filter") == true; }));

	// The header's menu opens the routing panel for the strip's modules.
	REQUIRE(f.app.waitUntil([&] { return f.found(".mixer-strip-header[strip-channel]") == 1; }));
	click(".mixer-strip-header", ui::MouseButton::Right);
	const std::string item = "#mixer-chain-menu.open .strip-sidechain-routing";
	REQUIRE(f.app.waitUntil([&] { return f.found(item) == 1; }));
	click(item);
	const std::string dialog = "#sidechain-routing-dialog";
	const std::string input = dialog + " #sidechain-input";
	REQUIRE(f.app.waitUntil(
		[&] { return f.found(input) == 1 && test::selectOptions(f.app, input, f.window).size() == 3; }));
	CHECK(test::selectOptions(f.app, input, f.window)[1].at("text") == "Compressor");
	const auto attribute = [&f](const std::string& selector, const char* name)
	{ return f.element(selector).at("attributes").value(name, ""); };
	CHECK(attribute(input, "title") == "Select the Strip Module");
	CHECK(attribute(dialog + " #sidechain-enabled", "help") ==
		"Turns the selected module's side-chain on or off while keeping its connections.");
	f.app.ui().click(f.window, {input, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.ui().key(f.window, "Down");
	f.app.ui().click(f.window, {input, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.element(input).at("attributes").value("value", "") == "1"; }));
	click(dialog + " #sidechain-enabled");
	REQUIRE(f.app.waitUntil([&] { return strip().at("compressor").at("sideChain") == true; }));
	CHECK(strip().at("gate").at("sideChain") == false);

	const std::string add = dialog + " #sidechain-add";
	click(add);
	f.app.ui().key(f.window, "Down");
	click(add);
	const auto sources = [&f] { return f.engineChannel().value("stripSideChain", Json::array()); };
	REQUIRE(f.app.waitUntil([&] { return sources().size() == 1; }));
	CHECK(sources().at(0).at("input") == 1);
	CHECK(sources().at(0).at("channel") == f.effect);
	REQUIRE(f.app.waitUntil([&] { return f.found(dialog + " .sidechain-row[type=source]") == 1; }));
	click(dialog + " .sidechain-row[type=source] button.sidechain-row-remove");
	CHECK(f.app.waitUntil([&] { return sources().empty(); }));
}

TEST_CASE("the Strip section's header saves, loads and deletes strip presets", "[ui]")
{
	Settings f;
	const std::string menu = "#mixer-chain-menu";
	const auto presets = [&f] { return f.app.call("channel.stripPresets").at("presets"); };
	const auto click = [&f](const std::string& selector, ui::MouseButton button = ui::MouseButton::Left)
	{ f.app.ui().click(f.window, {selector, 0, std::nullopt}, button, 1, {}); };
	const auto openMenu = [&]
	{
		REQUIRE(f.app.waitUntil([&] { return f.found(".mixer-strip-header[strip-channel]") == 1; }));
		click(".mixer-strip-header", ui::MouseButton::Right);
		REQUIRE(f.app.waitUntil([&] { return f.found(menu + ".open") == 1; }));
	};
	const auto choose = [&](const std::string& submenu, const std::string& item)
	{
		const std::string chosen = menu + " " + item + "[preset-name=\"Voice\"]";
		REQUIRE(f.app.waitUntil([&] { return f.found(chosen) == 1; }));
		f.app.ui().move(f.window, {menu + " " + submenu, 0, std::nullopt});
		REQUIRE(f.app.waitUntil([&] { return f.element(chosen).value("visible", false); }));
		click(chosen);
	};
	f.set({{"strip", {{"tools", {{"on", true}}}, {"deEsser", {{"threshold", -17.0}}}}}});

	openMenu();
	CHECK(f.text(menu + " .insert-chain-save") == f.app.appUi().strings().text("channelStrip.savePresetItem"));
	click(menu + " .insert-chain-save");
	REQUIRE(f.app.waitUntil([&] { return f.found("#insert-preset-dialog") == 1; }));
	click("#insert-preset-name");
	f.app.ui().text(f.window, "Voice");
	REQUIRE(f.app.waitUntil([&] { return !f.element("#insert-preset-ok").at("attributes").contains("disabled"); }));
	click("#insert-preset-ok");
	REQUIRE(f.app.waitUntil([&] { return presets().size() == 1; }));

	f.set({{"strip", {{"tools", {{"on", false}}}, {"deEsser", {{"threshold", -40.0}}}}}});
	openMenu();
	choose(".insert-chain-loads", ".insert-chain-load");
	REQUIRE(f.app.waitUntil([&] { return f.engineChannel().at("strip").at("tools").at("on") == true; }));
	CHECK(f.engineChannel().at("strip").at("deEsser").at("threshold") == -17.0);
	REQUIRE(f.app.waitUntil([&] { return f.value("[param=\"strip.deEsser.threshold\"]") == -17.0; }));

	openMenu();
	choose(".insert-chain-removes", ".insert-chain-remove");
	CHECK(f.app.waitUntil([&] { return presets().empty(); }));
}

TEST_CASE("a gain reduction bar moves without a layout of the channel settings window", "[ui]")
{
	Settings f;
	const double full = f.element(".mixer-reduction[module=limiter]").at("box").at("width").get<double>();
	const auto renderUntil = [&](double decibels)
	{
		return f.app.waitUntil(
			[&]
			{
				f.app.call("audio.render", {{"frames", 4800}});
				return f.reduction("limiter") == Approx(full * decibels / 30.0).margin(1.5);
			});
	};
	// The input's sine is at -6 dB. It plays without the limiter first, so that the highest peak, whose text takes the
	// room it needs, stays the same afterwards.
	f.app.call("audio.render", {{"frames", 48000}});
	REQUIRE(f.app.waitUntil([&] { return f.text(".mixer-peak") != "-inf"; }));
	f.set({{"strip", {{"limiter", {{"on", true}, {"threshold", -21.0}}}}}});
	REQUIRE(renderUntil(15.0));
	f.app.call("settings.set", {{"key", "meter.fallback"}, {"value", 10.0}});
	f.set({{"strip", {{"limiter", {{"threshold", -9.0}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.value("[param=\"strip.limiter.threshold\"]") == -9.0; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const test::LayoutProbe probe(f.app.shell().find(f.window.value_or(0))->context(), ".mixer-reduction");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(test::LayoutProbe::take() > 0);
	REQUIRE(renderUntil(3.0)); // it falls back
	CHECK(test::LayoutProbe::take() == 0);
}

TEST_CASE("a gate's gain reduction bar falls from the end of its scale as soon as the gate opens", "[ui]")
{
	Settings f;
	// At 1 dB per second, a bar that fell from the closed gate's 80 dB would stay full for 50 s.
	f.app.call("settings.set", {{"key", "meter.fallback"}, {"value", 1.0}});
	const auto width = [&f]
	{
		f.app.call("audio.render", {{"frames", 4800}});
		return f.reduction("gate");
	};
	const double full = f.element(".mixer-reduction[module=gate]").at("box").at("width").get<double>();
	// The input's sine is at -6 dB.
	f.set({{"strip", {{"gate", {{"on", true}, {"threshold", -1.0}, {"range", -80.0}}}}}});
	REQUIRE(f.app.waitUntil([&] { return width() == Approx(full).margin(1.5); }));
	f.set({{"strip", {{"gate", {{"threshold", -40.0}}}}}});
	CHECK(f.app.waitUntil([&] { return width() < full * 0.95; }, std::chrono::seconds(25)));
}

TEST_CASE("a strip module's grip moves it in the signal flow", "[ui]")
{
	Settings f;
	const auto order = [&f]
	{
		std::vector<std::string> modules;
		const Json dom = f.app.ui().dom(f.window, ".strip-module", 0);
		for (const Json& each : dom.at("elements"))
			modules.push_back(each.at("attributes").at("module").get<std::string>());
		return modules;
	};
	const auto grip = [](const std::string& module)
	{ return ".strip-module[module=" + module + "] .strip-module-grip"; };
	const std::vector<std::string> usual = {"gate", "compressor", "equalizer", "tools", "saturation", "limiter"};
	REQUIRE(f.app.waitUntil([&] { return order() == usual; }));
	// The equalizer onto the gate's upper half: in front of it.
	const ui::Point from = f.middle(grip("equalizer"));
	const Json gate = f.element(".strip-module[module=gate]").at("box");
	const ui::Point to{from.x, static_cast<int>(gate.at("y").get<double>()) + 2};
	f.app.ui().drag(f.window, {"", 0, from}, {"", 0, to}, {});
	const std::vector<std::string> moved = {"equalizer", "gate", "compressor", "tools", "saturation", "limiter"};
	REQUIRE(f.app.waitUntil([&] { return order() == moved; }));
	CHECK(f.engineChannel().at("strip").at("order") == moved);
	CHECK(f.found(".strip-module.drop-above, .strip-module.drop-below") == 0);
	// It follows other clients, with its controls.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return order() == usual; }));
	CHECK(f.found(".strip-module[module=gate] [param=\"strip.gate.on\"]") == 1);
}

TEST_CASE("the noise gate's LED shows whether it is open", "[ui]")
{
	Settings f;
	const auto lit = [&f](const std::string& state)
	{
		return f.app.waitUntil(
			[&]
			{
				f.app.call("audio.render", {{"frames", 4800}});
				return f.found(".strip-gate-state." + state) == 1;
			});
	};
	CHECK(f.found(".strip-gate-state.open, .strip-gate-state.closed, .strip-gate-state.between") == 0);
	// The input's sine is at -6 dB.
	f.set({{"strip", {{"gate", {{"on", true}, {"threshold", -1.0}}}}}});
	REQUIRE(lit("closed"));
	f.set({{"strip", {{"gate", {{"threshold", -40.0}}}}}});
	REQUIRE(lit("open"));
	f.set({{"strip", {{"gate", {{"on", false}}}}}});
	CHECK(f.app.waitUntil(
		[&]
		{
			f.app.call("audio.render", {{"frames", 4800}});
			return f.found(".strip-gate-state.open") == 0;
		}));
}

TEST_CASE("the Equalizer section's menu has its presets and inverts it", "[ui]")
{
	Settings f;
	const std::string menu = "#mixer-chain-menu";
	const auto presets = [&f] { return f.app.call("channel.eqPresets").at("presets"); };
	const auto click = [&f](const std::string& selector, ui::MouseButton button = ui::MouseButton::Left)
	{ f.app.ui().click(f.window, {selector, 0, std::nullopt}, button, 1, {}); };
	const auto openMenu = [&](const std::string& on)
	{
		REQUIRE(f.app.waitUntil([&] { return f.found(on + "[eq-channel]") == 1; }));
		click(on, ui::MouseButton::Right);
		REQUIRE(f.app.waitUntil([&] { return f.found(menu + ".open .eq-invert") == 1; }));
	};
	const auto gain = [&f] { return f.engineChannel().at("eq").at("bands").at(1).at("gain").get<double>(); };
	f.set({{"eq", {{"bands", {{{"band", 2}, {"on", true}, {"gain", 6.0}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.value("[param=\"eq.bands.2.gain\"]") == 6.0; }));
	openMenu(".mixer-eq-header");
	click(menu + " .insert-chain-save");
	REQUIRE(f.app.waitUntil([&] { return f.found("#insert-preset-dialog") == 1; }));
	click("#insert-preset-name");
	f.app.ui().text(f.window, "Bump");
	REQUIRE(f.app.waitUntil([&] { return !f.element("#insert-preset-ok").at("attributes").contains("disabled"); }));
	click("#insert-preset-ok");
	REQUIRE(f.app.waitUntil([&] { return presets().size() == 1; }));

	const size_t steps = f.steps();
	openMenu("eqdisplay"); // as the curve's own menu
	click(menu + " .eq-invert");
	REQUIRE(f.app.waitUntil([&] { return gain() == -6.0; }));
	CHECK(f.steps() == steps + 1);

	REQUIRE(f.app.waitUntil([&] { return f.value("[param=\"eq.bands.2.gain\"]") == -6.0; }));
	openMenu(".mixer-eq-header");
	const std::string load = menu + " .insert-chain-load[preset-name=\"Bump\"]";
	REQUIRE(f.app.waitUntil([&] { return f.found(load) == 1; }));
	f.app.ui().move(f.window, {menu + " .insert-chain-loads", 0, std::nullopt});
	REQUIRE(f.app.waitUntil([&] { return f.element(load).value("visible", false); }));
	click(load);
	CHECK(f.app.waitUntil([&] { return gain() == 6.0; }));
}

TEST_CASE("the Strip section's menu puts the strip before the inserts and back", "[ui]")
{
	Settings f;
	const auto choose = [&f]
	{
		REQUIRE(f.app.waitUntil([&] { return f.found(".mixer-strip-header[strip-channel]") == 1; }));
		f.app.ui().click(f.window, {".mixer-strip-header", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		const std::string item = "#mixer-chain-menu.open .strip-position";
		REQUIRE(f.app.waitUntil([&] { return f.found(item) == 1; }));
		const std::string text = f.text(item);
		f.app.ui().click(f.window, {item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		return text;
	};
	const auto before = [&f] { return f.engineChannel().at("strip").at("preInserts") == true; };
	CHECK(choose() == "Move Channel Strip to Pre-Inserts Position");
	REQUIRE(f.app.waitUntil(before));
	// The menu knows once the window has the change.
	REQUIRE(f.app.waitUntil([&f] { return f.app.appUi().binding().waiting() == 0; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(choose() == "Move Channel Strip to Post-Inserts Position");
	CHECK(f.app.waitUntil([&] { return !before(); }));
}

TEST_CASE("an equalizer band's frequency takes a note, and the curve display names it", "[ui]")
{
	Settings f;
	const std::string field = "[param=\"eq.bands.2.frequency\"]";
	f.app.ui().click(f.window, {field, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "A3");
	f.app.ui().key(f.window, "Return");
	REQUIRE(f.app.waitUntil(
		[&f] { return f.engineChannel().at("eq").at("bands").at(1).at("frequency").get<double>() == Approx(440.0); }));

	// The middle of the display is at 632 Hz, 27 cents over D#4, and at 0 dB.
	CHECK(f.found("eqdisplay .eq-readout.shown") == 0);
	f.app.ui().move(f.window, {"", 0, f.middle("eqdisplay")});
	REQUIRE(f.app.waitUntil([&f] { return f.found("eqdisplay .eq-readout.shown") == 1; }));
	const std::string readout = f.text("eqdisplay .eq-readout");
	CHECK(readout.find(" Hz, D#4") != std::string::npos);
	CHECK(readout.find(" dB") != std::string::npos);
	f.app.ui().move(f.window, {"fader", 0, std::nullopt});
	CHECK(f.app.waitUntil([&f] { return f.found("eqdisplay .eq-readout.shown") == 0; }));
}

TEST_CASE("the routing lists offer the strips whose side-chain is on", "[ui]")
{
	Settings f;
	const uint64_t other =
		f.app.call("track.add", {{"type", "audio"}, {"name", "Bass"}}).at("channel").at("id").get<uint64_t>();
	const Json project = f.app.call("project.get");
	const auto offered = [&f, other](const std::string& text)
	{
		const auto choices = ui::outputChoices(f.app.call("project.get"), "audio", f.channel, f.app.appUi().strings());
		return std::any_of(choices.begin(), choices.end(), [&](const auto& choice)
			{ return choice.first == std::to_string(other) + ":1001" && choice.second == text; });
	};
	CHECK(!offered("Bass / Compressor Side-Chain"));
	f.app.call("channel.set", {{"channel", other}, {"strip", {{"compressor", {{"sideChain", true}}}}}});
	CHECK(offered("Bass / Compressor Side-Chain"));
	// A route that is there stays in the lists, whatever the switch says.
	f.set({{"output", other}, {"outputSideChainInput", 1001}});
	f.app.call("channel.set", {{"channel", other}, {"strip", {{"compressor", {{"sideChain", false}}}}}});
	CHECK(offered("Bass / Compressor Side-Chain"));
}
