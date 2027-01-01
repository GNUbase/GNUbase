// SPDX-License-Identifier: GPL-3.0-or-later
// The tempo track editor's zoom, auto-scroll, visible tempo limits, dialogs and tempo recording, and the tempo event
// editor's smart controls (#3374, docs/features/tempo-track.md), in the app's UI.
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/tempotrack.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;
using std::chrono::milliseconds;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter; // half a second at the default 120 BPM

	// The tempo track editor on a 20 s project in tempo track mode with snap off.
	struct Fixture
	{
		explicit Fixture(const std::vector<std::pair<int64_t, double>>& events = {})
		{
			app.appUi().showProject();
			app.call("project.set", {{"tempoTrackActive", true}, {"length", 20.0}});
			app.call("snap.set", {{"on", false}});
			for (const auto& [quarter, bpm] : events)
				app.call("tempo.add", {{"position", quarter * g_quarter}, {"bpm", bpm}, {"ramp", false}});
			REQUIRE(app.appUi().toggleTempoEditor() != nullptr);
			window = app.appUi().tempoWindow();
			wait(
				[&]
				{
					return editor().curve()->tempo().length == 20.0 && editor().curve()->tempo().active &&
						editor().shown() == std::pair{0.0, 20.0} &&
						editor().curve()->tempo().tempoTrack.points().size() == events.size() + 1;
				});
		}

		ui::TempoEditor& editor()
		{
			ui::TempoEditor* found = app.appUi().tempoEditor();
			REQUIRE(found != nullptr);
			return *found;
		}

		void wait(const std::function<bool()>& done)
		{
			REQUIRE(app.waitUntil(done));
			app.shell().step(milliseconds(0));
		}

		Rml::Element& element(const std::string& selector)
		{
			ui::Window* found = app.shell().find(window);
			REQUIRE(found != nullptr);
			Rml::Element* element = found->context().GetDocument(0)->QuerySelector(selector);
			INFO(selector);
			REQUIRE(element != nullptr);
			return *element;
		}

		static ui::Target at(double x, double y)
		{
			return {"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
		}

		// A point in the curve's area, by fractions of its size.
		ui::Target inArea(double x, double y)
		{
			Rml::Element& area = element("#tempo-curve-area");
			return at(area.GetAbsoluteLeft() + (x * area.GetClientWidth()),
				area.GetAbsoluteTop() + (y * area.GetClientHeight()));
		}

		void click(const std::string& selector)
		{
			app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(milliseconds(0));
		}

		void type(const std::string& selector, const std::string& text)
		{
			click(selector);
			app.ui().key(window, "Mod+A");
			if (text.empty())
				app.ui().key(window, "Backspace");
			else
				app.ui().text(window, text);
			app.ui().key(window, "Enter");
		}

		Json tempoTrack() { return app.call("project.get").at("tempoTrack"); }

		test::UiApp app{{1000, 600}};
		ui::WindowId window = 0;
	};

	// The tempos and the positions in quarters of the second to the last event.
	std::vector<double> bpms(const Json& tempoTrack)
	{
		std::vector<double> found;
		for (size_t i = 1; i < tempoTrack.size(); ++i)
			found.push_back(tempoTrack[i].at("bpm").get<double>());
		return found;
	}
	std::vector<double> quarters(const Json& tempoTrack)
	{
		std::vector<double> found;
		for (size_t i = 1; i < tempoTrack.size(); ++i)
			found.push_back(tempoTrack[i].at("position").get<double>() / static_cast<double>(g_quarter));
		return found;
	}

	void checkNear(const std::vector<double>& found, const std::vector<double>& expected, double margin)
	{
		REQUIRE(found.size() == expected.size());
		for (size_t i = 0; i < found.size(); ++i)
		{
			INFO("event " << i + 1);
			CHECK(found[i] == Approx(expected[i]).margin(margin));
		}
	}
}

TEST_CASE("the visible tempo limits set the tempos a curve shows, and one without follows the events", "[unit]")
{
	ui::ProjectTempo tempo;
	tempo.active = true;
	tempo.tempoTrack = time::TempoMap({{0, 100.0, false}, {g_quarter, 143.0, false}});
	CHECK(ui::visibleTempo(tempo) == std::pair{80.0, 170.0});
	tempo.lowerLimit = 95.5;
	CHECK(ui::visibleTempo(tempo) == std::pair{95.5, 170.0});
	tempo.upperLimit = 120.0;
	CHECK(ui::visibleTempo(tempo) == std::pair{95.5, 120.0});
	tempo.lowerLimit.reset();
	CHECK(ui::visibleTempo(tempo) == std::pair{80.0, 120.0});
	// A limit beyond the events still leaves a range.
	tempo.upperLimit = 60.0;
	CHECK(ui::visibleTempo(tempo) == std::pair{20.0, 60.0});
	tempo.upperLimit.reset();
	tempo.lowerLimit = 300.0;
	CHECK(ui::visibleTempo(tempo) == std::pair{300.0, 340.0});
}

TEST_CASE("the tempo event editor's smart controls change the selected tempo events", "[ui]")
{
	Fixture f({{4, 100.0}, {8, 110.0}, {16, 140.0}, {24, 90.0}});
	f.app.call("tempo.setLimits", {{"lower", 50}, {"upper", 170}}); // the absolute center is 110 BPM
	f.wait([&f] { return f.editor().curve()->tempo().upperLimit == 170.0; });
	const Json before = f.tempoTrack();
	const double perPixel = 120.0 / f.element("#tempo-curve-area").GetClientHeight(); // BPM

	// One event has no editor, several have one around them.
	f.editor().curve()->setSelection({4 * g_quarter});
	f.app.shell().step(milliseconds(0));
	CHECK(!f.element(".controller-event-editor").IsClassSet("open"));

	struct Case
	{
		const char* handle;
		std::vector<std::string> modifiers;
		int dx;
		int dy;
		std::vector<double> bpm; // the change of each per BPM that the mouse goes up
	};
	const std::vector<Case> vertical = {
		{"moveVertically", {}, 0, -30, {1.0, 1.0, 1.0}},
		{"scaleVertically", {}, 0, -30, {0.0, 0.25, 1.0}},
		{"tiltLeft", {}, 0, 30, {1.0, 2.0 / 3.0, 0.0}},
		{"tiltRight", {}, 0, -30, {0.0, 1.0 / 3.0, 1.0}},
		{"scaleCenter", {}, 0, -30, {-0.25, 0.0, 0.75}},      // around 110 BPM, the middle of what shows
		{"scaleCenter", {"alt"}, 0, -30, {-0.5, -0.25, 0.5}}, // around 120 BPM, the events' own
	};
	const auto drag = [&f](const Case& test)
	{
		f.editor().curve()->setSelection({4 * g_quarter, 8 * g_quarter, 16 * g_quarter});
		f.app.shell().step(milliseconds(0));
		REQUIRE(f.element(".controller-event-editor").IsClassSet("open"));
		Rml::Element& handle = f.element(std::string(".smart-handle[smart=") + test.handle + "]");
		// The upper border away from its corners and its middle.
		const double x = handle.GetAbsoluteLeft() +
			(handle.GetOffsetWidth() * (std::string(test.handle) == "moveVertically" ? 0.25 : 0.5));
		const double y = handle.GetAbsoluteTop() + (handle.GetOffsetHeight() / 2.0);
		f.app.ui().drag(f.window, Fixture::at(x, y), Fixture::at(x + test.dx, y + test.dy), test.modifiers);
	};
	for (const Case& test : vertical)
	{
		INFO(test.handle << (test.modifiers.empty() ? "" : " with Alt"));
		drag(test);
		f.wait([&f, &before] { return f.tempoTrack() != before; });
		const Json after = f.tempoTrack();
		const double up = -test.dy * perPixel;
		checkNear(bpms(after),
			{100.0 + (up * test.bpm[0]), 110.0 + (up * test.bpm[1]), 140.0 + (up * test.bpm[2]), 90.0}, 0.01);
		CHECK(quarters(after) == std::vector<double>{4.0, 8.0, 16.0, 24.0});
		CHECK(after[0] == before[0]);
		f.app.call("history.undo"); // one step
		REQUIRE(f.tempoTrack() == before);
		f.wait([&f] { return f.editor().curve()->tempo().tempoTrack.points().at(1).bpm == 100.0; });
	}

	// In time: the events keep their proportions in beats, and their tempos.
	const auto inTime = [&](const char* handle, const std::vector<std::string>& modifiers, int dx)
	{
		INFO(handle);
		drag({handle, modifiers, dx, 0, {}});
		f.wait([&f, &before] { return f.tempoTrack() != before; });
		const Json after = f.tempoTrack();
		CHECK(bpms(after) == std::vector<double>{100.0, 110.0, 140.0, 90.0});
		f.app.call("history.undo");
		REQUIRE(f.tempoTrack() == before);
		f.wait(
			[&f, &before]
			{
				const std::vector<time::TempoPoint>& points = f.editor().curve()->tempo().tempoTrack.points();
				for (size_t i = 0; i < points.size(); ++i)
					if (points[i].position != before[i].at("position").get<int64_t>())
						return false;
				return true;
			});
		return quarters(after);
	};
	const std::vector<double> stretched = inTime("stretch", {}, 60);
	CHECK(stretched[0] == 4.0);
	CHECK(stretched[2] > 17.0);
	CHECK((stretched[1] - 4.0) / (stretched[2] - 4.0) == Approx(4.0 / 12.0).margin(0.001));
	CHECK(stretched[3] == 24.0);
	const std::vector<double> left = inTime("tiltLeft", {"alt"}, 40);
	CHECK(left[0] > 4.5); // the left half goes toward the middle at quarter 10
	CHECK((10.0 - left[1]) / (10.0 - left[0]) == Approx(2.0 / 6.0).margin(0.001));
	CHECK(left[2] == 16.0);
	const std::vector<double> right = inTime("tiltRight", {"alt"}, -40);
	CHECK(right[0] == 4.0);
	CHECK(right[1] == 8.0);
	CHECK(right[2] < 15.5);

	// Compressed all the way, the events still have positions of their own.
	const std::vector<double> level = inTime("stretch", {}, -228);
	CHECK(level[0] == 4.0);
	CHECK(level[1] > level[0]);
	CHECK(level[2] > level[1]);
}

TEST_CASE("a drag on the tempo curve shows where the events go, and a refused one puts them back", "[ui]")
{
	Fixture f({{8, 100.0}});
	const auto left = [&f] { return f.element(".tempo-point:nth-child(2)").GetAbsoluteLeft(); };
	const float before = left();
	Rml::Element& point = f.element(".tempo-point:nth-child(2)");
	const double x = point.GetAbsoluteLeft() + (point.GetOffsetWidth() / 2.0);
	const double y = point.GetAbsoluteTop() + (point.GetOffsetHeight() / 2.0);
	const ui::Target from = Fixture::at(x, y);
	const ui::Target to = Fixture::at(x + 80.0, y);
	const auto track = f.app.call("track.add", {{"type", "tempo"}}).at("track").at("id").get<uint64_t>();
	f.app.ui().press(f.window, from, ui::MouseButton::Left);
	f.app.ui().move(f.window, to);
	f.app.shell().step(milliseconds(0));
	CHECK(left() == Approx(before + 80.0F).margin(1.5));
	CHECK(f.tempoTrack()[1].at("position") == 8 * g_quarter);
	f.app.call("track.set", {{"track", track}, {"lock", true}});
	f.app.ui().release(f.window, to, ui::MouseButton::Left);
	f.wait([&] { return std::abs(left() - before) < 1.5F; });
	CHECK(f.element("#edit-refused").IsClassSet("shown"));
	CHECK(f.tempoTrack()[1].at("position") == 8 * g_quarter);
}

TEST_CASE("the tempo track editor zooms with its zoom tool, the wheel and the zoom keys", "[ui]")
{
	Fixture f;
	const auto length = [&f] { return f.editor().shown().second - f.editor().shown().first; };
	f.click("#tempo-tool-zoom");
	CHECK(f.editor().tool() == ui::TempoTool::Zoom);
	CHECK(f.element("#tempo-tool-zoom").IsClassSet("checked"));

	// A click zooms in around the mouse, with Alt out, and adds no tempo event.
	f.app.ui().click(f.window, f.inArea(0.5, 0.5), ui::MouseButton::Left, 1, {});
	CHECK(length() == Approx(10.0));
	CHECK(f.editor().shown().first == Approx(5.0).margin(0.1));
	f.app.ui().click(f.window, f.inArea(0.5, 0.5), ui::MouseButton::Left, 1, {"alt"});
	CHECK(f.editor().shown() == std::pair{0.0, 20.0});
	CHECK(f.tempoTrack().size() == 1);

	// Ctrl and the wheel zoom, the wheel scrolls.
	f.app.ui().wheel(f.window, f.inArea(0.25, 0.5), 0.0F, -4.0F, {"ctrl"});
	CHECK(length() < 10.0);
	const double from = f.editor().shown().first;
	CHECK(from > 0.0);
	f.app.ui().wheel(f.window, f.inArea(0.25, 0.5), 0.0F, 2.0F);
	CHECK(f.editor().shown().first > from);

	// The zoom keys, around the project cursor while it shows.
	f.app.ui().key(f.window, "Shift+F");
	CHECK(f.editor().shown() == std::pair{0.0, 20.0});
	f.app.ui().key(f.window, "H");
	CHECK(f.editor().shown() == std::pair{0.0, 10.0});
	f.app.ui().key(f.window, "G");
	CHECK(f.editor().shown() == std::pair{0.0, 20.0});

	// Zoomed in, a click adds a tempo event at the time under the mouse.
	f.app.ui().key(f.window, "H");
	f.click("#tempo-tool-select");
	f.app.shell().step(milliseconds(0));
	f.app.ui().click(f.window, f.inArea(0.5, 0.5), ui::MouseButton::Left, 1, {});
	f.wait([&f] { return f.tempoTrack().size() == 2; });
	CHECK(quarters(f.tempoTrack())[0] == Approx(10.0).margin(0.2)); // 5 s
}

TEST_CASE("the tempo track editor's auto-scroll keeps the project cursor in view", "[ui]")
{
	Fixture f;
	const auto setting = [&f] { return f.app.call("settings.get", {{"key", "ui.editorAutoScroll"}}).at("value"); };
	f.click("#tempo-auto-scroll");
	CHECK(f.element("#tempo-auto-scroll").IsClassSet("checked"));
	f.wait([&setting] { return setting().value("on", false); });
	f.app.ui().key(f.window, "F"); // its key
	f.wait([&setting] { return !setting().value("on", true); });
	f.app.ui().key(f.window, "F");
	f.wait([&setting] { return setting().value("on", false); });

	// The settings menu: Stationary Cursor and Suspend Auto-Scroll when Editing.
	f.click("#tempo-auto-scroll-settings");
	f.click("[tempo-auto-scroll=stationary]");
	f.wait([&setting] { return setting().value("mode", "") == "stationary"; });
	CHECK(f.element("[tempo-auto-scroll=stationary]").HasAttribute("checked"));
	CHECK(!f.element("[tempo-auto-scroll=page]").HasAttribute("checked"));
	f.click("#tempo-auto-scroll-settings");
	f.click("[tempo-auto-scroll=page]");
	f.wait([&setting] { return setting().value("mode", "") == "page"; });
	f.click("#tempo-auto-scroll-settings");
	f.click("[tempo-auto-scroll=suspend]");
	f.wait([&setting] { return setting().value("suspendWhenEditing", false); });

	// Zoomed in as far as it goes, playback turns the page. An hour, so that it doesn't get to the project's end.
	f.app.call("project.set", {{"length", 3600.0}});
	f.wait([&f] { return f.editor().curve()->tempo().length == 3600.0; });
	for (int i = 0; i < 16; ++i)
		f.app.ui().key(f.window, "H");
	CHECK(f.editor().shown() == std::pair{0.0, 0.5});
	f.app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.app.call("audio.start");
	f.app.call("transport.play");
	f.wait([&f] { return f.editor().shown().first > 0.0; });

	// An edit suspends it until the project stops.
	f.app.ui().click(f.window, f.inArea(0.5, 0.5), ui::MouseButton::Left, 1, {});
	CHECK(f.element("#tempo-auto-scroll").IsClassSet("suspended"));
	const std::pair<double, double> shown = f.editor().shown();
	const auto position = [&f] { return f.app.call("transport.get").at("position").get<double>() / 48000.0; };
	f.wait([&] { return position() > shown.second + 0.2; });
	CHECK(f.editor().shown() == shown);
	f.app.call("transport.stop");
	f.wait([&f] { return !f.element("#tempo-auto-scroll").IsClassSet("suspended"); });
	CHECK(f.element("#tempo-auto-scroll").IsClassSet("checked"));
}

TEST_CASE("the tempo track editor's limits set the tempos that it shows", "[ui]")
{
	Fixture f({{8, 100.0}});
	const auto limits = [&f] { return f.app.call("project.get").at("tempoLimits"); };
	const auto highest = [&f] { return f.element(".tempo-scale-label").GetInnerRML(); };
	CHECK(highest() == "140");
	f.type("#tempo-upper-limit", "200");
	f.type("#tempo-lower-limit", "110");
	f.wait([&] { return limits() == Json{{"lower", 110.0}, {"upper", 200.0}} && highest() == "200"; });
	f.wait([&f] { return f.editor().curve()->tempo().lowerLimit == 110.0; });
	// The event below the lower limit is at the curve's lower edge, not outside it.
	Rml::Element& point = f.element(".tempo-point:nth-child(2)");
	Rml::Element& area = f.element("#tempo-curve-area");
	CHECK(point.GetAbsoluteTop() + (point.GetOffsetHeight() / 2.0F) ==
		Approx(area.GetAbsoluteTop() + area.GetClientHeight()).margin(1.5));

	// Limits that leave no range are refused, and what isn't a number goes.
	f.type("#tempo-upper-limit", "100");
	f.wait([&f] { return f.element("#edit-refused").IsClassSet("shown"); });
	CHECK(f.app.ui().dom(f.window, "#tempo-upper-limit", 0).at("elements").at(0).at("value") == "200");
	f.type("#tempo-upper-limit", "high");
	CHECK(f.app.ui().dom(f.window, "#tempo-upper-limit", 0).at("elements").at(0).at("value") == "200");
	CHECK(limits() == Json{{"lower", 110.0}, {"upper", 200.0}});

	// An empty one follows the events again.
	f.type("#tempo-lower-limit", "");
	f.wait([&] { return limits() == Json{{"lower", nullptr}, {"upper", 200.0}}; });
}

TEST_CASE("the tempo track's visible tempo limits are controls that the track list can show", "[ui]")
{
	test::UiApp app{{1024, 500}};
	app.appUi().showProject();
	app.call("settings.set",
		{{"key", "ui.trackControls"}, {"value", {{"tempo", {"tempoTrack", "tempoLowerLimit", "tempoUpperLimit"}}}}});
	app.call("track.add", {{"type", "tempo"}});
	const std::string lower = "#track-list input[control=tempoLowerLimit]";
	const std::string upper = "#track-list input[control=tempoUpperLimit]";
	const auto value = [&app](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		return found.empty() ? std::string("none") : found[0].value("value", std::string());
	};
	REQUIRE(app.waitUntil([&] { return value(lower).empty() && value(upper).empty(); })); // automatic
	const auto type = [&app](const std::string& selector, const std::string& text)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
		app.ui().key(std::nullopt, "Enter");
	};
	type(lower, "62.5");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoLimits").at("lower") == 62.5; }));
	CHECK(app.waitUntil([&] { return value(lower) == "62.5"; }));
	// A change from elsewhere shows, and what isn't a number goes.
	app.call("tempo.setLimits", {{"upper", 200}});
	CHECK(app.waitUntil([&] { return value(upper) == "200"; }));
	type(upper, "fast");
	CHECK(app.waitUntil([&] { return value(upper) == "200"; }));
	CHECK(app.call("project.get").at("tempoLimits") == Json{{"lower", 62.5}, {"upper", 200.0}});
}

TEST_CASE("the tempo track editor's buttons open Process Tempo and Process Bars", "[ui]")
{
	Fixture f;
	f.app.call("transport.set", {{"left", 0}, {"right", 192000}});
	const auto shows = [&f](const std::string& selector)
	{ return !f.app.ui().dom(f.window, selector, 0).at("elements").empty(); };
	f.click("#tempo-process-tempo");
	f.wait([&shows] { return shows("#process-tempo-dialog"); });
	f.app.ui().key(f.window, "Escape");
	f.wait([&shows] { return !shows("#process-tempo-dialog"); });
	f.click("#tempo-process-bars");
	f.wait([&shows] { return shows("#process-bars-dialog"); });
	f.click("#pb-process"); // Insert Bars at bar 1
	f.wait([&shows] { return !shows("#process-bars-dialog"); });
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Process Bars");
}

TEST_CASE("the tempo recording panel records the slider's tempo changes while the project plays", "[ui]")
{
	Fixture f;
	f.app.call("project.set", {{"length", 3600.0}}); // playback doesn't get to its end
	f.wait([&f] { return f.editor().curve()->tempo().length == 3600.0; });
	CHECK(f.element("#tempo-recording").IsClassSet("hidden"));
	f.click("#tempo-recording-open");
	CHECK(!f.element("#tempo-recording").IsClassSet("hidden"));
	CHECK(f.element("#tempo-record-slider").HasAttribute("disabled"));

	f.app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.app.call("audio.start");
	f.app.call("transport.play");
	f.wait([&f] { return f.app.call("transport.get").at("position").get<int64_t>() > 0; });
	f.click("#tempo-record");
	CHECK(f.element("#tempo-record").IsClassSet("checked"));
	CHECK(!f.element("#tempo-record-slider").HasAttribute("disabled"));
	CHECK(f.element("#tempo-record-value").GetInnerRML() == "120.000");
	CHECK(f.tempoTrack().size() == 1); // nothing until the slider moves

	// To the right the tempo goes up, to the left down.
	const auto drag = [&f](double to)
	{
		Rml::Element& slider = f.element("#tempo-record-slider");
		Rml::Element& thumb = f.element("#tempo-record-slider .slider-thumb");
		const double y = slider.GetAbsoluteTop() + (slider.GetOffsetHeight() / 2.0);
		f.app.ui().drag(f.window, Fixture::at(thumb.GetAbsoluteLeft() + (thumb.GetOffsetWidth() / 2.0), y),
			Fixture::at(slider.GetAbsoluteLeft() + (to * slider.GetOffsetWidth()), y));
	};
	drag(1.0);
	f.wait([&f] { return f.tempoTrack().back().at("bpm") == 180.0; });
	const size_t faster = f.tempoTrack().size();
	drag(0.0);
	f.wait([&f] { return f.tempoTrack().back().at("bpm") == 60.0; });
	const Json recorded = f.tempoTrack();
	CHECK(recorded.size() > faster);
	CHECK(recorded[0] == Json{{"position", 0}, {"bpm", 120.0}, {"ramp", false}});
	for (const Json& event : recorded)
		CHECK(event.at("ramp") == false); // jumps

	// The recording ends with the button, or with the playback, and is one undo step.
	f.click("#tempo-record");
	CHECK(!f.element("#tempo-record").IsClassSet("checked"));
	CHECK(f.element("#tempo-record-slider").HasAttribute("disabled"));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Record Tempo");
	f.click("#tempo-record");
	f.app.call("transport.stop");
	f.wait([&f] { return !f.element("#tempo-record").IsClassSet("checked"); });
	CHECK(f.tempoTrack() == recorded);
	f.app.call("history.undo");
	CHECK(f.tempoTrack().size() == 1);

	// In fixed tempo mode nobody would hear it.
	f.app.call("project.set", {{"tempoTrackActive", false}});
	f.wait([&f] { return f.element("#tempo-record").HasAttribute("disabled"); });
	f.click("#tempo-record");
	CHECK(!f.element("#tempo-record").IsClassSet("checked"));
}

TEST_CASE("Shift and Space tap the tempo as the Tap Tempo button does", "[ui]")
{
	test::UiApp app{{1024, 500}};
	app.appUi().showProject();
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // RmlUi's time stands still but for advance()
	for (int tap = 0; tap < 4; ++tap)
	{
		if (tap > 0)
			clock->advance(0.6);
		app.ui().key(std::nullopt, "Shift+Space");
		app.shell().step(milliseconds(0));
	}
	clock->advance(2.5);
	const bool set = app.waitUntil([&app] { return app.call("project.get").at("fixedTempo") == 100.0; });
	clock->freeze(false);
	CHECK(set);
	CHECK(app.call("transport.get").at("playing") == false);
}
