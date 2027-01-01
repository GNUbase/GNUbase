// SPDX-License-Identifier: GPL-3.0-or-later
// The sampler panel and Add Sampler Track in the app (#1029, docs/features/sampler-track.md), driven with
// ui::Automation as MCP's UI tools drive it: the panel follows the selected sampler track, its controls, markers and
// keyboard set the sampler's parameters, a dropped file or audio event loads into it, key commands zoom its display,
// Normalize Sample sets its gain, and the add track dialog's Sampler page adds sampler tracks. tests/sampler_tests.cpp
// checks the engine's side.
#include "testutils/commandholds.h"
#include "uiapp.h"

#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include <SDL3/SDL.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Matchers::WithinAbs;
using engine::Json;

namespace
{
	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// A project with a sampler track that plays a mono sine, half a second at 48 kHz at half level, and an audio
	// track, the project window shown.
	struct Fixture
	{
		explicit Fixture(std::vector<std::unique_ptr<midi::Backend>> backends = midi::makeBackends())
			: app({1200, 800}, std::move(backends))
		{
			init();
		}

		explicit Fixture(bool pseudoLocalized) : app({1200, 800}, pseudoLocalized) { init(); }

		void init()
		{
			display = &app.appUi().showProject();
			test::Audio sine;
			for (int frame = 0; frame < 24000; ++frame)
				sine.samples.push_back(static_cast<float>(0.5 * std::sin(frame * 0.05)));
			test::writeWav(file, sine);
			test::writeWav(other, sine);
			audio = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
			const Json created = app.call("sampler.create", {{"path", file.u8string()}});
			track = created.at("track").at("id").get<uint64_t>();
			channel = created.at("channel").at("id").get<uint64_t>();
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		Json box(ui::WindowId window, const std::string& selector)
		{
			return app.ui().dom(window, selector, 0).at("elements").at(0).at("box");
		}

		// Floats the sampler panel in a window of its own above the project window, each half the screen, and returns
		// its window.
		const ui::Window* floatPanel()
		{
			app.appUi().docking().setFloating("sampler", true);
			const ui::Window* window = nullptr;
			REQUIRE(app.waitUntil(
				[&]
				{
					window = app.appUi().docking().windowOf("sampler");
					return window != nullptr &&
						!app.ui().dom(window->id(), "#sampler-panel [parameter]", 0).at("elements").empty();
				}));
			// The empty lower zone left behind stays open with its height; close it so that the project window's
			// lanes fit in its half of a small monitor too.
			app.appUi().docking().setVisible("project", "lower", false);
			const ui::Rect screen = app.shell().displays().front().usable;
			app.shell().setBounds(
				app.main().id(), {screen.x, screen.y + (screen.height / 2), screen.width, screen.height / 2});
			app.shell().setBounds(window->id(), {screen.x, screen.y, screen.width, screen.height / 2});
			app.shell().step(std::chrono::milliseconds(0));
			return window;
		}

		// The display's waveform in the main window.
		ui::Waveform* wave()
		{
			Rml::Context& context = app.main().context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (auto* found = dynamic_cast<ui::Waveform*>(context.GetDocument(i)->QuerySelector(".sampler-wave")))
					return found;
			return nullptr;
		}

		// The waveform's peaks span the frames it shows, from its start for its scale's width.
		bool peaksSpanShown()
		{
			ui::Waveform* shown = wave();
			if (shown == nullptr || shown->channels().empty() || shown->GetContext() == nullptr)
				return false;
			const auto start = shown->GetAttribute<double>("start", -1.0);
			const double end = start +
				(shown->GetAttribute<double>("scale", 0.0) * shown->GetClientWidth() /
					shown->GetContext()->GetDensityIndependentPixelRatio());
			const ui::TimeSpan& span = shown->span();
			return span.start <= start && span.start > start - 1.0 && span.end() >= end - 1e-6 &&
				span.end() < end + 1.0;
		}

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.size() != 1)
				return false;
			const Json classes = found[0].value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		void click(const std::string& selector)
		{
			app.ui().click(std::nullopt, of(selector), ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void select(uint64_t id)
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					app.appUi().trackList()->select({id});
					return app.appUi().trackList()->selection() == std::vector<uint64_t>{id};
				}));
		}

		// Shows the sampler panel with the sampler track selected.
		void open()
		{
			select(track);
			app.keys().run("window.sampler", Json::object(), app.main(), nullptr);
			REQUIRE(
				app.waitUntil([&] { return !elements("#sampler-panel").empty() && !has("#sampler-panel", "empty"); }));
			REQUIRE(app.waitUntil([&] { return !elements("#sampler-panel [parameter]").empty(); }));
		}

		Json samplerChannel()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("channels"))
				if (each.at("id") == channel)
					return each;
			return {};
		}

		// The sampler's parameter, by processor.list's name: its value or default.
		double parameter(const std::string& name)
		{
			const Json processors = app.call("processor.list");
			for (const Json& processor : processors.at("processors"))
				if (processor.at("id") == "sampler")
					for (const Json& each : processor.at("parameters"))
						if (each.at("name") == name)
						{
							const Json values = samplerChannel().at("instrumentParameters");
							for (const Json& item : values)
								if (item.at("parameter") == each.at("id"))
									return item.at("value").get<double>();
							return each.at("default").get<double>();
						}
			return -1.0;
		}

		int id(const std::string& name)
		{
			const Json processors = app.call("processor.list");
			for (const Json& processor : processors.at("processors"))
				if (processor.at("id") == "sampler")
					for (const Json& each : processor.at("parameters"))
						if (each.at("name") == name)
							return each.at("id").get<int>();
			return -1;
		}

		std::string control(const std::string& name) { return "#sampler-parameter-" + std::to_string(id(name)); }

		void set(const std::string& name, double value)
		{
			app.call("parameter.set",
				{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id(name)}}},
					{"value", value}});
		}

		test::TempDir folder;
		std::filesystem::path file = folder.path() / "sine.wav";
		std::filesystem::path other = folder.path() / "other.wav";
		test::UiApp app;
		ui::EventDisplay* display = nullptr; // the project window's
		uint64_t audio = 0;
		uint64_t track = 0;
		uint64_t channel = 0;
	};

	// A point of one window's pixels in another window's pixels, as captured mouse input stays in the window
	// pressed.
	ui::Point pixelsIn(const ui::Shell& shell, ui::WindowId from, const ui::Size& fromPixels, const ui::Point& at,
		ui::WindowId to, const ui::Size& toPixels)
	{
		const ui::Rect fromBounds = shell.bounds(from);
		const ui::Rect toBounds = shell.bounds(to);
		const double screenX = fromBounds.x + (static_cast<double>(at.x) * fromBounds.width / fromPixels.width);
		const double screenY = fromBounds.y + (static_cast<double>(at.y) * fromBounds.height / fromPixels.height);
		return {static_cast<int>(std::lround((screenX - toBounds.x) * toPixels.width / toBounds.width)),
			static_cast<int>(std::lround((screenY - toBounds.y) * toPixels.height / toBounds.height))};
	}
}

TEST_CASE("the sampler panel shows the selected sampler track and sets its parameters", "[ui]")
{
	Fixture f;
	f.select(f.audio);
	f.app.keys().run("window.sampler", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-panel", "empty"); }));
	f.open();
	CHECK(f.elements("#sampler-file").at(0).value("text", "") == "sine");
	// Every parameter has a control, in its section.
	CHECK(f.elements("#sampler-panel [parameter]").size() == 87);
	CHECK(!f.elements(".sampler-section[section=playback] " + f.control("Quality")).empty());
	CHECK(!f.elements(".sampler-section[section=playback] " + f.control("Warp")).empty());
	CHECK(!f.elements(".sampler-section[section=playback] " + f.control("Sync")).empty());
	CHECK(!f.elements(".sampler-section[section=playback] " + f.control("Original tempo")).empty());
	CHECK(!f.elements(".sampler-section[section=playback] " + f.control("Speed")).empty());
	CHECK(!f.elements(".sampler-section[section=playback] " + f.control("Warp mode")).empty());
	CHECK(!f.elements(".sampler-section[section=playback] " + f.control("Formant")).empty());
	CHECK(!f.elements(".sampler-section[section=voices] " + f.control("Slice threshold")).empty());
	CHECK(!f.elements(".sampler-section[section=voices] " + f.control("Slice fade in")).empty());
	CHECK(!f.elements(".sampler-section[section=voices] " + f.control("Slice mode")).empty());
	CHECK(!f.elements(".sampler-section[section=voices] " + f.control("Sample tempo")).empty());
	CHECK(!f.elements(".sampler-section[section=voices] " + f.control("Grid")).empty());
	CHECK(!f.elements(".sampler-section[section=keyboard] " + f.control("Root key")).empty());
	CHECK(!f.elements(".sampler-section[section=pitch] " + f.control("Glide")).empty());
	CHECK(!f.elements(".sampler-section[section=playback] " + f.control("Loop crossfade")).empty());
	CHECK(f.has(".sampler-key[key=\"60\"]", "root"));
	CHECK(f.has(".sampler-loop", "off"));

	// A toggle and a value field's wheel set the parameters.
	f.click(f.control("Reverse"));
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Reverse") == 1.0; }));
	f.click(f.control("Reverse"));
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Reverse") == 0.0; }));
	f.app.ui().wheel(std::nullopt, of(f.control("Coarse")), 0.0F, -1.0F);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Coarse") == 1.0; }));

	// A click on a key sets the root key, and the keyboard shows the key range.
	f.click(".sampler-key[key=\"48\"]");
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Root key") == 48.0; }));
	CHECK(f.has(".sampler-key[key=\"48\"]", "root"));
	f.set("Key high", 72.0);
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-key[key=\"73\"]", "outside"); }));
	CHECK(!f.has(".sampler-key[key=\"72\"]", "outside"));

	// Dragging the start marker to the middle of the display sets Start, in one undo step.
	const Json display = f.box("#sampler-display");
	const double x = display.at("x").get<double>();
	const double width = display.at("width").get<double>();
	const double y = display.at("y").get<double>() + (display.at("height").get<double>() / 2);
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.app.ui().drag(std::nullopt, of(".sampler-marker[marker=\"Start\"]"),
		{"", 0, ui::Point{static_cast<int>(x + (width / 2)), static_cast<int>(y)}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Start") - 0.5) < 0.02; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	const double left = f.box(".sampler-marker[marker=\"Start\"]").at("x").get<double>() +
		(f.box(".sampler-marker[marker=\"Start\"]").at("width").get<double>() / 2);
	CHECK_THAT(left, WithinAbs(x + (width / 2), 3.0));
	// The end marker can't go before the start.
	f.app.ui().drag(std::nullopt, of(".sampler-marker[marker=\"End\"]"),
		{"", 0, ui::Point{static_cast<int>(x + 2), static_cast<int>(y)}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("End") - f.parameter("Start")) < 1e-9; }));

	// A loop mode shows the loop.
	f.set("Loop mode", 1.0);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-loop", "off"); }));
}

TEST_CASE("the sampler panel's controls follow the automation", "[ui]")
{
	Fixture f;
	const Json lane = f.app
						  .call("automationLane.add",
							  {{"track", f.track}, {"target", {{"type", "instrument"}, {"parameter", f.id("Glide")}}}})
						  .at("lane")
						  .at("id");
	const double value = f.parameter("Glide");
	f.app.call("automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", value}, {"shape", "step"}},
					{{"position", 1920}, {"value", value + 1.0}, {"shape", "step"}}}}});
	f.open();
	const std::string control = f.control("Glide");
	const auto shows = [&](double expected)
	{
		return f.app.waitUntil(
			[&] { return std::abs(test::controlValue(f.app, std::nullopt, control) - expected) < 1e-3; });
	};
	CHECK(shows(value));
	f.app.call("transport.locate", {{"position", 96000}});
	CHECK(shows(value + 1.0));
	CHECK(f.parameter("Glide") == value);
}

TEST_CASE("Quality and Turntable are disabled while Warp is on", "[ui]")
{
	// Reference manual p. 718: Quality, and Turntable with it, are only available while Warp is off.
	Fixture f;
	f.open();
	const auto disabled = [&f](const std::string& name)
	{ return f.elements(f.control(name)).at(0).at("attributes").contains("disabled"); };
	CHECK(!disabled("Quality"));
	CHECK(!disabled("Turntable"));
	f.click(f.control("Warp"));
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Warp") == 1.0; }));
	REQUIRE(f.app.waitUntil([&] { return disabled("Quality") && disabled("Turntable"); }));
	f.click(f.control("Warp"));
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Warp") == 0.0; }));
	REQUIRE(f.app.waitUntil([&] { return !disabled("Quality") && !disabled("Turntable"); }));
}

TEST_CASE("Formant needs Warp in a mode but Music", "[ui]")
{
	// Reference manual p. 719 (#1122): the formant parameters aren't available in the warp mode Music.
	Fixture f;
	f.open();
	const auto disabled = [&f] { return f.elements(f.control("Formant")).at(0).at("attributes").contains("disabled"); };
	CHECK(disabled()); // Warp is off
	f.set("Warp", 1.0);
	f.set("Warp mode", 0.0); // Music
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Warp") == 1.0 && disabled(); }));
	f.set("Warp mode", 1.0); // Solo
	REQUIRE(f.app.waitUntil([&] { return !disabled(); }));
	f.set("Warp", 0.0);
	REQUIRE(f.app.waitUntil([&] { return disabled(); }));
}

TEST_CASE("a change of a setting in a transient slice mode finds the markers again in the same undo step", "[ui]")
{
	// Reference manual p. 720 (#1122): bursts at 0.1 s, 0.4 s and 0.7 s of a one-second sample.
	Fixture f;
	test::Audio bursts;
	bursts.samples.assign(48000, 0.0f);
	for (const int at : {4800, 19200, 33600})
		for (int i = 0; i < 960; ++i)
			bursts.samples[static_cast<size_t>(at) + static_cast<size_t>(i)] = static_cast<float>(
				0.8 * std::sin(2.0 * 3.14159265358979 * 2000.0 * i / 48000.0) * std::exp(-i / 240.0));
	const std::filesystem::path clicks = f.folder.path() / "clicks.wav";
	test::writeWav(clicks, bursts);
	f.app.call("sampler.load", {{"track", f.track}, {"path", clicks.u8string()}});
	f.set("Slice mode", 3.0); // Transient: set as a parameter, which finds no markers
	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Slice mode") == 3.0; }));
	CHECK(f.parameter("Slice marker count") == 0.0);
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.app.ui().wheel(std::nullopt, of(f.control("Slice threshold")), 0.0F, -1.0F);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Slice marker count") == 3.0; }));
	CHECK(f.parameter("Slice threshold") != -40.0);
	CHECK_THAT(f.parameter("Slice marker 1"), WithinAbs(0.1, 0.01));
	CHECK_THAT(f.parameter("Slice marker 3"), WithinAbs(0.7, 0.01));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("history.get").at("steps").size() == steps + 1; }));

	// Reverse counts the shares from the other end: the markers land on the reversed bursts, in one undo step.
	f.click(f.control("Reverse"));
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Reverse") == 1.0 && f.parameter("Slice marker 1") > 0.2; }));
	CHECK(f.parameter("Slice marker count") == 3.0);
	CHECK_THAT(f.parameter("Slice marker 1"), WithinAbs(0.3, 0.01));
	CHECK_THAT(f.parameter("Slice marker 2"), WithinAbs(0.6, 0.01));
	CHECK_THAT(f.parameter("Slice marker 3"), WithinAbs(0.9, 0.01));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("history.get").at("steps").size() == steps + 2; }));

	// Moving the range bar finds the transients within the new Start and End, in one undo step. (End is set through the
	// engine, which leaves the markers where they are.)
	f.click(f.control("Reverse"));
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Reverse") == 0.0 && f.parameter("Slice marker 1") < 0.2; }));
	f.set("End", 0.45);
	CHECK(f.parameter("Slice marker count") == 3.0);
	const Json display = f.box("#sampler-display");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::abs(f.box(".sampler-bar[bar=range]").at("width").get<double>() -
					   (0.45 * display.at("width").get<double>())) < 2.0;
		}));
	const Json bar = f.box(".sampler-bar[bar=range]");
	const ui::Point from{static_cast<int>(bar.at("x").get<double>() + (bar.at("width").get<double>() / 2)),
		static_cast<int>(bar.at("y").get<double>() + (bar.at("height").get<double>() / 2))};
	const size_t before = f.app.call("history.get").at("steps").size();
	f.app.ui().drag(std::nullopt, of(".sampler-bar[bar=range]"),
		{"", 0, ui::Point{from.x + static_cast<int>(0.2 * display.at("width").get<double>()), from.y}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Start") - 0.2) < 0.01; }));
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Slice marker count") == 1.0; }));
	CHECK_THAT(f.parameter("Slice marker 1"), WithinAbs(0.4, 0.01));
	CHECK(f.app.call("history.get").at("steps").size() == before + 1);
}

TEST_CASE("the bars between the markers move start and end, or the loop, together", "[ui]")
{
	Fixture f;
	f.set("Start", 0.2);
	f.set("End", 0.4);
	f.set("Loop mode", 1.0);
	f.set("Loop start", 0.05);
	f.set("Loop end", 0.15);
	f.open();
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-bar[bar=loop]", "off"); }));
	const Json display = f.box("#sampler-display");
	const double x = display.at("x").get<double>();
	const double width = display.at("width").get<double>();
	const auto centre = [&](const std::string& selector)
	{
		const Json bar = f.box(selector);
		return ui::Point{static_cast<int>(bar.at("x").get<double>() + (bar.at("width").get<double>() / 2)),
			static_cast<int>(bar.at("y").get<double>() + (bar.at("height").get<double>() / 2))};
	};
	// The bar lies between its markers.
	CHECK_THAT(f.box(".sampler-bar[bar=range]").at("x").get<double>(), WithinAbs(x + (0.2 * width), 2.0));
	CHECK_THAT(f.box(".sampler-bar[bar=range]").at("width").get<double>(), WithinAbs(0.2 * width, 2.0));

	// Dragging it keeps the distance, in one undo step.
	const size_t steps = f.app.call("history.get").at("steps").size();
	const ui::Point from = centre(".sampler-bar[bar=range]");
	f.app.ui().drag(std::nullopt, of(".sampler-bar[bar=range]"),
		{"", 0, ui::Point{from.x + static_cast<int>(0.3 * width), from.y}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Start") - 0.5) < 0.01; }));
	CHECK_THAT(f.parameter("End") - f.parameter("Start"), WithinAbs(0.2, 1e-9));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(".sampler-bar[bar=range]").at("x").get<double>() - (x + (0.5 * width))) < 2.0; }));

	// It stops at the end of the sample.
	const ui::Point moved = centre(".sampler-bar[bar=range]");
	f.app.ui().drag(std::nullopt, of(".sampler-bar[bar=range]"),
		{"", 0, ui::Point{moved.x + static_cast<int>(0.35 * width), moved.y}});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("End") == 1.0; }));
	CHECK_THAT(f.parameter("Start"), WithinAbs(0.8, 1e-9));

	// The loop's bar moves the loop.
	const ui::Point loop = centre(".sampler-bar[bar=loop]");
	f.app.ui().drag(
		std::nullopt, of(".sampler-bar[bar=loop]"), {"", 0, ui::Point{loop.x + static_cast<int>(0.3 * width), loop.y}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Loop start") - 0.35) < 0.01; }));
	CHECK_THAT(f.parameter("Loop end") - f.parameter("Loop start"), WithinAbs(0.1, 1e-9));

	// Without a loop mode the loop's bar is gone with the loop.
	f.set("Loop mode", 0.0);
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-bar[bar=loop]", "off"); }));
}

TEST_CASE("the display's ruler shows the sample's time in the format chosen, and its sliders zoom", "[ui]")
{
	// Reference manual p. 717 (#1122): the ruler over the display, its format a user setting, and the zoom sliders.
	Fixture f;
	f.set("Start", 0.5);
	f.open();
	const Json display = f.box("#sampler-display");
	const double x = display.at("x").get<double>();
	const double width = display.at("width").get<double>();
	const double y = display.at("y").get<double>() + (display.at("height").get<double>() / 2);
	const Json ruler = f.box(".sampler-ruler");
	CHECK_THAT(ruler.at("x").get<double>(), WithinAbs(x, 1.0));
	CHECK_THAT(ruler.at("width").get<double>(), WithinAbs(width, 1.0));
	CHECK(ruler.at("y").get<double>() < display.at("y").get<double>());
	const auto attribute = [&](const std::string& selector, const char* name)
	{ return f.elements(selector).at(0).at("attributes").value(name, std::string()); };
	CHECK(attribute(".sampler-ruler", "format") == "seconds");
	CHECK(std::stod(attribute(".sampler-ruler", "start")) == 0.0);
	// Its scale follows its width once it is laid out.
	REQUIRE(f.app.waitUntil([&] { return !attribute(".sampler-ruler", "scale").empty(); }));
	const double full = std::stod(attribute(".sampler-ruler", "scale"));
	CHECK(full > 0.0);

	// The format: the next one, samples, is the user setting.
	f.click("#sampler-ruler-format");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#sampler-ruler-format");
	REQUIRE(f.app.waitUntil([&] { return attribute(".sampler-ruler", "format") == "samples"; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.call("settings.get", {{"key", "ui.samplerPanel"}})
					   .at("value")
					   .value("rulerFormat", std::string()) == "samples";
		}));

	const auto slide = [&](const char* id, double fraction, bool vertical = false)
	{
		const Json box = f.box(id);
		const double from = box.at("x").get<double>() + (box.at("width").get<double>() * 0.5);
		const double top = box.at("y").get<double>() + (box.at("height").get<double>() * 0.5);
		f.app.ui().drag(std::nullopt, {"", 0, ui::Point{static_cast<int>(from), static_cast<int>(top)}},
			{"", 0,
				ui::Point{static_cast<int>(from + (vertical ? 0 : box.at("width").get<double>() * fraction)),
					static_cast<int>(top + (vertical ? box.at("height").get<double>() * fraction : 0))}});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	// Zoomed in around the middle: Start stays there, End goes out of sight and the ruler shows less.
	slide("#sampler-horizontal-zoom", 0.3);
	REQUIRE(f.app.waitUntil([&] { return std::stod(attribute(".sampler-ruler", "scale")) < full / 2; }));
	CHECK(std::stod(attribute(".sampler-ruler", "start")) > 0.0);
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown(); }));
	CHECK(f.wave()->span().length < 24000.0 / 2);
	// Below the finest cached peak level, columns follow the samples rather than repeating a block's peak.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			if (!f.peaksSpanShown())
				return false;
			const auto& high = f.wave()->channels().at(0).high;
			return !high.empty() && f.wave()->span().length / static_cast<double>(high.size()) < 256 &&
				*std::max_element(high.begin(), high.end()) - *std::min_element(high.begin(), high.end()) > 4000;
		}));
	const auto& high = f.wave()->channels().at(0).high;
	REQUIRE(!high.empty());
	CHECK(f.wave()->span().length / static_cast<double>(high.size()) < 256);
	CHECK(*std::max_element(high.begin(), high.end()) - *std::min_element(high.begin(), high.end()) > 4000);
	const auto centre = [&](const std::string& marker)
	{
		const Json box = f.box(".sampler-marker[marker=\"" + marker + "\"]");
		return box.at("x").get<double>() + (box.at("width").get<double>() / 2);
	};
	CHECK_THAT(centre("Start"), WithinAbs(x + (width / 2), 3.0));
	CHECK(f.has(".sampler-marker[marker=\"End\"]", "out-of-view"));
	CHECK(!f.has(".sampler-marker[marker=\"Start\"]", "out-of-view"));
	// A marker's drag counts in the part shown.
	f.app.ui().drag(std::nullopt, of(".sampler-marker[marker=\"Start\"]"),
		{"", 0, ui::Point{static_cast<int>(x + (width * 0.75)), static_cast<int>(y)}});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Start") > 0.5; }));
	CHECK(f.parameter("Start") < 0.7);
	CHECK_THAT(centre("Start"), WithinAbs(x + (width * 0.75), 3.0));

	// Scrolled to the start, the ruler starts at the sample's.
	slide("#sampler-scroll", -1.0);
	REQUIRE(f.app.waitUntil([&] { return std::stod(attribute(".sampler-ruler", "start")) == 0.0; }));
	CHECK(f.has(".sampler-marker[marker=\"Start\"]", "out-of-view"));
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown() && f.wave()->span().start == 0.0; }));

	// The vertical zoom raises the waveform's gain.
	CHECK(std::stod(attribute(".sampler-wave", "gain")) == 1.0);
	slide("#sampler-vertical-zoom", 0.3, true);
	REQUIRE(f.app.waitUntil([&] { return std::stod(attribute(".sampler-wave", "gain")) > 1.0; }));

	// Another sample shows whole again, at the gain of 1.
	f.app.call("sampler.load", {{"track", f.track}, {"path", f.other.u8string()}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::stod(attribute(".sampler-ruler", "start")) == 0.0 &&
				std::abs(std::stod(attribute(".sampler-ruler", "scale")) - full) < full * 1e-6 &&
				std::stod(attribute(".sampler-wave", "gain")) == 1.0;
		}));
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown() && f.wave()->span().length == 24000.0; }));
}

TEST_CASE("the display's ruler shows the format of the user setting", "[ui]")
{
	// Reference manual p. 717 (#1122): Bars+Beats set with settings.set shows on the ruler and in its drop-down.
	Fixture f;
	f.app.call("settings.set", {{"key", "ui.samplerPanel"}, {"value", {{"rulerFormat", "barsBeats"}}}});
	f.open();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json ruler = f.elements(".sampler-ruler");
			const Json format = f.elements("#sampler-ruler-format");
			return ruler.size() == 1 && ruler[0].at("attributes").value("format", std::string()) == "barsBeats" &&
				format.size() == 1 && format[0].at("attributes").value("value", std::string()) == "barsBeats";
		}));
}

TEST_CASE("the markers of the fades and the loop crossfade set their lengths", "[ui]")
{
	Fixture f;
	f.set("Start", 0.2);
	f.set("End", 0.8);
	f.set("Loop mode", 1.0);
	f.set("Loop start", 0.4);
	f.set("Loop end", 0.6);
	f.open();
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-marker[marker=\"Loop crossfade\"]", "off"); }));
	const Json display = f.box("#sampler-display");
	const double x = display.at("x").get<double>();
	const double width = display.at("width").get<double>();
	const auto centre = [&](const std::string& name)
	{
		const Json marker = f.box(".sampler-marker[marker=\"" + name + "\"]");
		return std::pair<double, double>{marker.at("x").get<double>() + (marker.at("width").get<double>() / 2),
			marker.at("y").get<double>() + (marker.at("height").get<double>() / 2)};
	};
	const auto dragTo = [&](const std::string& name, double share)
	{
		f.app.ui().drag(std::nullopt, of(".sampler-marker[marker=\"" + name + "\"]"),
			{"", 0, ui::Point{static_cast<int>(x + (share * width)), static_cast<int>(centre(name).second)}});
	};
	// Without fades they sit on Start and End, the crossfade's on the loop's end.
	CHECK_THAT(centre("Fade in").first, WithinAbs(x + (0.2 * width), 2.0));
	CHECK_THAT(centre("Fade out").first, WithinAbs(x + (0.8 * width), 2.0));
	CHECK_THAT(centre("Loop crossfade").first, WithinAbs(x + (0.6 * width), 2.0));
	// Start's and Loop end's markers can still be dragged from their flags where a length of 0 puts a marker on them.
	const auto dragFlag = [&](const std::string& name, double share)
	{
		const Json flag = f.box(".sampler-marker[marker=\"" + name + "\"] .sampler-marker-flag");
		const ui::Point from{static_cast<int>(flag.at("x").get<double>() + (flag.at("width").get<double>() / 2)),
			static_cast<int>(flag.at("y").get<double>() + (flag.at("height").get<double>() / 2))};
		f.app.ui().drag(std::nullopt, {"", 0, from}, {"", 0, ui::Point{static_cast<int>(x + (share * width)), from.y}});
	};
	dragFlag("Start", 0.25);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Start") - 0.25) < 0.01; }));
	CHECK(f.parameter("Fade in") == 0.0);
	CHECK_THAT(f.parameter("End"), WithinAbs(0.8, 1e-9));
	dragFlag("Loop end", 0.65);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Loop end") - 0.65) < 0.01; }));
	CHECK(f.parameter("Loop crossfade") == 0.0);
	CHECK_THAT(f.parameter("Loop start"), WithinAbs(0.4, 1e-9));
	f.set("Start", 0.2);
	f.set("Loop end", 0.6);
	REQUIRE(f.app.waitUntil([&] { return std::abs(centre("Fade in").first - (x + (0.2 * width))) < 3.0; }));
	REQUIRE(f.app.waitUntil([&] { return std::abs(centre("Loop crossfade").first - (x + (0.6 * width))) < 3.0; }));

	// Dragging the fade-in's marker sets its length from Start, in one undo step.
	const size_t steps = f.app.call("history.get").at("steps").size();
	dragTo("Fade in", 0.3);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Fade in") - 0.1) < 0.01; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	REQUIRE(f.app.waitUntil([&] { return std::abs(centre("Fade in").first - (x + (0.3 * width))) < 3.0; }));
	// The fade-out's from End; neither goes past the range.
	dragTo("Fade out", 0.6);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Fade out") - 0.2) < 0.01; }));
	dragTo("Fade in", 0.95);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Fade in") - 0.6) < 1e-9; }));
	// The crossfade's from the loop's end, no longer than the loop.
	dragTo("Loop crossfade", 0.5);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Loop crossfade") - 0.1) < 0.01; }));
	dragTo("Loop crossfade", 0.05);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Loop crossfade") - 0.2) < 1e-9; }));

	// Reversed, they are mirrored like the others.
	f.set("Reverse", 1.0);
	REQUIRE(f.app.waitUntil([&] { return std::abs(centre("Fade out").first - (x + (0.4 * width))) < 3.0; }));
	// Without a loop mode the crossfade's marker is gone with the loop.
	f.set("Loop mode", 0.0);
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-marker[marker=\"Loop crossfade\"]", "off"); }));
	CHECK(!f.has(".sampler-marker[marker=\"Fade in\"]", "off"));
}

TEST_CASE("the loop crossfade's marker goes no farther than the sampler's crossfade", "[ui]")
{
	// Between Start and the loop's start lies less than the loop: the sampler crossfades no more than that.
	Fixture f;
	f.set("Start", 0.3);
	f.set("End", 0.8);
	f.set("Loop mode", 1.0);
	f.set("Loop start", 0.4);
	f.set("Loop end", 0.6);
	f.set("Loop crossfade", 0.2);
	f.open();
	const std::string selector = ".sampler-marker[marker=\"Loop crossfade\"]";
	REQUIRE(f.app.waitUntil([&] { return !f.has(selector, "off"); }));
	const Json display = f.box("#sampler-display");
	const double x = display.at("x").get<double>();
	const double width = display.at("width").get<double>();
	const auto centre = [&]
	{
		const Json marker = f.box(selector);
		return std::pair<double, double>{marker.at("x").get<double>() + (marker.at("width").get<double>() / 2),
			marker.at("y").get<double>() + (marker.at("height").get<double>() / 2)};
	};
	REQUIRE(f.app.waitUntil([&] { return std::abs(centre().first - (x + (0.5 * width))) < 3.0; }));
	f.set("Loop crossfade", 0.0);
	REQUIRE(f.app.waitUntil([&] { return std::abs(centre().first - (x + (0.6 * width))) < 3.0; }));
	f.app.ui().drag(std::nullopt, of(selector),
		{"", 0, ui::Point{static_cast<int>(x + (0.35 * width)), static_cast<int>(centre().second)}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Loop crossfade") - 0.1) < 1e-9; }));
}

TEST_CASE("the sampler panel loads dropped files and normalizes the sample", "[ui]")
{
	Fixture f;
	f.open();
	const uint64_t before = f.samplerChannel().at("sample").get<uint64_t>();
	CHECK(!f.app.ui().drop(std::nullopt, of(".sampler-display"), {f.other}).at("element").is_null());
	REQUIRE(f.app.waitUntil([&] { return f.samplerChannel().at("sample") != before; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sampler-file").at(0).value("text", "") == "other"; }));

	// The sine's peak is half the full level: Normalize Sample raises it by 6 dB.
	f.click("#sampler-normalize");
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Sample gain") - 6.02) < 0.1; }));
}

TEST_CASE("Trim Sample shows the sample from its start to its end, Revert to Full Sample the whole file", "[ui]")
{
	// Reference manual p. 715 (#1122).
	Fixture f;
	f.set("Start", 0.5);
	f.open();
	const auto disabled = [&](const std::string& selector)
	{ return f.elements(selector).at(0).at("attributes").contains("disabled"); };
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown(); }));
	CHECK(f.wave()->span().length > 23000.0);
	CHECK(!disabled("#sampler-trim"));
	CHECK(disabled("#sampler-full")); // the sample is whole

	f.click("#sampler-trim");
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Trim start") == 0.5; }));
	CHECK(f.parameter("Start") == 0.0);
	// The display shows the trimmed sample, the file's second half, whole.
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown() && f.wave()->span().length <= 12000.0; }));
	CHECK(f.wave()->span().length > 11000.0);
	REQUIRE(f.app.waitUntil([&] { return !disabled("#sampler-full"); }));

	f.click("#sampler-full");
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Trim start") == 0.0; }));
	CHECK(f.parameter("Start") == 0.5);
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown() && f.wave()->span().length > 23000.0; }));

	// Neither in Slice playback mode, not even while the sample is trimmed (p. 715).
	f.click("#sampler-trim");
	REQUIRE(f.app.waitUntil([&] { return !disabled("#sampler-full"); }));
	f.set("Playback mode", 1.0);
	REQUIRE(f.app.waitUntil([&] { return disabled("#sampler-trim") && disabled("#sampler-full"); }));
}

TEST_CASE("Trim Sample trims to the range selected in the display, which a click there takes away", "[ui]")
{
	// Reference manual p. 715 (#1122): a selected range, else Start and End.
	Fixture f;
	f.open();
	const Json display = f.box("#sampler-display");
	const double x = display.at("x").get<double>();
	const double width = display.at("width").get<double>();
	const int y = static_cast<int>(display.at("y").get<double>() + (display.at("height").get<double>() / 2));
	const auto at = [&](double share) { return ui::Point{static_cast<int>(x + (share * width)), y}; };
	const auto select = [&](double from, double to)
	{
		f.app.ui().drag(std::nullopt, {"", 0, at(from)}, {"", 0, at(to)});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	REQUIRE(f.has(".sampler-selection", "off"));

	// A drag over the display selects a range, from right to left too.
	select(0.75, 0.25);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-selection", "off"); }));
	CHECK_THAT(f.box(".sampler-selection").at("x").get<double>(), WithinAbs(x + (0.25 * width), 2.0));
	CHECK_THAT(f.box(".sampler-selection").at("width").get<double>(), WithinAbs(0.5 * width, 2.0));

	// A click in the display takes it away.
	f.click("#sampler-display");
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-selection", "off"); }));

	// So does a click that wobbles by a pixel, which is no drag that selects.
	select(0.25, 0.75);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-selection", "off"); }));
	const ui::Point middle = at(0.5);
	f.app.ui().drag(std::nullopt, {"", 0, middle}, {"", 0, ui::Point{middle.x + 1, middle.y}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-selection", "off"); }));

	// And selecting another track.
	select(0.25, 0.75);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-selection", "off"); }));
	f.select(f.audio);
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-panel", "empty"); }));
	f.select(f.track);
	REQUIRE(f.app.waitUntil([&] { return !f.has("#sampler-panel", "empty"); }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-selection", "off"); }));

	// Trim Sample trims to the range, and the range is gone with the sample it was a part of.
	select(0.25, 0.75);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-selection", "off"); }));
	f.click("#sampler-trim");
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Trim start") > 0.0; }));
	CHECK_THAT(f.parameter("Trim start"), WithinAbs(0.25, 0.01));
	CHECK_THAT(f.parameter("Trim end"), WithinAbs(0.75, 0.01));
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-selection", "off"); }));

	// Reversed, the range is still the part of the file it shows. (Start and End stayed at the file's 0.25 and 0.75,
	// where their markers lie.)
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-full").at(0).at("attributes").contains("disabled"); }));
	f.click("#sampler-full");
	// The panel shows the whole sample again, which takes the range away, before the next one is selected.
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown() && f.wave()->span().length > 23000.0; }));
	f.set("Reverse", 1.0);
	REQUIRE(f.app.waitUntil([&] { return !f.elements(f.control("Reverse") + "[checked]").empty(); }));
	select(0.3, 0.5);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-selection", "off"); }));
	f.click("#sampler-trim");
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Trim start") > 0.0; }));
	CHECK_THAT(f.parameter("Trim start"), WithinAbs(0.3, 0.01));
	CHECK_THAT(f.parameter("Trim end"), WithinAbs(0.5, 0.01));

	// With Snap to Zero Crossing its ends go where the sample crosses zero (p. 713).
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-full").at(0).at("attributes").contains("disabled"); }));
	f.click("#sampler-full");
	// The panel shows the whole sample again, which takes the range away, before the next one is selected.
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown() && f.wave()->span().length > 23000.0; }));
	f.set("Reverse", 0.0);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.control("Reverse") + "[checked]").empty(); }));
	f.click("#sampler-zero");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-zero[checked]").empty(); }));
	// The fixture's sine, sin(frame * 0.05), crosses zero every 20 pi frames.
	const auto onCrossing = [](double share)
	{
		const double frame = share * 24000.0;
		const double period = 20.0 * 3.14159265358979323846;
		return std::abs(frame - (std::round(frame / period) * period)) <= 1.0;
	};
	// An undo right after Trim Sample, in the same step as the click, waits for the zero crossings and undoes the trim.
	select(0.35, 0.6);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-selection", "off"); }));
	ui::EngineBinding& binding = f.app.appUi().binding();
	f.app.ui().click(std::nullopt, of("#sampler-trim"), ui::MouseButton::Left, 1, {});
	f.app.keys().run("history.undo", Json::object(), f.app.main(), nullptr);
	REQUIRE(binding.settle(std::chrono::seconds(5)));
	REQUIRE(f.app.waitUntil(
		[&] { return binding.waiting("sampler.zeroCrossings") == 0 && binding.waiting("sampler.trim") == 0; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_THAT(f.parameter("Trim start"), WithinAbs(0.0, 1e-9));
	CHECK_THAT(f.parameter("Trim end"), WithinAbs(1.0, 1e-9));
	// The panel shows the whole sample again, which takes the range away, before the next one is selected.
	REQUIRE(f.app.waitUntil([&] { return f.peaksSpanShown() && f.wave()->span().length > 23000.0; }));
	select(0.35, 0.6);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-selection", "off"); }));
	f.click("#sampler-trim");
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Trim start") > 0.0; }));
	CHECK(std::abs(f.parameter("Trim start") - 0.35) < 0.01);
	CHECK(onCrossing(f.parameter("Trim start")));
	CHECK(onCrossing(f.parameter("Trim end")));
}

TEST_CASE("MIDI Reset sends All Sound Off and Reset All Controllers to the sampler on every channel", "[ui]")
{
	Fixture f;
	f.open();
	f.app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	f.app.call("audio.render", {{"frames", 128}}); // the new graph
	f.app.call("midi.capture", {{"start", true}});
	f.click("#sampler-midi-reset");
	std::vector<std::vector<int>> played;
	CHECK(f.app.waitUntil(
		[&]
		{
			f.app.call("audio.render", {{"frames", 128}});
			const Json captured = f.app.call("midi.capture");
			for (const Json& message : captured.at("captured"))
				if (message.at("channel") == f.channel)
					played.push_back(message.at("bytes").get<std::vector<int>>());
			return played.size() >= 32;
		}));
	std::vector<std::vector<int>> expected;
	for (int channel = 0; channel < 16; ++channel)
		for (const int controller : {120, 121})
			expected.push_back({0xB0 + channel, controller, 0});
	CHECK(played == expected);
	CHECK(f.elements("#sampler-message").at(0).value("text", "").empty());
}

TEST_CASE(
	"Snap to Zero Crossing ends a marker's or a bar's drag where the sample crosses zero, in the drag's undo step",
	"[ui]")
{
	Fixture f;
	f.open();
	const Json display = f.box("#sampler-display");
	const double x = display.at("x").get<double>();
	const double width = display.at("width").get<double>();
	const int y = static_cast<int>(display.at("y").get<double>() + (display.at("height").get<double>() / 2));
	const auto dragStart = [&](double share)
	{
		f.app.ui().drag(std::nullopt, of(".sampler-marker[marker=\"Start\"]"),
			{"", 0, ui::Point{static_cast<int>(x + (share * width)), y}});
	};
	// The fixture's sine, sin(frame * 0.05), crosses zero every 20 pi frames.
	const auto onCrossing = [](double share)
	{
		const double frame = share * 24000.0;
		const double period = 20.0 * 3.14159265358979323846;
		return std::abs(frame - (std::round(frame / period) * period)) <= 1.0;
	};
	const auto setting = [&] { return f.app.call("settings.get", {{"key", "ui.samplerPanel"}}).at("value"); };
	dragStart(0.3);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Start") - 0.3) < 0.01; }));

	f.click("#sampler-zero");
	REQUIRE(f.app.waitUntil([&] { return setting().value("snapToZero", false); }));
	CHECK(!f.elements("#sampler-zero[checked]").empty());
	const size_t steps = f.app.call("history.get").at("steps").size();
	dragStart(0.4);
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.parameter("Start") - 0.4) < 0.01 && onCrossing(f.parameter("Start")); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	// End stays after Start.
	CHECK(f.parameter("End") >= f.parameter("Start"));

	// A bar's drag ends with both its markers on zero crossings, in the same undo step.
	f.set("End", 0.6);
	const std::string range = ".sampler-bar[bar=range]";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json bar = f.box(range);
			return std::abs(bar.at("x").get<double>() + bar.at("width").get<double>() - (x + (0.6 * width))) < 2.0;
		}));
	const size_t barSteps = f.app.call("history.get").at("steps").size();
	const Json bar = f.box(range);
	const int barX = static_cast<int>(bar.at("x").get<double>() + (bar.at("width").get<double>() / 2));
	const int barY = static_cast<int>(bar.at("y").get<double>() + (bar.at("height").get<double>() / 2));
	f.app.ui().drag(std::nullopt, of(range), {"", 0, ui::Point{barX + static_cast<int>(0.1 * width), barY}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::abs(f.parameter("Start") - 0.5) < 0.01 && onCrossing(f.parameter("Start")) &&
				std::abs(f.parameter("End") - 0.7) < 0.01 && onCrossing(f.parameter("End"));
		}));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.call("history.get").at("steps").size() == barSteps + 1);

	// Off again, the setting says so.
	f.click("#sampler-zero");
	REQUIRE(f.app.waitUntil([&] { return !setting().value("snapToZero", true); }));
}

TEST_CASE("the event received indicator lights up at notes and controllers from the track's MIDI input", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Fixture f(std::move(backends));
	f.open();
	// RmlUi's clock stands still, so that the indicator stays lit until the test moves it on.
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const std::unique_ptr<midi::Output> device = dummy.openOutput("Keys");
	// The device plays a message, and the panel hears of it (midi.activity, which offline the test runs).
	const auto play = [&](const std::vector<uint8_t>& bytes)
	{
		audio::MidiMessage message;
		message.size = static_cast<uint8_t>(bytes.size());
		std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
		device->send(message, hostTime() - 1000000000);
		if (!f.app.call("audio.get").at("running").get<bool>())
		{
			f.app.call("audio.render", {{"frames", 128}});
			f.app.call("midi.activity");
		}
		for (int i = 0; i < 3; ++i)
			f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto lit = [&] { return f.has("#sampler-received", "lit"); };
	const auto putOut = [&]
	{
		clock->advance(1.0);
		return f.app.waitUntil([&] { return !lit(); });
	};
	CHECK(!lit());
	// A note-off doesn't light it, a note-on and a controller do, until it goes out on its own.
	play({0x80, 60, 0});
	CHECK(!lit());
	play({0x90, 60, 100});
	CHECK(lit());
	CHECK(putOut());
	play({0xB3, 1, 64});
	CHECK(lit());
	CHECK(putOut());

	// An input that isn't among all MIDI inputs, which the track takes, doesn't light it.
	std::string id;
	const Json ports = f.app.call("midi.ports");
	for (const Json& port : ports.at("ports"))
		if (port.at("input") == true && port.at("name") == "Keys")
			id = port.at("id").get<std::string>();
	REQUIRE(!id.empty());
	f.app.call("midi.setPort", {{"id", id}, {"input", true}, {"inAllInputs", false}});
	for (int i = 0; i < 3; ++i)
		f.app.shell().step(std::chrono::milliseconds(0));
	play({0x90, 62, 100});
	CHECK(!lit());
}

TEST_CASE("Add Sampler Track opens the add track dialog on its Sampler page", "[ui]")
{
	Fixture f;
	f.select(f.audio);
	f.app.keys().run("project.addSamplerTrack", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#add-track-dialog").empty(); }));
	CHECK(f.elements("#track-types").at(0).at("attributes").at("value") == "sampler");
	CHECK(f.elements("#track-instrument").empty());
	// Input Routing (p. 144): All MIDI Inputs, then Chord Pads and Not Connected.
	CHECK(f.elements("#track-midi-input").at(0).value("value", "") == "all");
	f.click("#track-midi-input");
	f.app.ui().key(std::nullopt, "Down");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#track-midi-input");
	REQUIRE(f.elements("#track-midi-input").at(0).value("value", "") == "none");
	// Event Type (p. 144): MIDI Part, then Pattern Event.
	CHECK(f.elements("#track-event-type").at(0).value("value", "") == "midiPart");
	f.click("#track-event-type");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#track-event-type");
	REQUIRE(f.elements("#track-event-type").at(0).value("value", "") == "pattern");
	f.click("#add-track-confirm");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#add-track-dialog").empty(); }));
	const Json project = f.app.call("project.get");
	// Below the selected audio track, named as sampler.create names it.
	REQUIRE(project.at("tracks").size() == 3);
	const Json& added = project.at("tracks").at(1);
	CHECK(added.at("name") == "Sampler 02");
	CHECK(added.at("type") == "instrument");
	CHECK(added.at("eventType") == "pattern");
	for (const Json& each : project.at("channels"))
		if (each.at("id") == added.at("channel"))
		{
			CHECK(each.at("instrument") == "sampler");
			CHECK(each.at("midiInput") == "none");
		}
}

TEST_CASE("Switch between A/B Settings in the sampler panel's toolbar plays and shows the other settings", "[ui]")
{
	// Reference manual p. 713.
	Fixture f;
	f.open();
	const auto shown = [&](double cutoff)
	{
		const Json control = f.elements(f.control("Cutoff"));
		return control.size() == 1 &&
			std::abs(std::stod(control.at(0).at("attributes").value("value", "0")) - cutoff) < 1e-3;
	};
	f.set("Cutoff", 1000.0);
	REQUIRE(f.app.waitUntil([&] { return shown(1000.0); }));
	CHECK(f.elements("#sampler-ab").at(0).value("text", "") == "A");

	f.click("#sampler-ab");
	REQUIRE(f.app.waitUntil([&] { return f.samplerChannel().at("settingsB") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sampler-ab").at(0).value("text", "") == "B"; }));
	CHECK(!f.elements("#sampler-ab[checked]").empty());
	f.set("Cutoff", 2000.0); // B's own
	REQUIRE(f.app.waitUntil([&] { return shown(2000.0); }));

	f.click("#sampler-ab");
	REQUIRE(f.app.waitUntil([&] { return f.samplerChannel().at("settingsB") == false; }));
	REQUIRE(f.app.waitUntil([&] { return shown(1000.0) && f.elements("#sampler-ab").at(0).value("text", "") == "A"; }));
	CHECK(f.elements("#sampler-ab[checked]").empty());

	// A switch from elsewhere shows too.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return shown(2000.0) && !f.elements("#sampler-ab[checked]").empty(); }));
}

TEST_CASE("the sampler panel's Undo and Redo move only its own settings steps", "[ui]")
{
	// Reference manual pp. 712, 730.
	Fixture f;
	const uint64_t second = f.app.call("sampler.create").at("track").at("id").get<uint64_t>();
	f.open();
	const auto shown = [&](double cutoff)
	{
		const Json control = f.elements(f.control("Cutoff"));
		return control.size() == 1 &&
			std::abs(std::stod(control.at(0).at("attributes").value("value", "0")) - cutoff) < 1e-3;
	};
	const auto enabled = [&](const char* button) { return f.elements(std::string(button) + "[disabled]").empty(); };
	REQUIRE(!enabled("#sampler-undo")); // the track's creation is no sampler step
	CHECK(!enabled("#sampler-redo"));

	f.set("Cutoff", 1000.0);
	REQUIRE(f.app.waitUntil([&] { return shown(1000.0) && enabled("#sampler-undo"); }));
	f.set("Cutoff", 2000.0);
	REQUIRE(f.app.waitUntil([&] { return shown(2000.0); }));
	f.click("#sampler-undo");
	REQUIRE(f.app.waitUntil([&] { return shown(1000.0) && enabled("#sampler-redo"); }));
	f.click("#sampler-redo");
	REQUIRE(f.app.waitUntil([&] { return shown(2000.0) && !enabled("#sampler-redo"); }));

	// A step of another kind on top: the panel's Undo is off until it is undone.
	f.app.call("track.set", {{"track", f.samplerChannel().at("track")}, {"name", "Keys"}});
	REQUIRE(f.app.waitUntil([&] { return !enabled("#sampler-undo"); }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return enabled("#sampler-undo"); }));

	// The step is the first track's: the second sampler track's panel has no Undo for it, and it is back for the first.
	f.select(second);
	REQUIRE(f.app.waitUntil([&] { return !enabled("#sampler-undo"); }));
	f.select(f.track);
	REQUIRE(f.app.waitUntil([&] { return enabled("#sampler-undo"); }));
}

TEST_CASE("the sampler panel's envelope editors add and move nodes", "[ui]")
{
	// Reference manual pp. 722-727 (#1122): a double-click on the curve adds a node, and a drag moves it and the nodes
	// after it, each one undo step through sampler.envelope.
	Fixture f;
	f.app.setDpRatio(1.0F);
	f.open();
	CHECK(f.has("#sampler-envelope-pitch", "off"));
	// The toggle is in the Pitch section's header.
	REQUIRE(
		f.elements(".sampler-section[section=pitch] .sampler-section-title #sampler-envelope-toggle-pitch").size() ==
		1);
	f.click("#sampler-envelope-toggle-pitch");
	REQUIRE(f.app.waitUntil([&] { return !f.has("#sampler-envelope-pitch", "off"); }));
	// The default envelope has two nodes: the start at level 0 and the second at level 1, both at 0 s.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".sampler-node-dot").size() == 2; }));
	CHECK(f.has(".sampler-node:nth-child(2)", "sustain"));
	const Json graph = f.box("#sampler-envelope-plot-pitch");
	const double x = graph.at("x").get<double>();
	const double width = graph.at("width").get<double>();
	const double y = graph.at("y").get<double>();
	const double height = graph.at("height").get<double>();
	REQUIRE(width > 0.0);
	REQUIRE(height > 0.0);
	const auto node = [&](int index)
	{ return f.elements(".sampler-node-dot[node=\"" + std::to_string(index) + "\"]"); };
	const auto attribute = [&](int index, const char* name)
	{
		const Json found = node(index);
		return found.size() == 1 ? std::stod(found[0].at("attributes").value(name, "-1")) : -1.0;
	};
	const auto at = [&](double time, double level)
	{ return ui::Point{static_cast<int>(x + (width * time)), static_cast<int>(y + (height * (1.0 - level)))}; };
	const auto steps = [&] { return f.app.call("history.get").at("steps").size(); };
	const size_t before = steps();

	// A single click in the graph adds nothing; a double-click at the middle, a quarter below its top, adds a node
	// there (the span is one second).
	f.app.ui().click(std::nullopt, {"", 0, at(0.25, 0.5)}, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.parameter("Pitch envelope node count") == 2.0);
	CHECK(steps() == before);
	f.app.ui().click(std::nullopt, {"", 0, at(0.5, 0.75)}, ui::MouseButton::Left, 2, {});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Pitch envelope node count") == 3.0; }));
	CHECK_THAT(f.parameter("Pitch envelope node 2 time"), WithinAbs(0.5, 0.03));
	CHECK_THAT(f.parameter("Pitch envelope node 2 level"), WithinAbs(0.75, 0.03));
	CHECK(steps() == before + 1);
	REQUIRE(f.app.waitUntil([&] { return node(2).size() == 1; }));

	// A second node, later on: a drag of the first one takes it along.
	f.app.ui().click(std::nullopt, {"", 0, at(0.9, 0.5)}, ui::MouseButton::Left, 2, {});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Pitch envelope node count") == 4.0; }));
	CHECK_THAT(f.parameter("Pitch envelope node 3 time"), WithinAbs(0.9, 0.03));
	REQUIRE(f.app.waitUntil([&] { return node(3).size() == 1; }));

	// The graph now shows 1.125 s. A drag moves the node in one undo step, to a little more than half of it and a
	// quarter up from the bottom, and the node after it moves by the same time.
	const double span = 1.125;
	f.app.ui().drag(std::nullopt, of(".sampler-node-dot[node=\"2\"]"), {"", 0, at(0.55, 0.25)});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Pitch envelope node 2 time") > 0.55; }));
	CHECK_THAT(f.parameter("Pitch envelope node 2 time"), WithinAbs(0.55 * span, 0.03));
	CHECK_THAT(f.parameter("Pitch envelope node 2 level"), WithinAbs(0.25, 0.05));
	CHECK_THAT(
		f.parameter("Pitch envelope node 3 time") - f.parameter("Pitch envelope node 2 time"), WithinAbs(0.4, 0.02));
	CHECK(f.parameter("Pitch envelope node 3 time") > 0.95);
	CHECK(steps() == before + 3);
	REQUIRE(f.app.waitUntil([&] { return std::abs(attribute(2, "time") - (0.55 * span)) < 0.03; }));
}

TEST_CASE("the sampler panel's envelope editors set and remove nodes and drag the amp envelope's sustain node", "[ui]")
{
	// Reference manual pp. 722-727 (#1122): the graph's context menu makes a node the sustain node, a double-click on
	// a node takes it away (but not the sustain node), each one undo step through sampler.envelope, and a drag of the
	// amp envelope's sustain node moves the Decay and the Sustain.
	Fixture f;
	f.app.setDpRatio(1.0F);
	f.open();
	Json nodes = Json::array();
	for (const auto& [time, level] : {std::pair{0.0, 0.0}, {0.0, 1.0}, {0.61875, 0.25}, {1.01875, 0.5}})
		nodes.push_back({{"time", time}, {"level", level}});
	f.app.call("sampler.envelope", {{"track", f.track}, {"envelope", "pitch"}, {"nodes", nodes}, {"sustain", 1}});
	f.click("#sampler-envelope-toggle-pitch");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".sampler-node-dot").size() == 4; }));
	const auto steps = [&] { return f.app.call("history.get").at("steps").size(); };

	// A right click on a node opens the graph's context menu, whose Set Sustain Node makes it the sustain node.
	const auto setSustain = [&](int index)
	{
		f.app.ui().click(std::nullopt, of(".sampler-node-dot[node=\"" + std::to_string(index) + "\"]"),
			ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-envelope-menu", "open"); }));
		f.click(".sampler-envelope-menu menuitem[sampler-action=\"sustain\"]");
		REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-envelope-menu", "open"); }));
	};
	setSustain(2);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Pitch envelope sustain node") == 2.0; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-node:nth-child(3)", "sustain"); }));

	// The sustain node can't be removed by a double-click on it.
	const size_t count = steps();
	f.app.ui().click(std::nullopt, of(".sampler-node-dot[node=\"2\"]"), ui::MouseButton::Left, 2, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.parameter("Pitch envelope node count") == 4.0);
	CHECK(steps() == count);

	// With the last node the sustain node, a double-click takes node 2 away, and the sustain node stays the last one.
	setSustain(3);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Pitch envelope sustain node") == 3.0; }));
	f.app.ui().click(std::nullopt, of(".sampler-node-dot[node=\"2\"]"), ui::MouseButton::Left, 2, {});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Pitch envelope node count") == 3.0; }));
	CHECK(f.parameter("Pitch envelope sustain node") == 2.0);
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(".sampler-node-dot").size() == 4 && f.has(".sampler-node:nth-child(4)", "off"); }));

	// The amp envelope's attack, sustain and release nodes are Attack, Decay, Sustain and Release.
	f.click("#sampler-envelope-toggle-amp");
	REQUIRE(f.app.waitUntil([&] { return !f.has("#sampler-envelope-amp", "off"); }));
	const Json amp = f.box("#sampler-envelope-plot-amp");
	// Its sustain node (which lies on the attack node here, the later one on top) drags the Decay and the Sustain.
	f.app.ui().drag(std::nullopt, of("#sampler-envelope-plot-amp .sampler-node-dot[node=\"2\"]"),
		{"", 0,
			ui::Point{static_cast<int>(amp.at("x").get<double>() + (amp.at("width").get<double>() * 0.2)),
				static_cast<int>(amp.at("y").get<double>() + (amp.at("height").get<double>() * 0.5))}});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Decay") > 100.0; }));
	CHECK_THAT(f.parameter("Decay"), WithinAbs(200.0, 15.0));
	CHECK_THAT(f.parameter("Sustain"), WithinAbs(50.0, 5.0));
}

TEST_CASE("the sampler panel's envelope editors select nodes, move them together and edit them as numbers", "[ui]")
{
	// Reference manual pp. 724-727 (#1122): a click selects a node, Shift adds, a rectangle and Mod+A select several,
	// the arrow keys step, a drag moves the selected nodes (with Fixed Mode on only them), the Time and Level fields
	// set the focused node's, Delete takes the selected nodes away and the context menu copies, pastes and flips.
	Fixture f;
	f.app.setDpRatio(1.0F);
	f.open();
	const auto point = [](double time, double level) { return std::pair{time, level}; };
	Json nodes = Json::array();
	for (const auto& [time, level] :
		{point(0.0, 0.0), point(0.1, 1.0), point(0.3, 0.6), point(0.5, 0.4), point(0.7, 0.2)})
		nodes.push_back({{"time", time}, {"level", level}});
	f.app.call("sampler.envelope", {{"track", f.track}, {"envelope", "pitch"}, {"nodes", nodes}, {"sustain", 1}});
	f.click("#sampler-envelope-toggle-pitch");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".sampler-node-dot").size() == 5; }));
	const Json graph = f.box("#sampler-envelope-plot-pitch");
	const auto at = [&](double time, double level)
	{
		return ui::Point{static_cast<int>(graph.at("x").get<double>() + (graph.at("width").get<double>() * time)),
			static_cast<int>(graph.at("y").get<double>() + (graph.at("height").get<double>() * (1.0 - level)))};
	};
	const auto dot = [](int index) { return of(".sampler-node-dot[node=\"" + std::to_string(index) + "\"]"); };
	const auto selected = [&]
	{
		std::vector<int> result;
		for (const Json& each : f.elements(".sampler-node.selected .sampler-node-dot"))
			result.push_back(std::stoi(each.at("attributes").value("node", "-1")));
		return result;
	};
	const auto node = [&](int index, const char* what)
	{ return f.parameter("Pitch envelope node " + std::to_string(index) + " " + what); };
	using Nodes = std::vector<int>;

	// A click selects a node, Shift and a click adds one, a click on the curve selects none.
	f.app.ui().click(std::nullopt, dot(2), ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return selected() == Nodes{2}; }));
	f.app.ui().click(std::nullopt, dot(3), ui::MouseButton::Left, 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return selected() == Nodes{2, 3}; }));
	f.app.ui().click(std::nullopt, {"", 0, at(0.9, 0.9)}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return selected().empty(); }));
	// A rectangle selects the nodes in it.
	f.app.ui().drag(std::nullopt, {"", 0, at(0.2, 0.9)}, {"", 0, at(0.6, 0.3)});
	REQUIRE(f.app.waitUntil(
		[&] { return selected() == Nodes{2, 3} && f.has("#sampler-envelope-plot-pitch .sampler-node-rect", "off"); }));

	// Fixed Mode off: dragging a selected node moves the selected ones, and the node after them follows in time.
	f.app.ui().drag(std::nullopt, dot(2), {"", 0, at(0.4, 0.5)});
	REQUIRE(f.app.waitUntil([&] { return node(2, "time") > 0.35; }));
	CHECK_THAT(node(2, "time"), WithinAbs(0.4, 0.03));
	CHECK_THAT(node(2, "level"), WithinAbs(0.5, 0.05));
	CHECK_THAT(node(3, "time"), WithinAbs(0.6, 0.03));
	CHECK_THAT(node(3, "level"), WithinAbs(0.3, 0.05));
	CHECK_THAT(node(4, "time"), WithinAbs(0.8, 0.03));
	CHECK_THAT(node(4, "level"), WithinAbs(0.2, 0.001));
	CHECK(selected() == Nodes{2, 3});

	// Fixed Mode on: only the selected nodes move.
	f.click("#sampler-envelope-fixed-pitch");
	f.app.ui().drag(std::nullopt, dot(3), {"", 0, at(0.7, 0.3)});
	REQUIRE(f.app.waitUntil([&] { return node(3, "time") > 0.65; }));
	CHECK_THAT(node(2, "time"), WithinAbs(0.5, 0.03));
	CHECK_THAT(node(3, "time"), WithinAbs(0.7, 0.03));
	CHECK_THAT(node(4, "time"), WithinAbs(0.8, 0.03));

	// The focused node's Time (seconds from the node before) and Level (percent).
	const auto type = [&](const char* field, const char* text)
	{
		f.app.ui().click(std::nullopt, of(field), ui::MouseButton::Left, 2, {});
		f.app.ui().key(std::nullopt, "Mod+A");
		f.app.ui().text(std::nullopt, text);
		f.app.ui().key(std::nullopt, "Enter");
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	type("#sampler-envelope-time-pitch", "0.25"); // from the node before it, which is at 0.5
	REQUIRE(f.app.waitUntil([&] { return node(3, "time") > 0.74; }));
	CHECK_THAT(node(3, "time"), WithinAbs(0.75, 0.002));
	CHECK_THAT(node(2, "time"), WithinAbs(0.5, 0.03)); // the node before it stays: only the focused node moves
	CHECK_THAT(node(3, "time") - node(2, "time"), WithinAbs(0.25, 0.002));
	// Fixed Mode off: the nodes after the focused one follow it, the node before it stays.
	f.click("#sampler-envelope-fixed-pitch");
	type("#sampler-envelope-time-pitch", "0.3");
	REQUIRE(f.app.waitUntil([&] { return node(3, "time") > 0.79; }));
	CHECK_THAT(node(3, "time") - node(2, "time"), WithinAbs(0.3, 0.002));
	CHECK_THAT(node(2, "time"), WithinAbs(0.5, 0.03));
	CHECK_THAT(node(4, "time"), WithinAbs(0.85, 0.03));
	f.click("#sampler-envelope-fixed-pitch");
	type("#sampler-envelope-level-pitch", "50");
	REQUIRE(f.app.waitUntil([&] { return node(3, "level") > 0.45; }));
	CHECK_THAT(node(3, "level"), WithinAbs(0.5, 0.002));
}

TEST_CASE("the sampler panel's envelope editors select with the keyboard, delete nodes and copy, paste and invert them",
	"[ui]")
{
	// Reference manual pp. 725-727 (#1122): Mod+A selects all the nodes and the arrow keys step from one to the next,
	// Delete takes the selected nodes away (the sustain node and the first node stay, and with Fixed Mode off the nodes
	// after close the gap), and the context menu copies, pastes and inverts the selected nodes' levels.
	Fixture f;
	f.app.setDpRatio(1.0F);
	f.open();
	Json nodes = Json::array();
	for (const auto& [time, level] : {std::pair{0.0, 0.0}, {0.1, 1.0}, {0.5, 0.5}, {0.75, 0.5}, {0.8, 0.2}})
		nodes.push_back({{"time", time}, {"level", level}});
	f.app.call("sampler.envelope", {{"track", f.track}, {"envelope", "pitch"}, {"nodes", nodes}, {"sustain", 1}});
	f.click("#sampler-envelope-toggle-pitch");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".sampler-node-dot").size() == 5; }));
	const Json graph = f.box("#sampler-envelope-plot-pitch");
	const auto at = [&](double time, double level)
	{
		return ui::Point{static_cast<int>(graph.at("x").get<double>() + (graph.at("width").get<double>() * time)),
			static_cast<int>(graph.at("y").get<double>() + (graph.at("height").get<double>() * (1.0 - level)))};
	};
	const auto dot = [](int index) { return of(".sampler-node-dot[node=\"" + std::to_string(index) + "\"]"); };
	const auto selected = [&]
	{
		std::vector<int> result;
		for (const Json& each : f.elements(".sampler-node.selected .sampler-node-dot"))
			result.push_back(std::stoi(each.at("attributes").value("node", "-1")));
		return result;
	};
	const auto node = [&](int index, const char* what)
	{ return f.parameter("Pitch envelope node " + std::to_string(index) + " " + what); };
	using Nodes = std::vector<int>;
	// Fixed Mode is on for the delete below, which turns it off to close the gap.
	f.click("#sampler-envelope-fixed-pitch");

	// Mod+A selects all the nodes, the arrow keys step from one to the next.
	f.app.ui().click(std::nullopt, {"", 0, at(0.9, 0.9)}, ui::MouseButton::Left, 1, {});
	f.app.ui().key(std::nullopt, "Mod+A");
	REQUIRE(f.app.waitUntil([&] { return selected() == Nodes{0, 1, 2, 3, 4}; }));
	f.app.ui().key(std::nullopt, "Right");
	REQUIRE(f.app.waitUntil([&] { return selected().size() == 1; }));
	f.app.ui().key(std::nullopt, "Right");
	REQUIRE(f.app.waitUntil([&] { return !selected().empty() && selected().front() == 2; }));

	// Delete takes the selected nodes away, the sustain node and the first node stay; with Fixed Mode off the nodes
	// after close the gap.
	f.click("#sampler-envelope-fixed-pitch");
	f.app.ui().click(std::nullopt, dot(3), ui::MouseButton::Left, 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return selected() == Nodes{2, 3}; }));
	f.app.ui().key(std::nullopt, "Delete");
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Pitch envelope node count") == 3.0; }));
	CHECK(f.parameter("Pitch envelope sustain node") == 1.0);
	CHECK_THAT(node(2, "time"), WithinAbs(0.15, 0.03));
	CHECK(selected().empty());

	// The context menu: Copy and Paste at the mouse (the nodes after move later with Fixed Mode off), Invert Levels.
	const auto menu = [&](const ui::Target& where, const char* action)
	{
		f.app.ui().click(std::nullopt, where, ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-envelope-menu", "open"); }));
		f.click(std::string(".sampler-envelope-menu menuitem[sampler-action=\"") + action + "\"]");
		REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-envelope-menu", "open"); }));
	};
	const double level = node(2, "level");
	menu(dot(2), "copy");
	menu({"", 0, at(0.5, 0.5)}, "paste");
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Pitch envelope node count") == 4.0; }));
	CHECK_THAT(node(3, "time"), WithinAbs(0.5, 0.03));
	CHECK_THAT(node(3, "level"), WithinAbs(level, 0.001));
	f.app.ui().click(std::nullopt, {"", 0, at(0.95, 0.9)}, ui::MouseButton::Left, 1, {});
	f.app.ui().key(std::nullopt, "Mod+A");
	REQUIRE(f.app.waitUntil([&] { return selected() == Nodes{0, 1, 2, 3}; }));
	menu(dot(1), "invert");
	REQUIRE(f.app.waitUntil([&] { return node(1, "level") < 0.5; }));
	CHECK_THAT(node(2, "level"), WithinAbs(1.0 - level, 0.001));
}

namespace
{
	// The pitch envelope's graph open in the sampler panel with five nodes at 0, 0.1 (the sustain node), 0.3, 0.5
	// and 0.7 s by default, and what the envelope editors' tests read and click: where a time and level are, a node's
	// dot, the nodes selected, a node's values and the graph's context menu.
	struct EnvelopeRig
	{
		Fixture f;
		Json graph;

		explicit EnvelopeRig(const std::vector<std::pair<double, double>>& points = {{0.0, 0.0}, {0.1, 1.0}, {0.3, 0.6},
								 {0.5, 0.4}, {0.7, 0.2}},
			int sustain = 1)
		{
			f.app.setDpRatio(1.0F);
			f.open();
			Json nodes = Json::array();
			for (const auto& [time, level] : points)
				nodes.push_back({{"time", time}, {"level", level}});
			f.app.call("sampler.envelope",
				{{"track", f.track}, {"envelope", "pitch"}, {"nodes", nodes}, {"sustain", sustain}});
			f.click("#sampler-envelope-toggle-pitch");
			REQUIRE(f.app.waitUntil([&] { return f.elements(".sampler-node-dot").size() == points.size(); }));
			graph = f.box("#sampler-envelope-plot-pitch");
		}

		ui::Point at(double time, double level) const
		{
			return {static_cast<int>(graph.at("x").get<double>() + (graph.at("width").get<double>() * time)),
				static_cast<int>(graph.at("y").get<double>() + (graph.at("height").get<double>() * (1.0 - level)))};
		}

		static ui::Target dot(int index) { return of(".sampler-node-dot[node=\"" + std::to_string(index) + "\"]"); }

		std::vector<int> selected()
		{
			std::vector<int> result;
			for (const Json& each : f.elements(".sampler-node.selected .sampler-node-dot"))
				result.push_back(std::stoi(each.at("attributes").value("node", "-1")));
			return result;
		}

		double node(int index, const char* what)
		{
			return f.parameter("Pitch envelope node " + std::to_string(index) + " " + what);
		}

		// Selects nodes: a click on the first, Shift and a click on each of the others.
		void select(const std::vector<int>& indices)
		{
			f.app.ui().click(std::nullopt, dot(indices.front()), ui::MouseButton::Left, 1, {});
			for (size_t at = 1; at < indices.size(); ++at)
				f.app.ui().click(std::nullopt, dot(indices[at]), ui::MouseButton::Left, 1, {"shift"});
			REQUIRE(f.app.waitUntil([&] { return selected() == indices; }));
		}

		// An item of the context menu that a right click at where opens.
		void menu(const ui::Target& where, const char* action)
		{
			f.app.ui().click(std::nullopt, where, ui::MouseButton::Right, 1, {});
			f.app.shell().step(std::chrono::milliseconds(0));
			REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-envelope-menu", "open"); }));
			f.click(std::string(".sampler-envelope-menu menuitem[sampler-action=\"") + action + "\"]");
			REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-envelope-menu", "open"); }));
		}
	};
}

TEST_CASE("a drag of several selected envelope nodes keeps them selected when the mouse goes up over a node", "[ui]")
{
	// Reference manual p. 726 (#1122): RmlUi sends the Click that ends a drag before its Dragend, and the dragged dot
	// is under the mouse by then; that Click must not shrink the selection to the dragged node.
	EnvelopeRig rig;
	auto& f = rig.f;
	rig.select({2, 3});
	f.app.ui().press(std::nullopt, EnvelopeRig::dot(2), ui::MouseButton::Left);
	f.app.ui().move(std::nullopt, {"", 0, rig.at(0.35, 0.55)});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(std::nullopt, {"", 0, rig.at(0.4, 0.5)});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_THAT(rig.node(2, "time"), WithinAbs(0.4, 0.03));
	f.app.ui().release(std::nullopt, {"", 0, rig.at(0.4, 0.5)}, ui::MouseButton::Left); // over the dragged dot
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(rig.selected() == std::vector<int>{2, 3});
	// A plain click on one of them afterwards selects only it.
	f.app.ui().click(std::nullopt, EnvelopeRig::dot(3), ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return rig.selected() == std::vector<int>{3}; }));
}

TEST_CASE("the sampler panel's envelope editors replace nodes", "[ui]")
{
	// Reference manual pp. 725-727 (#1122): Replace stretches or compresses the copied nodes to the time range of the
	// selection.
	EnvelopeRig rig;
	auto& f = rig.f;
	const auto count = [&] { return f.parameter("Pitch envelope node count"); };

	// Replace with a clipboard longer than the selection: nodes 2 to 4 (0.4 s long) go into 2 and 3 (0.2 s).
	rig.select({2, 3, 4});
	rig.menu(EnvelopeRig::dot(3), "copy");
	rig.select({2, 3});
	rig.menu(EnvelopeRig::dot(2), "replace");
	REQUIRE(f.app.waitUntil([&] { return count() == 6.0 && rig.node(3, "time") < 0.45; }));
	CHECK_THAT(rig.node(2, "time"), WithinAbs(0.3, 0.001));
	CHECK_THAT(rig.node(3, "time"), WithinAbs(0.4, 0.001));
	CHECK_THAT(rig.node(4, "time"), WithinAbs(0.5, 0.001));
	CHECK_THAT(rig.node(4, "level"), WithinAbs(0.2, 0.001));
	CHECK_THAT(rig.node(5, "time"), WithinAbs(0.7, 0.001)); // the node after the selection stays
	CHECK(f.parameter("Pitch envelope sustain node") == 1.0);

	// Replace with a clipboard shorter than the selection: nodes 3 and 4 (0.1 s) go into 2 and 5 (0.4 s).
	rig.select({3, 4});
	rig.menu(EnvelopeRig::dot(3), "copy");
	rig.select({2, 5});
	rig.menu(EnvelopeRig::dot(2), "replace");
	REQUIRE(f.app.waitUntil([&] { return rig.node(2, "level") < 0.5; }));
	CHECK(count() == 6.0);
	CHECK_THAT(rig.node(2, "time"), WithinAbs(0.3, 0.001));
	CHECK_THAT(rig.node(2, "level"), WithinAbs(0.4, 0.001));
	CHECK_THAT(rig.node(5, "time"), WithinAbs(0.7, 0.001));
	CHECK_THAT(rig.node(5, "level"), WithinAbs(0.2, 0.001));
}

TEST_CASE("the sampler panel's envelope editors reverse times", "[ui]")
{
	// Reference manual pp. 725-727 (#1122): Reverse Times refuses when unselected nodes would change places; with the
	// nodes 3 and 4 it swaps their levels.
	EnvelopeRig rig({{0.0, 0.0}, {0.1, 1.0}, {0.3, 0.4}, {0.4, 0.4}, {0.5, 0.2}, {0.7, 0.2}});
	auto& f = rig.f;

	// Reverse Times refuses when node 4, which isn't selected, would change places with node 3.
	rig.select({2, 3, 5});
	rig.menu(EnvelopeRig::dot(2), "reverse");
	CHECK_THAT(rig.node(3, "time"), WithinAbs(0.4, 0.001));
	CHECK_THAT(rig.node(3, "level"), WithinAbs(0.4, 0.001));
	rig.select({3, 4});
	rig.menu(EnvelopeRig::dot(3), "reverse");
	REQUIRE(f.app.waitUntil([&] { return rig.node(3, "level") < 0.3; }));
	CHECK_THAT(rig.node(3, "time"), WithinAbs(0.4, 0.001));
	CHECK_THAT(rig.node(4, "level"), WithinAbs(0.4, 0.001));
	CHECK_THAT(rig.node(4, "time"), WithinAbs(0.5, 0.001));
}

TEST_CASE("the sampler panel's envelope editors duplicate and delete nodes and paste before the sustain node", "[ui]")
{
	// Reference manual pp. 725-727 (#1122): Duplicate puts the nodes after themselves (with Fixed Mode on, the nodes
	// it covers go), Delete with Fixed Mode on leaves the nodes after it where they are, and a paste before the
	// sustain node leaves it on its node.
	EnvelopeRig rig({{0.0, 0.0}, {0.1, 1.0}, {0.3, 0.4}, {0.4, 0.2}, {0.5, 0.4}, {0.7, 0.2}});
	auto& f = rig.f;
	using Nodes = std::vector<int>;
	const auto count = [&] { return f.parameter("Pitch envelope node count"); };

	// Duplicate (with Fixed Mode on, the nodes it covers go): nodes 3 and 4 again, right after themselves.
	rig.select({3, 4});
	f.click("#sampler-envelope-fixed-pitch");
	rig.menu(EnvelopeRig::dot(3), "duplicate");
	REQUIRE(f.app.waitUntil([&] { return count() == 7.0; }));
	CHECK_THAT(rig.node(5, "time"), WithinAbs(0.6, 0.001));
	CHECK_THAT(rig.node(5, "level"), WithinAbs(0.2, 0.001));
	CHECK_THAT(rig.node(6, "time"), WithinAbs(0.7, 0.001));
	CHECK_THAT(rig.node(6, "level"), WithinAbs(0.4, 0.001));
	CHECK(rig.selected() == Nodes{5, 6});

	// Delete with Fixed Mode on: the nodes after node 3 keep their times.
	rig.select({3});
	f.app.ui().key(std::nullopt, "Delete");
	REQUIRE(f.app.waitUntil([&] { return count() == 6.0; }));
	CHECK_THAT(rig.node(3, "time"), WithinAbs(0.5, 0.001));
	CHECK_THAT(rig.node(5, "time"), WithinAbs(0.7, 0.001));

	// A paste before the sustain node (at 0.1 s) moves the sustain along with its node, from 1 to 2.
	rig.select({4});
	rig.menu(EnvelopeRig::dot(4), "copy");
	rig.menu({"", 0, rig.at(0.05, 0.5)}, "paste");
	REQUIRE(f.app.waitUntil([&] { return count() == 7.0; }));
	CHECK_THAT(rig.node(1, "time"), WithinAbs(0.05, 0.03));
	CHECK(f.parameter("Pitch envelope sustain node") == 2.0);
	CHECK_THAT(rig.node(2, "time"), WithinAbs(0.1, 0.001));
}

TEST_CASE("the add track dialog's Input Routing offers the visible MIDI input ports by the names they show as", "[ui]")
{
	// Reference manual pp. 144, 348 (#2182): after Not Connected, as the inspector lists them.
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	backend->addLoopback("Remote");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Fixture f(std::move(backends));
	f.app.call("midi.setPort", {{"id", "Keys"}, {"input", true}, {"showAs", "My keys"}});
	f.app.call("midi.setPort", {{"id", "Remote"}, {"input", true}, {"visible", false}});
	f.app.keys().run("project.addSamplerTrack", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#add-track-dialog").empty(); }));
	std::vector<std::pair<std::string, std::string>> options;
	Rml::Context& context = f.app.main().context();
	for (int i = 0; i < context.GetNumDocuments(); ++i)
		if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
				context.GetDocument(i)->QuerySelector("#track-midi-input")))
			for (int option = 0; option < select->GetNumOptions(); ++option)
				options.emplace_back(select->GetOption(option)->GetAttribute<Rml::String>("value", ""),
					select->GetOption(option)->GetInnerRML());
	CHECK(options ==
		std::vector<std::pair<std::string, std::string>>{{"all", "All MIDI Inputs"}, {"chordPads", "Chord Pads"},
			{"none", "Not Connected"}, {"dummy/in/Keys", "My keys"}});
	f.click("#track-midi-input");
	for (int i = 0; i < 3; ++i)
		f.app.ui().key(std::nullopt, "Down");
	f.click("#track-midi-input");
	REQUIRE(f.elements("#track-midi-input").at(0).value("value", "") == "dummy/in/Keys");
	f.click("#add-track-confirm");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#add-track-dialog").empty(); }));
	const Json project = f.app.call("project.get");
	const Json& added = project.at("tracks").back();
	CHECK(added.at("name") == "Sampler 02");
	for (const Json& each : project.at("channels"))
		if (each.at("id") == added.at("channel"))
			CHECK(each.at("midiInput") == "dummy/in/Keys");
}

TEST_CASE("Read Automation in the sampler panel's toolbar reads all of the track's automation lanes", "[ui]")
{
	Fixture f;
	f.open();
	// Without lanes there is nothing to read.
	const auto disabled = [&] { return f.elements("#sampler-read").at(0).at("attributes").contains("disabled"); };
	CHECK(disabled());
	const auto lanes = [&]
	{
		std::vector<bool> read;
		const Json project = f.app.call("project.get");
		for (const Json& lane : project.at("automation"))
			if (lane.at("track") == f.track)
				read.push_back(lane.at("read").get<bool>());
		return read;
	};
	f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "volume"}}}});
	f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}, {"read", false}});
	REQUIRE(f.app.waitUntil([&] { return !disabled(); }));
	CHECK(f.elements("#sampler-read[checked]").empty()); // not every lane reads

	const size_t steps = f.app.call("history.get").at("steps").size();
	f.click("#sampler-read");
	REQUIRE(f.app.waitUntil([&] { return lanes() == std::vector<bool>{true, true}; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-read[checked]").empty(); }));
	f.click("#sampler-read");
	REQUIRE(f.app.waitUntil([&] { return lanes() == std::vector<bool>{false, false}; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sampler-read[checked]").empty(); }));

	// A lane read elsewhere shows.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-read[checked]").empty(); }));
}

TEST_CASE("Read Automation in the sampler panel shows the engine's state again when the engine refuses it", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	f.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(f.app.engine(), "holder");
	f.open();
	f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "volume"}}}, {"read", false}});
	const uint64_t pan =
		f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}, {"read", false}})
			.at("lane")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-read").at(0).at("attributes").contains("disabled"); }));
	ui::EngineBinding& binding = f.app.appUi().binding();
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("project.get") == 0; }));

	// A lane goes before the click's transaction, which then sets a lane that no longer exists.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	holder.send("automationLane.remove", {{"lane", pan}});
	f.click("#sampler-read");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(binding.waiting("history.transaction") != 0);
	holds.release(1);
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("history.transaction") == 0; }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-message", "error"); }));
	CHECK(f.app.waitUntil([&] { return f.elements("#sampler-read[checked]").empty(); }));
	const Json project = f.app.call("project.get");
	for (const Json& lane : project.at("automation"))
		CHECK(!lane.at("read").get<bool>());
}

TEST_CASE("a change in a value field and a drag of its marker are two undo steps", "[ui]")
{
	Fixture f;
	f.open();
	const size_t steps = f.app.call("history.get").at("steps").size();
	// The session's first value field gesture, then the first marker drag: their numbers mustn't meet.
	f.app.ui().wheel(std::nullopt, of(f.control("Start")), 0.0F, -1.0F);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Start") > 0.0; }));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("history.get").at("steps").size() == steps + 1; }));
	const Json display = f.box("#sampler-display");
	const double y = display.at("y").get<double>() + (display.at("height").get<double>() / 2);
	f.app.ui().drag(std::nullopt, of(".sampler-marker[marker=\"Start\"]"),
		{"", 0,
			ui::Point{static_cast<int>(display.at("x").get<double>() + (display.at("width").get<double>() / 2)),
				static_cast<int>(y)}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Start") - 0.5) < 0.02; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 2);
}

TEST_CASE("the sampler panel shows another track's own value while a turned one's last step is out, and back on it the "
		  "turn's",
	"[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	f.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(f.app.engine(), "holder");
	const Json created = f.app.call("sampler.create", {{"path", f.other.u8string()}});
	const uint64_t other = created.at("track").at("id").get<uint64_t>();
	f.app.call("parameter.set",
		{{"channel", created.at("channel").at("id")},
			{"target", {{"type", "instrument"}, {"parameter", f.id("Coarse")}}}, {"value", 5.0}});
	f.open();
	const std::string coarse = f.control("Coarse");
	const auto shows = [&](double value)
	{ return f.app.waitUntil([&] { return test::controlValue(f.app, std::nullopt, coarse) == value; }); };
	REQUIRE(shows(0.0));
	ui::EngineBinding& binding = f.app.appUi().binding();
	REQUIRE(f.app.waitUntil(
		[&] { return binding.waiting("history.transaction") == 0 && binding.waiting("project.get") == 0; }));

	// A wheel turn whose step waits behind a hold, so the panel's project is older than the turn (#1305). A step the
	// engine took brings its channel.changed, which the panel's project takes before the answer (#1881).
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	f.app.ui().wheel(std::nullopt, of(coarse), 0.0F, -1.0F);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(binding.waiting("history.transaction") != 0);
	CHECK(test::controlValue(f.app, std::nullopt, coarse) == 1.0);

	// The other sampler track shows its own value, and back on the turned one the turn's, not the other track's
	// (#1471).
	f.select(other);
	CHECK(shows(5.0));
	f.select(f.track);
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sampler-file").at(0).value("text", "") == "sine"; }));
	CHECK(test::controlValue(f.app, std::nullopt, coarse) == 1.0);
	REQUIRE(binding.waiting("history.transaction") != 0);

	// The engine's value once it took the turn agrees with it.
	holds.release(1);
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("history.transaction") == 0; }));
	CHECK(f.parameter("Coarse") == 1.0);
	CHECK(shows(1.0));
}

TEST_CASE("the sampler panel shows why a sample didn't load or normalize", "[ui]")
{
	Fixture f;
	f.open();
	CHECK(!f.has("#sampler-message", "error"));
	const std::filesystem::path text = f.folder.path() / "notes.txt";
	std::ofstream(text) << "not audio";
	f.app.ui().drop(std::nullopt, of(".sampler-display"), {text});
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-message", "error"); }));
	const Json message = f.elements("#sampler-message").at(0);
	CHECK(!message.value("text", "").empty());
	CHECK(message.at("attributes").value("title", "") == message.value("text", "")); // the whole text

	// Another track shown takes the message away, as it concerned the track before.
	f.select(f.audio);
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-panel", "empty"); }));
	CHECK(!f.has("#sampler-message", "error"));
	f.select(f.track);
	REQUIRE(f.app.waitUntil([&] { return !f.has("#sampler-panel", "empty"); }));
	CHECK(f.elements("#sampler-message").at(0).value("text", "").empty());
	f.app.ui().drop(std::nullopt, of(".sampler-display"), {text});
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-message", "error"); }));

	// A file that loads clears the message.
	f.app.ui().drop(std::nullopt, of(".sampler-display"), {f.other});
	REQUIRE(f.app.waitUntil([&] { return !f.has("#sampler-message", "error"); }));
	CHECK(f.elements("#sampler-message").at(0).value("text", "").empty());

	// Normalize Sample is refused for a silent sample.
	test::Audio silence;
	silence.samples.assign(4800, 0.0f);
	const std::filesystem::path silent = f.folder.path() / "silent.wav";
	test::writeWav(silent, silence);
	f.app.ui().drop(std::nullopt, of(".sampler-display"), {silent});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sampler-file").at(0).value("text", "") == "silent"; }));
	f.click("#sampler-normalize");
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-message", "error"); }));
	CHECK(f.elements("#sampler-message").at(0).value("text", "").find("silent between its start and end") !=
		std::string::npos);
}

TEST_CASE("Lock Parameter Settings and the normalization level last when the panel is made anew", "[ui]")
{
	Fixture f;
	// What a later version adds to the setting stays in it.
	f.app.call("settings.set", {{"key", "ui.samplerPanel"}, {"value", {{"later", 1}}}});
	f.open();
	const auto setting = [&] { return f.app.call("settings.get", {{"key", "ui.samplerPanel"}}).at("value"); };
	f.click("#sampler-lock");
	REQUIRE(f.app.waitUntil([&] { return setting().value("lockParameters", false); }));
	CHECK(setting().value("later", 0) == 1);
	f.app.ui().wheel(std::nullopt, of("#sampler-level"), 0.0F, 1.0F);
	REQUIRE(f.app.waitUntil([&] { return setting().value("normalizeLevel", 0.0) < 0.0; }));
	const double step = setting().at("normalizeLevel").get<double>();
	// Changes in quick succession, as a drag of the field makes them: the older ones that settings.changed brings back
	// don't set the field back meanwhile (#1180).
	for (int i = 0; i < 20; ++i)
	{
		f.app.ui().wheel(std::nullopt, of("#sampler-level"), 0.0F, 1.0F);
		f.app.shell().step(std::chrono::milliseconds(0));
	}
	REQUIRE(f.app.waitUntil([&] { return std::abs(setting().value("normalizeLevel", 0.0) - (21 * step)) < 1e-6; }));
	const double level = setting().at("normalizeLevel").get<double>();

	// In a window of its own the panel is a new one, with the lock and the level as they were.
	f.app.appUi().docking().setFloating("sampler", true);
	const ui::Window* window = nullptr;
	REQUIRE(f.app.waitUntil(
		[&]
		{
			window = f.app.appUi().docking().windowOf("sampler");
			return window != nullptr &&
				!f.app.ui().dom(window->id(), "#sampler-lock[checked]", 0).at("elements").empty();
		}));
	REQUIRE(f.app.waitUntil([&] { return !f.app.ui().dom(window->id(), "[parameter]", 0).at("elements").empty(); }));
	const Json field = f.app.ui().dom(window->id(), "#sampler-level", 0).at("elements").at(0);
	CHECK_THAT(std::stod(field.at("attributes").at("value").get<std::string>()), WithinAbs(level, 1e-3));
	// Normalize Sample brings the sine's peak, half the full level, to the level.
	f.app.ui().click(window->id(), of("#sampler-normalize"), ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Sample gain") - (6.02 + level)) < 0.1; }));

	// A change from elsewhere right after quick changes of the panel's own, before their answers came: the field
	// shows it, as the setting holds it (#1200).
	for (int i = 0; i < 5; ++i)
	{
		f.app.ui().wheel(window->id(), of("#sampler-level"), 0.0F, 1.0F);
		f.app.shell().step(std::chrono::milliseconds(0));
	}
	f.app.call("settings.set",
		{{"key", "ui.samplerPanel"}, {"value", {{"later", 1}, {"lockParameters", true}, {"normalizeLevel", -1.5}}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = f.app.ui().dom(window->id(), "#sampler-level", 0).at("elements").at(0);
			return std::abs(std::stod(shown.at("attributes").at("value").get<std::string>()) + 1.5) < 1e-3;
		}));
	CHECK(setting().at("normalizeLevel") == -1.5);
}

TEST_CASE("the keyboard's handles drag the root key and the key range", "[ui]")
{
	Fixture f;
	f.open();
	const Json keyboard = f.box("#sampler-keyboard");
	const double x = keyboard.at("x").get<double>();
	const double key = keyboard.at("width").get<double>() / 128.0;
	const auto at = [&](int pitch) { return static_cast<int>(x + ((pitch + 0.5) * key)); };
	const auto centre = [&](const std::string& selector)
	{
		const Json handle = f.box(selector);
		return handle.at("x").get<double>() + (handle.at("width").get<double>() / 2);
	};
	const auto drag = [&](const std::string& handle, int pitch)
	{
		const std::string selector = ".sampler-handle[handle=" + handle + "]";
		const Json box = f.box(selector);
		const int y = static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() / 2));
		f.app.ui().drag(std::nullopt, of(selector), {"", 0, ui::Point{at(pitch), y}});
	};
	CHECK_THAT(centre(".sampler-handle[handle=root]"), WithinAbs(at(60), 2.0));

	// A drag of the root key handle is one undo step.
	const size_t steps = f.app.call("history.get").at("steps").size();
	drag("root", 50);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Root key") == 50.0; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	REQUIRE(f.app.waitUntil([&] { return std::abs(centre(".sampler-handle[handle=root]") - at(50)) < 2.0; }));
	CHECK(f.has(".sampler-key[key=\"50\"]", "root"));

	// The key range's handles, the high one not below the low one.
	drag("low", 40);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Key low") == 40.0; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-key[key=\"39\"]", "outside"); }));
	drag("high", 30);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Key high") == 40.0; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-key[key=\"41\"]", "outside"); }));
	// Nor the low one above the high one.
	f.set("Key high", 50.0);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-key[key=\"50\"]", "outside"); }));
	drag("low", 70);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Key low") == 50.0; }));

	// On the same key the three handles lie side by side, so each can be grabbed (#1180).
	f.set("Root key", 50.0);
	REQUIRE(f.app.waitUntil([&] { return std::abs(centre(".sampler-handle[handle=root]") - at(50)) < 2.0; }));
	const std::vector<std::string> handles = {"root", "low", "high"};
	for (size_t i = 0; i < handles.size(); ++i)
		for (size_t j = i + 1; j < handles.size(); ++j)
		{
			const Json a = f.box(".sampler-handle[handle=" + handles[i] + "]");
			const Json b = f.box(".sampler-handle[handle=" + handles[j] + "]");
			const auto apart = [](const Json& first, const Json& second, const char* position, const char* size)
			{
				return first.at(position).get<double>() + first.at(size).get<double>() <=
					second.at(position).get<double>() + 1.0; // rounded to whole pixels
			};
			INFO(handles[i] << " and " << handles[j]);
			CHECK((apart(a, b, "x", "width") || apart(b, a, "x", "width") || apart(a, b, "y", "height") ||
				apart(b, a, "y", "height")));
		}
	drag("high", 60);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Key high") == 60.0; }));
	CHECK(f.parameter("Key low") == 50.0);
}

TEST_CASE("on a narrow keyboard the handles lie apart too", "[ui]")
{
	Fixture f;
	f.open();
	// In a narrow window of its own, as in a narrow zone, a key is narrower than 4dp.
	f.app.appUi().docking().setFloating("sampler", true);
	const ui::Window* window = nullptr;
	REQUIRE(f.app.waitUntil(
		[&]
		{
			window = f.app.appUi().docking().windowOf("sampler");
			return window != nullptr && !f.app.ui().dom(window->id(), "[parameter]", 0).at("elements").empty();
		}));
	f.app.shell().setBounds(window->id(), {100, 100, 320, 600});
	const auto box = [&](const std::string& selector)
	{ return f.app.ui().dom(window->id(), selector, 0).at("elements").at(0).at("box"); };
	REQUIRE(f.app.waitUntil([&] { return box("#sampler-keyboard").at("width").get<double>() < 4.0 * 128; }));

	// The three handles on one key, and the range's on keys side by side: none over another (#1200).
	for (const auto& range : {std::pair{50.0, 50.0}, std::pair{50.0, 51.0}})
	{
		const double low = range.first;
		const double high = range.second;
		f.set("Key high", high);
		f.set("Key low", low);
		f.set("Root key", low);
		const auto on = [&](const std::string& handle, double key)
		{
			const Json keyboard = box("#sampler-keyboard");
			const double x = keyboard.at("x").get<double>() + (key * keyboard.at("width").get<double>() / 128.0);
			return std::abs(box(".sampler-handle[handle=" + handle + "]").at("x").get<double>() - x) < 1.0;
		};
		REQUIRE(f.app.waitUntil([&] { return on("root", low) && on("low", low) && on("high", high); }));
		const std::vector<std::string> handles = {"root", "low", "high"};
		for (size_t i = 0; i < handles.size(); ++i)
			for (size_t j = i + 1; j < handles.size(); ++j)
			{
				const Json a = box(".sampler-handle[handle=" + handles[i] + "]");
				const Json b = box(".sampler-handle[handle=" + handles[j] + "]");
				const auto apart = [](const Json& first, const Json& second, const char* position, const char* size)
				{
					return first.at(position).get<double>() + first.at(size).get<double>() <=
						second.at(position).get<double>() + 1.0; // rounded to whole pixels
				};
				INFO(handles[i] << " and " << handles[j] << " on " << low << " and " << high);
				CHECK((apart(a, b, "x", "width") || apart(b, a, "x", "width") || apart(a, b, "y", "height") ||
					apart(b, a, "y", "height")));
			}
	}
}

TEST_CASE("a drag of a handle or a marker ends when the button goes up outside the window", "[ui]")
{
	Fixture f;
	f.open();
	const Json keyboard = f.box("#sampler-keyboard");
	const double x = keyboard.at("x").get<double>();
	const double key = keyboard.at("width").get<double>() / 128.0;
	const auto at = [&](int pitch) { return static_cast<int>(x + ((pitch + 0.5) * key)); };
	const auto handleY = [&]
	{
		const Json box = f.box(".sampler-handle[handle=low]");
		return static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() / 2));
	};
	f.app.ui().drag(std::nullopt, of(".sampler-handle[handle=low]"), {"", 0, ui::Point{at(40), handleY()}});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Key low") == 40.0; }));

	// Dragged past the window's left edge, where the button goes up: the lowest key.
	f.app.ui().drag(std::nullopt, of(".sampler-handle[handle=low]"), {"", 0, ui::Point{-40, handleY()}});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Key low") == 0.0; }));
	// The mouse back over the keyboard with no button held moves the handle no more.
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{at(60), handleY()}});
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{at(70), handleY()}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.parameter("Key low") == 0.0);
	CHECK(!f.has(".sampler-handle[handle=low]", "dragged"));

	// The same for the display's markers: Start dragged past the left edge, then the mouse over the display.
	const Json display = f.box("#sampler-display");
	const int y = static_cast<int>(display.at("y").get<double>() + (display.at("height").get<double>() / 2));
	const auto across = [&](double share)
	{ return static_cast<int>(display.at("x").get<double>() + (display.at("width").get<double>() * share)); };
	f.app.ui().drag(std::nullopt, of(".sampler-marker[marker=\"Start\"]"), {"", 0, ui::Point{across(0.3), y}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Start") - 0.3) < 0.02; }));
	f.app.ui().drag(std::nullopt, of(".sampler-marker[marker=\"Start\"]"), {"", 0, ui::Point{-40, y}});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Start") == 0.0; }));
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{across(0.5), y}});
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{across(0.6), y}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.parameter("Start") == 0.0);
	CHECK(!f.has(".sampler-marker[marker=\"Start\"]", "dragged"));
}

TEST_CASE("a drag of a handle ends when its window loses the focus", "[ui]")
{
	Fixture f;
	f.open();
	const Json keyboard = f.box("#sampler-keyboard");
	const double x = keyboard.at("x").get<double>();
	const double key = keyboard.at("width").get<double>() / 128.0;
	const auto at = [&](int pitch) { return static_cast<float>(x + ((pitch + 0.5) * key)); };
	const Json box = f.box(".sampler-handle[handle=low]");
	const auto y = static_cast<float>(box.at("y").get<double>() + (box.at("height").get<double>() / 2));
	// Through SDL's own events, as the OS sends them: the button down on the low key's handle, a drag to key 40.
	const auto push = [&](SDL_EventType type, float to)
	{
		SDL_Event event{};
		event.type = type;
		if (type == SDL_EVENT_MOUSE_MOTION)
		{
			event.motion.windowID = f.app.main().id();
			event.motion.x = to;
			event.motion.y = y;
			event.motion.state = SDL_BUTTON_LMASK;
		}
		else if (type == SDL_EVENT_WINDOW_FOCUS_LOST)
		{
			event.window.windowID = f.app.main().id();
		}
		else
		{
			event.button.windowID = f.app.main().id();
			event.button.button = SDL_BUTTON_LEFT;
			event.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
			event.button.clicks = 1;
			event.button.x = to;
			event.button.y = y;
		}
		REQUIRE(SDL_PushEvent(&event));
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	push(SDL_EVENT_MOUSE_MOTION, at(0));
	push(SDL_EVENT_MOUSE_BUTTON_DOWN, at(0));
	for (int pitch = 5; pitch <= 40; pitch += 5)
		push(SDL_EVENT_MOUSE_MOTION, at(pitch));
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Key low") == 40.0; }));
	REQUIRE(f.has(".sampler-handle[handle=low]", "dragged"));

	// The focus goes, e.g. to Alt+Tab, and the button goes up elsewhere: the drag ends (#1191).
	push(SDL_EVENT_WINDOW_FOCUS_LOST, at(40));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-handle[handle=low]", "dragged"); }));
	push(SDL_EVENT_MOUSE_MOTION, at(60));
	push(SDL_EVENT_MOUSE_MOTION, at(70));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.parameter("Key low") == 40.0);
}

TEST_CASE("Import Audio File loads the file chosen, with the lock, and shows why one didn't load", "[ui]")
{
	Fixture f;
	f.open();
	const auto answer = [&](const std::filesystem::path& file)
	{
		f.click("#sampler-import");
		REQUIRE(f.app.waitUntil([&] { return f.app.shell().fileDialogs().size() == 1; }));
		CHECK(f.app.shell().answerFileDialog(f.app.shell().fileDialogs().begin()->first, {file}));
	};
	f.click("#sampler-lock");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-lock[checked]").empty(); }));
	f.set("Cutoff", 1000.0);

	// A file that isn't audio: the panel says why, and the sample stays.
	const uint64_t before = f.samplerChannel().at("sample").get<uint64_t>();
	const std::filesystem::path text = f.folder.path() / "notes.txt";
	std::ofstream(text) << "not audio";
	answer(text);
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-message", "error"); }));
	CHECK(!f.elements("#sampler-message").at(0).value("text", "").empty());
	CHECK(f.samplerChannel().at("sample") == before);

	// An audio file loads, keeping the settings as the lock asks, and the message goes.
	answer(f.other);
	REQUIRE(f.app.waitUntil([&] { return f.samplerChannel().at("sample") != before; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sampler-file").at(0).value("text", "") == "other"; }));
	CHECK(f.parameter("Cutoff") == 1000.0);
	REQUIRE(f.app.waitUntil([&] { return !f.has("#sampler-message", "error"); }));
	CHECK(f.elements("#sampler-message").at(0).value("text", "").empty());

	// Closed while the dialog is open, the panel can't show why: the file loads all the same, with the lock.
	f.set("Cutoff", 2000.0);
	f.click("#sampler-import");
	REQUIRE(f.app.waitUntil([&] { return f.app.shell().fileDialogs().size() == 1; }));
	f.app.appUi().docking().setTabHidden("sampler", true);
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sampler-panel").empty(); }));
	const uint64_t loaded = f.samplerChannel().at("sample").get<uint64_t>();
	CHECK(f.app.shell().answerFileDialog(f.app.shell().fileDialogs().begin()->first, {f.file}));
	REQUIRE(f.app.waitUntil([&] { return f.samplerChannel().at("sample") != loaded; }));
	CHECK(f.parameter("Cutoff") == 2000.0);
}

TEST_CASE("key commands zoom the display while the panel has the keyboard focus", "[ui]")
{
	// Reference manual p. 717 (#1122): the zoom's key commands, those of the project window's zoom.
	Fixture f;
	f.open();
	const ui::EventDisplay& display = *f.display;
	const double projectScale = display.view().scale;
	const auto attribute = [&](const std::string& selector, const char* name)
	{ return f.elements(selector).at(0).at("attributes").value(name, std::string()); };
	REQUIRE(f.app.waitUntil([&] { return !attribute(".sampler-ruler", "scale").empty(); }));
	const double full = std::stod(attribute(".sampler-ruler", "scale"));
	const auto scale = [&] { return std::stod(attribute(".sampler-ruler", "scale")); };
	const auto gain = [&] { return std::stod(attribute(".sampler-wave", "gain")); };
	const auto press = [&](const char* keys)
	{
		f.app.ui().key(std::nullopt, keys);
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// A press in the display gives the panel the focus: Zoom In halves what it shows, around its middle.
	f.click("#sampler-display");
	press("H");
	REQUIRE(f.app.waitUntil([&] { return std::abs(scale() - (full / 2)) < full * 1e-6; }));
	CHECK(std::stod(attribute(".sampler-ruler", "start")) > 0.0);
	press("H");
	REQUIRE(f.app.waitUntil([&] { return std::abs(scale() - (full / 4)) < full * 1e-6; }));
	press("G");
	REQUIRE(f.app.waitUntil([&] { return std::abs(scale() - (full / 2)) < full * 1e-6; }));
	// Zoom Full shows the whole sample, and Zoom Out stops there.
	press("Shift+F");
	REQUIRE(f.app.waitUntil([&] { return std::abs(scale() - full) < full * 1e-6; }));
	CHECK(std::stod(attribute(".sampler-ruler", "start")) == 0.0);
	press("G");
	CHECK(std::abs(scale() - full) < full * 1e-6);

	// Vertically they raise and lower the waveform, from 1 up to 64 times.
	press("Shift+H");
	REQUIRE(f.app.waitUntil([&] { return gain() == 2.0; }));
	press("Shift+G");
	REQUIRE(f.app.waitUntil([&] { return gain() == 1.0; }));
	press("Shift+G");
	CHECK(gain() == 1.0);

	// The project window's zoom stays as it was.
	CHECK(display.view().scale == projectScale);
}

TEST_CASE("an audio event dragged from the event display onto the panel loads into the sampler", "[ui]")
{
	// Reference manual p. 710 (#1122): the event's section, as Create Sampler Track takes it, with the lock's
	// settings; the event stays where it was.
	Fixture f;
	f.app.setDpRatio(1.0F);
	const Json media = f.app.call("media.add", {{"path", f.other.u8string()}}).at("media");
	const Json clip = f.app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const uint64_t event =
		f.app
			.call("audioEvent.add",
				{{"track", f.audio}, {"clip", clip}, {"position", 0}, {"offset", 6000}, {"length", 12000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	f.open();
	f.set("Cutoff", 1000.0);
	f.click("#sampler-lock");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-lock[checked]").empty(); }));
	ui::EventDisplay& display = *f.display;
	REQUIRE(f.app.waitUntil([&] { return display.project().at("audioEvents").size() == 1; }));
	const Json area = f.box(".event-area");
	const ui::TimelineView& shown = display.view();
	const double seconds = 12000.0 / 48000.0 / 2;
	const ui::Point from{
		static_cast<int>(std::lround(area.at("x").get<double>() + ((seconds - shown.start) / shown.scale))),
		static_cast<int>(std::lround(area.at("y").get<double>() + display.laneTops().at(0) + 10.0))};
	const Json target = f.box("#sampler-display");
	const ui::Point to{static_cast<int>(target.at("x").get<double>() + (target.at("width").get<double>() / 2)),
		static_cast<int>(target.at("y").get<double>() + (target.at("height").get<double>() / 2))};
	f.app.ui().drag(std::nullopt, {"", 0, from}, {"", 0, to});
	REQUIRE(f.app.waitUntil([&] { return f.samplerChannel().at("sample") == clip; }));
	CHECK_THAT(f.parameter("Start"), WithinAbs(0.25, 1e-9));
	CHECK_THAT(f.parameter("End"), WithinAbs(0.75, 1e-9));
	CHECK(f.parameter("Cutoff") == 1000.0);
	const Json events = f.app.call("project.get").at("audioEvents");
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("id") == event);
	CHECK(events[0].at("track") == f.audio);
	CHECK(events[0].at("position") == 0);
}

TEST_CASE("an audio event dragged from the event display onto the panel in a window of its own loads into the sampler",
	"[ui]")
{
	// Reference manual p. 710 (#1122): the event's section loads across the windows, keeping the lock's settings.
	Fixture f;
	f.app.setDpRatio(1.0F);
	const Json media = f.app.call("media.add", {{"path", f.other.u8string()}}).at("media");
	const Json clip = f.app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const uint64_t event =
		f.app
			.call("audioEvent.add",
				{{"track", f.audio}, {"clip", clip}, {"position", 0}, {"offset", 6000}, {"length", 12000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	f.open();
	f.set("Cutoff", 1000.0);
	f.click("#sampler-lock");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sampler-lock[checked]").empty(); }));
	const ui::Window* panel = f.floatPanel();
	const ui::WindowId project = f.app.main().id();
	ui::EventDisplay& display = *f.display;
	REQUIRE(f.app.waitUntil([&] { return display.project().at("audioEvents").size() == 1; }));
	const Json area = f.box(".event-area");
	const ui::TimelineView& shown = display.view();
	const double seconds = 12000.0 / 48000.0 / 2;
	const ui::Point from{
		static_cast<int>(std::lround(area.at("x").get<double>() + ((seconds - shown.start) / shown.scale))),
		static_cast<int>(std::lround(area.at("y").get<double>() + display.laneTops().at(0) + 10.0))};
	const Json target = f.box(panel->id(), "#sampler-display");
	const ui::Point at{
		static_cast<int>(std::lround(target.at("x").get<double>() + (target.at("width").get<double>() / 2))),
		static_cast<int>(std::lround(target.at("y").get<double>() + (target.at("height").get<double>() / 2)))};
	const ui::Point to =
		pixelsIn(f.app.shell(), panel->id(), panel->pixelSize(), at, project, f.app.main().pixelSize());
	if (GENERATE(false, true))
		f.app.dragAcross(project, {"", 0, from}, panel->id(), at); // native Wayland
	else
		f.app.ui().drag(project, {"", 0, from}, {"", 0, to});
	REQUIRE(f.app.waitUntil([&] { return f.samplerChannel().at("sample") == clip; }));
	CHECK_THAT(f.parameter("Start"), WithinAbs(0.25, 1e-9));
	CHECK_THAT(f.parameter("End"), WithinAbs(0.75, 1e-9));
	CHECK(f.parameter("Cutoff") == 1000.0);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json file = f.app.ui().dom(panel->id(), "#sampler-file", 0).at("elements");
			return !file.empty() && file[0].value("text", "") == "other";
		}));
	const Json events = f.app.call("project.get").at("audioEvents");
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("id") == event);
	CHECK(events[0].at("track") == f.audio);
	CHECK(events[0].at("position") == 0);
}

TEST_CASE("Drag MIDI Phrase to Project makes a part of the slices where it is dropped", "[ui]")
{
	// Reference manual pp. 720, 735-736 (#1122): the button is there in Slice playback mode; dropped on a track's lane,
	// sampler.slicePhrase makes the part there.
	Fixture f;
	f.app.setDpRatio(1.0F);
	f.open();
	REQUIRE(!f.elements("#sampler-phrase[disabled]").empty());
	f.set("Playback mode", 1.0);
	f.set("Slices", 4.0);
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sampler-phrase[disabled]").empty(); }));
	const ui::EventDisplay& display = *f.display;
	const auto lane = std::find(display.laneTracks().begin(), display.laneTracks().end(), f.track);
	REQUIRE(lane != display.laneTracks().end());
	const auto index = static_cast<size_t>(lane - display.laneTracks().begin());
	const Json area = f.box(".event-area");
	const ui::TimelineView& shown = display.view();
	const Json button = f.box("#sampler-phrase");
	const ui::Point from{static_cast<int>(button.at("x").get<double>() + (button.at("width").get<double>() / 2)),
		static_cast<int>(button.at("y").get<double>() + (button.at("height").get<double>() / 2))};
	const ui::Point to{static_cast<int>(std::lround(area.at("x").get<double>() + ((1.0 - shown.start) / shown.scale))),
		static_cast<int>(std::lround(area.at("y").get<double>() + display.laneTops().at(index) + 10.0))};
	f.app.ui().drag(std::nullopt, {"", 0, from}, {"", 0, to});
	Json parts;
	REQUIRE(f.app.waitUntil(
		[&]
		{
			parts = f.app.call("project.get").at("midiParts");
			return parts.size() == 1;
		}));
	CHECK(parts[0].at("track") == f.track);
	CHECK(parts[0].at("notes").size() == 4);
	// 1 s is two quarter notes at 120 BPM; the drop lies within a pixel of it.
	const double quarters = 2.0 * shown.scale;
	CHECK_THAT(parts[0].at("position").get<double>() / 1720320.0, WithinAbs(2.0, quarters));
}

TEST_CASE("Drag MIDI Phrase to Project drops from the panel in a window of its own on a track's lane", "[ui]")
{
	// Reference manual pp. 720, 735-736 (#1122): the phrase drag reaches the project window across the windows.
	Fixture f;
	f.app.setDpRatio(1.0F);
	f.open();
	f.set("Playback mode", 1.0);
	f.set("Slices", 4.0);
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Playback mode") == 1.0 && f.parameter("Slices") == 4.0; }));
	const ui::Window* panel = f.floatPanel();
	const ui::WindowId project = f.app.main().id();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json disabled = f.app.ui().dom(panel->id(), "#sampler-phrase[disabled]", 0).at("elements");
			return disabled.empty() && !f.app.ui().dom(panel->id(), "#sampler-phrase", 0).at("elements").empty();
		}));
	const ui::EventDisplay& display = *f.display;
	const auto lane = std::find(display.laneTracks().begin(), display.laneTracks().end(), f.track);
	REQUIRE(lane != display.laneTracks().end());
	const auto index = static_cast<size_t>(lane - display.laneTracks().begin());
	const Json area = f.box(".event-area");
	const ui::TimelineView& shown = display.view();
	const ui::Point inProject{
		static_cast<int>(std::lround(area.at("x").get<double>() + ((1.0 - shown.start) / shown.scale))),
		static_cast<int>(std::lround(area.at("y").get<double>() + display.laneTops().at(index) + 10.0))};
	const ui::Point to =
		pixelsIn(f.app.shell(), project, f.app.main().pixelSize(), inProject, panel->id(), panel->pixelSize());
	const Json button = f.box(panel->id(), "#sampler-phrase");
	const ui::Point from{
		static_cast<int>(std::lround(button.at("x").get<double>() + (button.at("width").get<double>() / 2))),
		static_cast<int>(std::lround(button.at("y").get<double>() + (button.at("height").get<double>() / 2)))};
	if (GENERATE(false, true))
		f.app.dragAcross(panel->id(), {"", 0, from}, project, inProject); // native Wayland
	else
		f.app.ui().drag(panel->id(), {"", 0, from}, {"", 0, to});
	Json parts;
	REQUIRE(f.app.waitUntil(
		[&]
		{
			parts = f.app.call("project.get").at("midiParts");
			return parts.size() == 1;
		}));
	CHECK(parts[0].at("track") == f.track);
	CHECK(parts[0].at("notes").size() == 4);
	// 1 s is two quarter notes at 120 BPM; the drop lies within a pixel of it.
	const double quarters = 2.0 * shown.scale;
	CHECK_THAT(parts[0].at("position").get<double>() / 1720320.0, WithinAbs(2.0, quarters));
}

TEST_CASE("manual slicing adds, moves and removes slice markers in the display", "[ui]")
{
	// Reference manual p. 720 (#1122): Alt-click adds or removes a slice marker, and dragging one moves it, each in
	// one undo step; the panel's Slice mode says when the markers are the slices.
	Fixture f;
	f.app.setDpRatio(1.0F);
	f.set("Playback mode", 1.0);
	f.set("Slice mode", 2.0); // Manual
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Playback mode") == 1.0 && f.parameter("Slice mode") == 2.0; }));
	f.open();
	// The controls show what the sampler plays before the display is clicked.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json controls = f.elements(f.control("Slice mode"));
			return !controls.empty() && controls[0].at("value") == "2";
		}));
	const Json display = f.box("#sampler-display");
	const double x = display.at("x").get<double>();
	const double width = display.at("width").get<double>();
	const double y = display.at("y").get<double>() + (display.at("height").get<double>() / 2);
	CHECK(f.has(".sampler-slice[slice=\"0\"]", "off"));

	// An Alt-click at a quarter adds a marker there, and it shows on the waveform.
	f.app.ui().click(std::nullopt, {"", 0, ui::Point{static_cast<int>(x + (width * 0.25)), static_cast<int>(y)}},
		ui::MouseButton::Left, 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.parameter("Slice marker 1") - 0.25) < 0.02; }));
	CHECK(f.parameter("Slice marker count") == 1.0);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".sampler-slice[slice=\"0\"]", "off"); }));
	const Json marker = f.box(".sampler-slice[slice=\"0\"]");
	CHECK_THAT(
		marker.at("x").get<double>() + (marker.at("width").get<double>() / 2), WithinAbs(x + (width * 0.25), 3.0));

	// A drag moves it, in one undo step.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.app.ui().drag(std::nullopt, of(".sampler-slice[slice=\"0\"]"),
		{"", 0, ui::Point{static_cast<int>(x + (width * 0.75)), static_cast<int>(y)}});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Slice marker 1") > 0.6; }));
	CHECK_THAT(f.parameter("Slice marker 1"), WithinAbs(0.75, 0.03));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json moved = f.box(".sampler-slice[slice=\"0\"]");
			return std::abs(moved.at("x").get<double>() + (moved.at("width").get<double>() / 2) -
					   (x + (width * 0.75))) < 3.0;
		}));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);

	// An Alt-click on the marker takes it away again.
	f.app.ui().click(std::nullopt, of(".sampler-slice[slice=\"0\"]"), ui::MouseButton::Left, 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Slice marker count") == 0.0; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-slice[slice=\"0\"]", "off"); }));

	// The grid's controls set the sample's tempo and note value; the markers stay out of sight in Grid mode.
	f.set("Slice mode", 1.0); // Grid
	f.set("Sample tempo", 90.0);
	f.set("Grid", 7.0); // 1/8
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Sample tempo") == 90.0; }));
	CHECK(f.parameter("Grid") == 7.0);
	f.app.call("sampler.slices", {{"track", f.track}, {"markers", {0.5}}});
	REQUIRE(f.app.waitUntil([&] { return f.parameter("Slice marker count") == 1.0; }));
	CHECK(f.has(".sampler-slice[slice=\"0\"]", "off"));
}

TEST_CASE("the sampler panel and its envelope menu have no untranslated text in pseudo mode", "[ui]")
{
	Fixture f(true);
	const auto audit = [&](const std::string& selector)
	{
		const Json found = f.app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(found.at(0).at("visible") == true);
		CHECK(test::translatedTree(found.at(0)));
	};
	f.open();
	audit("#sampler-panel");
	f.select(f.audio);
	REQUIRE(f.app.waitUntil([&] { return f.has("#sampler-panel", "empty"); }));
	audit("#sampler-panel");
	f.select(f.track);
	REQUIRE(f.app.waitUntil([&] { return !f.has("#sampler-panel", "empty"); }));
	f.click("#sampler-envelope-toggle-pitch");
	REQUIRE(f.app.waitUntil([&] { return !f.has("#sampler-envelope-pitch", "off"); }));
	audit("#sampler-envelope-pitch");
	f.app.ui().click(std::nullopt, of("#sampler-envelope-plot-pitch"), ui::MouseButton::Right, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".sampler-envelope-menu", "open"); }));
	audit(".sampler-envelope-menu");
	f.app.ui().key(std::nullopt, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
}
