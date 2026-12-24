// SPDX-License-Identifier: GPL-3.0-or-later
// The mixer's value controls in the channel settings window (docs/features/mixer-window.md), driven with
// ui::Automation as MCP's UI tools drive them: the volume scale of faders and send levels.
#include "ui/automation.h"
#include "ui/mixer.h"
#include "uiapp.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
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
