// SPDX-License-Identifier: GPL-3.0-or-later
// The tempo track in the UI (#155): the tempo curve on the tempo track's lane in the event display on the fake window
// system, following a real engine, and the tempo track editor, Activate Tempo Track and Tap Tempo in the app's UI.
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/fakeui.h"
#include "ui/automation.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/fonts.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/signaturetrack.h"
#include "ui/stringtable.h"
#include "ui/tempotrack.h"
#include "ui/tracklist.h"
#include "ui/transport.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;
using std::chrono::milliseconds;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter; // half a second at the default 120 BPM

	ui::Target point(double x, double y)
	{
		return {"", 0, ui::Point{static_cast<int>(x), static_cast<int>(y)}};
	}

	// The centre of an element.
	ui::Target centre(Rml::Element& element)
	{
		return point(element.GetAbsoluteLeft() + (element.GetOffsetWidth() / 2.0F),
			element.GetAbsoluteTop() + (element.GetOffsetHeight() / 2.0F));
	}

	// The event display with its tempo lane, filling a 1000 by 400 window of the fake UI at a monitor scale of 1, so
	// that a dp is a pixel, following an engine on the dummy device.
	struct Fixture
	{
		Fixture()
		{
			ui.shell.eachStep([this] { return binding.update(); });
			step();
		}

		static ui::WindowSpec spec()
		{
			ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
			ui::WindowSpec spec;
			spec.bounds = ui::Rect{0, 0, 1000, 400};
			return spec;
		}

		Rml::ElementDocument& load() const
		{
			const std::string base = std::string(GNUBASE_RESOURCES_DIR) + "/styles/base.rcss";
			Rml::ElementDocument* document =
				window.context().LoadDocumentFromMemory(R"(<rml><head><link type="text/rcss" href=")" + base +
					R"("/><style>body { position: absolute; left: 0; top: 0; right: 0; bottom: 0; font-family: Inter; }
				#display { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }</style></head>
				<body><div id="display" class="event-display"/></body></rml>)");
			REQUIRE(document != nullptr);
			document->Show();
			return *document;
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = engine::Client(engine).call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		void step() { ui.shell.step(milliseconds(0)); }

		bool waitUntil(const std::function<bool()>& done)
		{
			const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (!done())
			{
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				ui.shell.step(milliseconds(5));
			}
			step();
			return true;
		}

		Json tempoTrack() { return call("project.get").at("tempoTrack"); }

		Rml::ElementList points() const
		{
			Rml::ElementList found;
			document.QuerySelectorAll(found, ".tempo-curve .tempo-point");
			return found;
		}

		Rml::Element& curve() const
		{
			Rml::Element* found = document.QuerySelector(".tempo-curve");
			REQUIRE(found != nullptr);
			return *found;
		}

		// A point on the tempo curve, at a time in seconds and y dp from its top.
		ui::Target at(double seconds, double y) const
		{
			const ui::TimelineView& view = display.view();
			Rml::Element& element = curve();
			return point(
				element.GetAbsoluteLeft() + ((seconds - view.start) / view.scale), element.GetAbsoluteTop() + y);
		}

		void click(const ui::Target& target)
		{
			automation.click(std::nullopt, target, ui::MouseButton::Left, 1, {});
			step();
		}

		engine::Engine engine;
		test::FakeUi ui{{{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}}};
		ui::Window& window = ui.shell.open(spec());
		ui::EngineBinding binding{engine, [this] { ui.shell.wake(); }};
		Rml::ElementDocument& document = load();
		ui::ProjectReads reads{binding};
		const ui::StringTable strings{std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json"};
		ui::EventDisplay display{engine, binding, reads, strings, *document.GetElementById("display")};
		ui::TempoLane lane{display, binding};
		ui::Automation automation{ui.shell};
	};

	// The project window with its transport bar shown, at a dp ratio at which all its sections fit 1024 pixels: about
	// 1240 dp in 1280 dp, which tests/transportbar_tests.cpp checks (#1424, #1450).
	void showBar(test::UiApp& app)
	{
		app.setDpRatio(0.8F);
		app.appUi().showProject();
		app.appUi().docking().setVisible("project", "transportBar", true);
		app.shell().step(milliseconds(0));
	}

	Rml::ElementDocument& editorDocument(test::UiApp& app)
	{
		ui::Window* window = app.shell().find(app.appUi().tempoWindow());
		REQUIRE(window != nullptr);
		Rml::ElementDocument* document = window->context().GetDocument(0);
		REQUIRE(document != nullptr);
		return *document;
	}
}

TEST_CASE("the visible tempos reach from below the slowest tempo event to above the fastest", "[unit]")
{
	ui::ProjectTempo tempo;
	CHECK(ui::visibleTempo(tempo) == std::pair<double, double>{100.0, 140.0}); // fixed at 120 BPM
	tempo.active = true;
	tempo.tempoTrack = time::TempoMap({{0, 95.0, false}, {g_quarter, 181.0, true}});
	CHECK(ui::visibleTempo(tempo) == std::pair<double, double>{70.0, 210.0});
}

TEST_CASE("taps in time give the tempo of the time between them", "[unit]")
{
	CHECK(!ui::tappedTempo({1.0}));
	CHECK(ui::tappedTempo({1.0, 1.5, 2.0, 2.5}).value_or(0.0) == Approx(120.0));
	CHECK(ui::tappedTempo({0.0, 0.6, 1.2}).value_or(0.0) == Approx(100.0));
	CHECK(ui::tappedTempo({0.0, 0.001}).value_or(0.0) == Approx(999.0)); // as fast as a tempo goes
}

TEST_CASE("the tempo curve shows the tempo track's events on its lane, where clicks add, move and erase them", "[unit]")
{
	Fixture fixture;
	fixture.call("track.add", {{"type", "audio"}});
	fixture.call("track.add", {{"type", "tempo"}});
	fixture.call("project.set", {{"tempoTrackActive", true}});
	fixture.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 100.0}, {"ramp", false}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.points().size() == 2; }));

	// Over the tempo track's lane, the second one, at the events' times and tempos.
	Rml::Element& curve = fixture.curve();
	CHECK(!curve.IsClassSet("hidden"));
	CHECK(!curve.IsClassSet("inactive"));
	const std::vector<double>& tops = fixture.display.laneTops();
	CHECK(curve.GetAbsoluteTop() - fixture.document.QuerySelector("event-lanes.events")->GetAbsoluteTop() ==
		Approx(tops[1]));
	CHECK(curve.GetOffsetHeight() == Approx(tops[2] - tops[1]));
	const ui::TimelineView& view = fixture.display.view();
	Rml::Element& second = *fixture.points()[1];
	CHECK(second.GetAbsoluteLeft() + (second.GetOffsetWidth() / 2.0F) - curve.GetAbsoluteLeft() ==
		Approx((2.0 - view.start) / view.scale).margin(1.0));
	// 100 BPM in a curve from 80 to 140 BPM.
	CHECK(second.GetAbsoluteTop() + (second.GetOffsetHeight() / 2.0F) - curve.GetAbsoluteTop() ==
		Approx(curve.GetOffsetHeight() * (140.0 - 100.0) / 60.0).margin(1.0));

	// A click elsewhere adds an event there, at the tempo the height says.
	fixture.click(fixture.at(3.0, curve.GetOffsetHeight() / 2.0));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() == 3; }));
	const Json added = fixture.tempoTrack()[2];
	// Two seconds at 120 BPM, then one at 100 BPM: five thirds of a quarter.
	CHECK(added.at("position").get<int64_t>() == Approx((4 * g_quarter) + (5 * g_quarter / 3)).margin(g_quarter / 10));
	CHECK(added.at("bpm").get<double>() == Approx(110.0).margin(2.0));
	CHECK(fixture.call("project.get").at("tracks").size() == 2); // and nothing else

	// A drag moves the event: later, and slower.
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.points().size() == 3; }));
	fixture.automation.drag(std::nullopt, centre(*fixture.points()[1]), fixture.at(2.5, curve.GetOffsetHeight()));
	fixture.step();
	REQUIRE(fixture.waitUntil(
		[&fixture] { return std::abs(fixture.tempoTrack()[1].at("bpm").get<double>() - 80.0) <= 2.0; }));
	CHECK(fixture.tempoTrack()[1].at("position").get<int64_t>() ==
		Approx((4 * g_quarter) + (5 * g_quarter / 6)).margin(g_quarter / 10));
	CHECK(fixture.lane.curve().selection().size() == 1);

	// The erase tool removes events, but not the first.
	fixture.display.setTool(ui::Tool::Erase);
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.points().size() == 3; }));
	fixture.click(centre(*fixture.points()[0]));
	fixture.click(centre(*fixture.points()[2]));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() == 2; }));
	CHECK(fixture.tempoTrack()[0].at("position") == 0);

	// In fixed tempo mode the curve is inactive; without a tempo track it is hidden.
	fixture.call("project.set", {{"tempoTrackActive", false}});
	REQUIRE(fixture.waitUntil([&curve] { return curve.IsClassSet("inactive"); }));
	const uint64_t tempoTrack = fixture.call("project.get").at("tracks")[1].at("id").get<uint64_t>();
	fixture.call("track.remove", {{"track", tempoTrack}});
	REQUIRE(fixture.waitUntil([&curve] { return curve.IsClassSet("hidden"); }));
}

TEST_CASE("the tempo curve's draw tool adds several tempo events along a drag", "[unit]")
{
	Fixture fixture;
	fixture.call("track.add", {{"type", "audio"}});
	fixture.call("track.add", {{"type", "tempo"}});
	fixture.call("project.set", {{"tempoTrackActive", true}});
	Rml::Element& curve = fixture.curve();
	REQUIRE(fixture.waitUntil(
		[&fixture, &curve] { return fixture.lane.curve().tempo().track != 0 && !curve.IsClassSet("hidden"); }));
	fixture.display.setTool(ui::Tool::Draw);
	const double height = curve.GetOffsetHeight();

	// A click still adds one event.
	fixture.click(fixture.at(1.0, height / 2.0));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() == 2; }));
	fixture.call("history.undo");
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() == 1; }));

	// A drag from 1 s to 3 s at a falling tempo adds events along the path, in one undo step.
	fixture.automation.drag(std::nullopt, fixture.at(1.0, 4.0), fixture.at(3.0, height - 4.0));
	fixture.step();
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() > 2; }));
	const Json after = fixture.tempoTrack();
	CHECK(after[0].at("position") == 0);
	CHECK(after[1].at("position").get<int64_t>() >= 2 * g_quarter);
	CHECK(after.back().at("position").get<int64_t>() <= 6 * g_quarter);
	CHECK(after[1].at("bpm").get<double>() > after.back().at("bpm").get<double>());
	for (size_t i = 1; i < after.size(); ++i)
		CHECK(after[i].at("position").get<int64_t>() > after[i - 1].at("position").get<int64_t>());
	CHECK(fixture.call("history.get").at("steps").back().at("action") == "Draw Tempo Curve");
	fixture.call("history.undo");
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() == 1; }));
	fixture.call("history.redo");
	REQUIRE(fixture.waitUntil([&fixture, &after] { return fixture.tempoTrack().size() == after.size(); }));
}

TEST_CASE("the tempo curve's draw tool snaps its events to the grid without duplicates", "[unit]")
{
	Fixture fixture;
	// Snap on, the grid on beats (p. 1449): at 120 BPM a beat is a quarter note, half a second.
	fixture.call("snap.set", {{"on", true}, {"format", "barsBeats"}, {"grid", "beat"}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.snap().on; }));
	fixture.call("track.add", {{"type", "audio"}});
	fixture.call("track.add", {{"type", "tempo"}});
	fixture.call("project.set", {{"tempoTrackActive", true}});
	fixture.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 120.0}, {"ramp", false}});
	fixture.display.setTool(ui::Tool::Draw);
	Rml::Element& curve = fixture.curve();
	REQUIRE(fixture.waitUntil(
		[&fixture, &curve]
		{
			return fixture.lane.curve().tempo().track != 0 && fixture.points().size() == 2 &&
				!curve.IsClassSet("hidden");
		}));
	const double height = curve.GetOffsetHeight();

	// 1.4 s to 2.9 s snap to 1.5, 2.0, 2.5 and 3.0 s: 3, 4, 5 and 6 quarters. The existing event at 4 stays one.
	fixture.automation.drag(std::nullopt, fixture.at(1.4, 4.0), fixture.at(2.9, height - 4.0));
	fixture.step();
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() == 5; }));
	const Json tempo = fixture.tempoTrack();
	for (size_t i = 1; i < tempo.size(); ++i)
	{
		CHECK(tempo[i].at("position").get<int64_t>() % g_quarter == 0);
		CHECK(tempo[i].at("position").get<int64_t>() > tempo[i - 1].at("position").get<int64_t>());
	}
	CHECK(tempo[1].at("position").get<int64_t>() == 3 * g_quarter);
	CHECK(tempo[2].at("position").get<int64_t>() == 4 * g_quarter);
	CHECK(tempo[3].at("position").get<int64_t>() == 5 * g_quarter);
	CHECK(tempo[4].at("position").get<int64_t>() == 6 * g_quarter);
	CHECK(tempo[1].at("bpm").get<double>() > 120.0);
	CHECK(tempo[3].at("bpm").get<double>() < 120.0);
}

TEST_CASE("the tempo track's lane snaps new and moved tempo events to the project's grid", "[unit]")
{
	Fixture fixture;
	// Snap on, the grid on beats (p. 1449): at 120 BPM a beat is a quarter note, half a second.
	fixture.call("snap.set", {{"on", true}, {"format", "barsBeats"}, {"grid", "beat"}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.snap().on; }));
	fixture.call("track.add", {{"type", "audio"}});
	fixture.call("track.add", {{"type", "tempo"}});
	fixture.call("project.set", {{"tempoTrackActive", true}});
	Rml::Element& curve = fixture.curve();
	REQUIRE(fixture.waitUntil([&curve] { return !curve.IsClassSet("hidden"); }));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.points().size() == 1; }));

	// A click on empty curve adds an event on the nearest beat: 1.3 s goes to 1.5 s, three quarters.
	fixture.click(fixture.at(1.3, curve.GetOffsetHeight() / 2.0));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() == 2; }));
	CHECK(fixture.tempoTrack()[1].at("position").get<int64_t>() == 3 * g_quarter);

	// A drag snaps the moved event to the nearest beat: 2.2 s goes to 2.0 s, four quarters.
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.points().size() == 2; }));
	fixture.automation.drag(std::nullopt, centre(*fixture.points()[1]), fixture.at(2.2, curve.GetOffsetHeight()));
	fixture.step();
	REQUIRE(fixture.waitUntil(
		[&fixture] { return fixture.tempoTrack()[1].at("position").get<int64_t>() == 4 * g_quarter; }));

	// With snap off the event goes where the mouse is (p. 1452). It plays 100 BPM now, after 2 s at 120 BPM, so 2.2 s
	// is 4 and a third quarters.
	fixture.call("snap.set", {{"on", false}});
	REQUIRE(fixture.waitUntil([&fixture] { return !fixture.display.snap().on; }));
	fixture.automation.drag(std::nullopt, centre(*fixture.points()[1]), fixture.at(2.2, curve.GetOffsetHeight()));
	fixture.step();
	REQUIRE(fixture.waitUntil(
		[&fixture]
		{
			return std::abs(fixture.tempoTrack()[1].at("position").get<int64_t>() - ((4.0 + (1.0 / 3.0)) * g_quarter)) <
				g_quarter / 10.0;
		}));
}

TEST_CASE("the tempo track's lane snaps to other tempo events and to the cursor with those snap types", "[unit]")
{
	Fixture fixture;
	fixture.call("track.add", {{"type", "audio"}});
	fixture.call("track.add", {{"type", "tempo"}});
	fixture.call("project.set", {{"tempoTrackActive", true}});
	// Events at 2 s and 5 s, at 120 BPM like the rest: a quarter is half a second.
	fixture.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 120.0}, {"ramp", false}});
	fixture.call("tempo.add", {{"position", 10 * g_quarter}, {"bpm", 120.0}, {"ramp", false}});
	Rml::Element& curve = fixture.curve();
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.points().size() == 3; }));
	const double near = 3.0 * fixture.display.view().scale; // seconds: 3 dp, within the 8 dp that magnets pull from

	// A dragged event doesn't snap back to where it was, only to other events: the last one goes where the mouse is,
	// 3 dp to the right of its old place. This comes first, while all events still play 120 BPM and the old place of
	// the last one really is at 5 s, 3 dp from the drop (within the magnet range, but the event itself is no magnet).
	fixture.call("snap.set", {{"on", true}, {"type", "events"}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.snap().type == engine::SnapType::Events; }));
	const ui::Target last = centre(*fixture.points()[2]);
	fixture.automation.drag(std::nullopt, last, fixture.at(5.0 + near, curve.GetOffsetHeight() / 2.0));
	fixture.step();
	REQUIRE(fixture.waitUntil(
		[&fixture] { return fixture.tempoTrack()[2].at("position").get<int64_t>() > 10 * g_quarter; }));
	CHECK(fixture.tempoTrack().size() == 3);
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.points().size() == 3; }));

	// Events: a click 3 dp from the event at 2 s, but away from it in tempo, adds an event on it, which tempo.add
	// changes to the clicked tempo, instead of one at the mouse.
	fixture.click(fixture.at(2.0 + near, 0.0));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack()[1].at("bpm").get<double>() > 125.0; }));
	CHECK(fixture.tempoTrack().size() == 3);
	CHECK(fixture.tempoTrack()[1].at("position").get<int64_t>() == 4 * g_quarter);

	// Cursor: with the cursor at 3.5 s, a click 3 dp from it adds an event at the cursor. The event at 2 s plays 140
	// BPM now, so the 1.5 s after it are 3.5 quarters.
	fixture.call("snap.set", {{"type", "cursor"}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.snap().type == engine::SnapType::Cursor; }));
	const double rate = fixture.call("project.get").at("sampleRate").get<double>();
	fixture.call("transport.locate", {{"position", static_cast<int64_t>(3.5 * rate)}});
	REQUIRE(fixture.waitUntil([&fixture] { return std::abs(fixture.display.cursor() - 3.5) < 0.001; }));
	fixture.click(fixture.at(3.5 + near, curve.GetOffsetHeight() / 2.0));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.tempoTrack().size() == 4; }));
	CHECK(fixture.tempoTrack()[2].at("position").get<int64_t>() == Approx(7.5 * g_quarter).margin(2));
}

TEST_CASE("the tempo track editor snaps new and moved tempo events to the project's grid", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	// A 40 s project, so that a bar of 2 s at 120 BPM is wide, about 50 dp, on the editor's curve.
	app.call("project.set", {{"tempoTrackActive", true}, {"length", 40.0}});
	// An event at 10.5 s, off the bar grid, at the same tempo, so that a quarter is half a second throughout.
	app.call("tempo.add", {{"position", 21 * g_quarter}, {"bpm", 120.0}, {"ramp", false}});
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	Rml::ElementDocument& document = editorDocument(app);
	REQUIRE(app.waitUntil(
		[&document]
		{
			Rml::ElementList points;
			document.QuerySelectorAll(points, ".tempo-point");
			return points.size() == 2;
		}));
	Rml::Element* area = document.GetElementById("tempo-curve-area");
	REQUIRE(area != nullptr);
	// Snap on, the grid on bars (p. 1449), set while the editor is open.
	app.call("snap.set", {{"on", true}, {"format", "barsBeats"}, {"grid", "bar"}});
	REQUIRE(app.waitUntil([&app] { return app.call("snap.get").at("on") == true; }));
	app.shell().step(milliseconds(0)); // snap.changed reaches the editor
	REQUIRE(app.waitUntil(
		[&document]
		{
			Rml::ElementList points;
			document.QuerySelectorAll(points, ".tempo-point");
			return points.size() == 2;
		}));
	// The editor shows the whole 40 s project with 8 dp on either side (place()).
	const float ratio = area->GetContext() == nullptr ? 1.0F : area->GetContext()->GetDensityIndependentPixelRatio();
	const double width = (area->GetClientWidth() / ratio) - 16.0;
	const double scale = 40.0 / width;
	const double start = -8.0 * scale;
	const auto xOf = [&](double seconds)
	{ return static_cast<int>(std::lround(area->GetAbsoluteLeft() + (((seconds - start) / scale) * ratio))); };
	Rml::ElementList points;
	document.QuerySelectorAll(points, ".tempo-point");
	REQUIRE(points.size() == 2);
	const auto centrePoint = [](Rml::Element& element)
	{
		return ui::Point{static_cast<int>(element.GetAbsoluteLeft() + (element.GetOffsetWidth() / 2.0F)),
			static_cast<int>(element.GetAbsoluteTop() + (element.GetOffsetHeight() / 2.0F))};
	};
	const ui::Point at = centrePoint(*points[1]);
	// Dragged from 10.5 s to 12.6 s, 25.2 quarters, the event snaps to the bar at 12 s, 24 quarters.
	app.ui().drag(window, ui::Target{"", 0, at}, ui::Target{"", 0, ui::Point{xOf(12.6), at.y}});
	app.shell().step(milliseconds(0));
	REQUIRE(app.waitUntil([&app]
		{ return app.call("project.get").at("tempoTrack")[1].at("position").get<int64_t>() == 24 * g_quarter; }));

	// With snap off, a drag lands where the mouse is: 17 s, 34 quarters, half a bar from the grid lines.
	app.call("snap.set", {{"on", false}});
	REQUIRE(app.waitUntil([&app] { return app.call("snap.get").at("on") == false; }));
	app.shell().step(milliseconds(0)); // snap.changed reaches the editor
	REQUIRE(app.waitUntil(
		[&document]
		{
			Rml::ElementList found;
			document.QuerySelectorAll(found, ".tempo-point");
			return found.size() == 2 && found[1]->GetAttribute<int64_t>("position", 0) == 24 * g_quarter;
		}));
	points.clear();
	document.QuerySelectorAll(points, ".tempo-point");
	REQUIRE(points.size() == 2);
	const ui::Point moved = centrePoint(*points[1]);
	app.ui().drag(window, ui::Target{"", 0, moved}, ui::Target{"", 0, ui::Point{xOf(17.0), moved.y}});
	app.shell().step(milliseconds(0));
	REQUIRE(app.waitUntil(
		[&app]
		{
			const int64_t position = app.call("project.get").at("tempoTrack")[1].at("position").get<int64_t>();
			return std::abs(position - (34 * g_quarter)) < g_quarter / 2;
		}));
}

TEST_CASE("the tempo track editor's draw tool adds several events along a drag", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	app.call("project.set", {{"tempoTrackActive", true}, {"length", 20.0}});
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	Rml::ElementDocument& document = editorDocument(app);
	REQUIRE(app.waitUntil(
		[&app, &document]
		{
			const ui::TempoCurve* curve = app.appUi().tempoEditor()->curve();
			Rml::ElementList points;
			document.QuerySelectorAll(points, ".tempo-point");
			return curve != nullptr && curve->tempo().active && curve->tempo().length == 20.0 && points.size() == 1;
		}));
	app.ui().click(window, {"#tempo-tool-draw", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(app.appUi().tempoEditor()->tool() == ui::TempoTool::Draw);
	Rml::Element* area = document.GetElementById("tempo-curve-area");
	REQUIRE(area != nullptr);
	const float ratio = area->GetContext() == nullptr ? 1.0F : area->GetContext()->GetDensityIndependentPixelRatio();
	const double width = (area->GetClientWidth() / ratio) - 16.0;
	const double scale = 20.0 / width;
	const double start = -8.0 * scale;
	const auto xOf = [&](double seconds)
	{ return static_cast<int>(std::lround(area->GetAbsoluteLeft() + (((seconds - start) / scale) * ratio))); };
	const auto yOf = [&](double fromTop)
	{ return static_cast<int>(std::lround(area->GetAbsoluteTop() + (fromTop * ratio))); };
	const int top = yOf(4.0);
	const int bottom = yOf((area->GetClientHeight() / ratio) - 4.0);

	// 4 s to 12 s at a falling tempo: several events along the path, in one undo step.
	app.ui().drag(window, ui::Target{"", 0, ui::Point{xOf(4.0), top}}, ui::Target{"", 0, ui::Point{xOf(12.0), bottom}});
	app.shell().step(milliseconds(0));
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrack").size() > 2; }));
	const Json tempo = app.call("project.get").at("tempoTrack");
	CHECK(tempo[0].at("position") == 0);
	CHECK(tempo[1].at("position").get<int64_t>() >= 8 * g_quarter);
	CHECK(tempo.back().at("position").get<int64_t>() <= 24 * g_quarter);
	CHECK(tempo[1].at("bpm").get<double>() > tempo.back().at("bpm").get<double>());
	CHECK(app.call("history.get").at("steps").back().at("action") == "Draw Tempo Curve");
	app.call("history.undo");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrack").size() == 1; }));

	// Mod+T closes it.
	app.ui().key(window, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() == nullptr; }));
}

TEST_CASE("the tempo track editor switches the tempo mode and edits the tempo events", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	app.call("tempo.add", {{"position", 8 * g_quarter}, {"bpm", 90.0}, {"ramp", true}});

	// Mod+T opens it in a window of its own.
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	Rml::ElementDocument& document = editorDocument(app);
	REQUIRE(app.waitUntil(
		[&document]
		{
			Rml::ElementList points;
			document.QuerySelectorAll(points, ".tempo-point");
			return points.size() == 2;
		}));
	Rml::Element* curve = document.QuerySelector(".tempo-curve");
	REQUIRE(curve != nullptr);
	CHECK(curve->IsClassSet("inactive"));
	auto* current = dynamic_cast<Rml::ElementFormControl*>(document.GetElementById("current-tempo"));
	REQUIRE(current != nullptr);
	CHECK(current->GetValue() == "120.000");

	// Activate Tempo Track.
	app.ui().click(window, {"#tempo-track-active", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrackActive") == true; }));
	REQUIRE(app.waitUntil([curve] { return !curve->IsClassSet("inactive"); }));
	CHECK(document.GetElementById("tempo-track-active")->IsClassSet("checked"));

	// The current tempo in tempo track mode is the tempo at the cursor, and changes the event before it.
	app.ui().click(window, {"#current-tempo", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "130");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempo")[0].at("bpm") == 130.0; }));

	// A click on an event selects it and shows it on the info line, where its tempo and type change.
	Rml::ElementList points;
	document.QuerySelectorAll(points, ".tempo-point");
	REQUIRE(points.size() == 2);
	app.ui().click(window, centre(*points[1]), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&document] { return !document.GetElementById("tempo-info")->IsClassSet("hidden"); }));
	CHECK(document.GetElementById("tempo-position")->GetInnerRML() == "0003.01.01.000");
	app.ui().click(window, {"#tempo-value", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "95.5");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempo")[1].at("bpm") == 95.5; }));
	auto* type = dynamic_cast<Rml::ElementFormControlSelect*>(document.GetElementById("tempo-ramp"));
	REQUIRE(type != nullptr);
	CHECK(type->GetValue() == "ramp");
	type->SetValue("jump");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempo")[1].at("ramp") == false; }));

	// The type of new events is the user setting.
	auto* newType = dynamic_cast<Rml::ElementFormControlSelect*>(document.GetElementById("tempo-type"));
	REQUIRE(newType != nullptr);
	newType->SetValue("ramp");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("settings.get", {{"key", "editing.tempoType"}}).at("value") == "ramp"; }));

	// Backspace removes the selected events, outside a text field.
	document.GetElementById("tempo-value")->Blur();
	app.ui().key(window, "Backspace");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempo").size() == 1; }));

	// The draw tool adds an event where it clicks.
	app.ui().click(window, {"#tempo-tool-draw", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(app.appUi().tempoEditor()->tool() == ui::TempoTool::Draw);
	app.ui().click(window, {"#tempo-curve-area", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempo").size() == 2; }));
	CHECK(app.call("project.get").at("tempo")[1].at("ramp") == true);

	// Mod+T closes it.
	app.ui().key(window, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() == nullptr; }));
}

TEST_CASE("the tempo track editor's Current Tempo follows the cursor again after a tempo was typed in it", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	app.call("project.set", {{"tempoTrackActive", true}});
	app.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 100.0}, {"ramp", false}});
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	Rml::ElementDocument& document = editorDocument(app);
	auto* current = dynamic_cast<Rml::ElementFormControl*>(document.GetElementById("current-tempo"));
	REQUIRE(current != nullptr);
	REQUIRE(app.waitUntil([current] { return current->GetValue() == "120.000"; }));
	const auto typeTempo = [&app, window](const std::string& text)
	{
		app.ui().click(window, {"#current-tempo", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.ui().key(window, "Mod+A");
		app.ui().text(window, text);
		app.ui().key(window, "Enter");
	};

	// Enter ends the typing: the field shows Current Tempo again (reference manual p. 1449), which the change
	// updates, and what isn't a tempo goes.
	typeTempo("130");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempo")[0].at("bpm") == 130.0; }));
	REQUIRE(app.waitUntil([current] { return current->GetValue() == "130.000"; }));
	typeTempo("fast");
	REQUIRE(app.waitUntil([current] { return current->GetValue() == "130.000"; }));
	CHECK(app.call("project.get").at("tempo")[0].at("bpm") == 130.0);

	// The field goes on following the cursor: past the second event, it shows that event's tempo (p. 1446).
	app.call("transport.locate", {{"position", 3 * 48000}});
	REQUIRE(app.waitUntil([current] { return current->GetValue() == "100.000"; }));
}

TEST_CASE("the tempo track editor selects events with a rectangle, and Shift-click takes a selected one out", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	app.call("project.set", {{"tempoTrackActive", true}});
	// Two events far into the project, so that the editor's curve of the whole project spreads them out.
	app.call("tempo.add", {{"position", 200 * g_quarter}, {"bpm", 100.0}, {"ramp", false}});
	app.call("tempo.add", {{"position", 400 * g_quarter}, {"bpm", 110.0}, {"ramp", false}});
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	Rml::ElementDocument& document = editorDocument(app);
	REQUIRE(app.waitUntil(
		[&document]
		{
			Rml::ElementList points;
			document.QuerySelectorAll(points, ".tempo-point");
			return points.size() == 3;
		}));
	ui::TempoCurve* curve = app.appUi().tempoEditor()->curve();
	REQUIRE(curve != nullptr);
	Rml::ElementList points;
	document.QuerySelectorAll(points, ".tempo-point");
	REQUIRE(points.size() == 3);
	Rml::Element* area = document.GetElementById("tempo-curve-area");
	REQUIRE(area != nullptr);
	const auto centreOf = [](Rml::Element& element)
	{
		return Rml::Vector2f{element.GetAbsoluteLeft() + (element.GetOffsetWidth() / 2.0F),
			element.GetAbsoluteTop() + (element.GetOffsetHeight() / 2.0F)};
	};
	const Rml::Vector2f first = centreOf(*points[0]);
	const Rml::Vector2f second = centreOf(*points[1]);
	const Rml::Vector2f third = centreOf(*points[2]);
	const float right = area->GetAbsoluteLeft() + area->GetClientWidth();
	const float bottom = area->GetAbsoluteTop() + area->GetClientHeight();

	// A drag on an empty part of the curve selects the events in its rectangle (reference manual p. 1450); while it
	// is dragged, the rectangle shows, laid out by tempo-editor.rml.
	const int fromX = static_cast<int>((first.x + second.x) / 2.0F);
	const int fromY = static_cast<int>(area->GetAbsoluteTop() + 4.0F);
	const int toX = static_cast<int>(std::min(third.x + 30.0F, right - 4.0F));
	const int toY = static_cast<int>(bottom - 4.0F);
	app.ui().press(window, point(fromX, fromY), ui::MouseButton::Left, {});
	app.ui().move(window, point(toX, toY), {});
	app.shell().step(milliseconds(0));
	Rml::Element* rectangle = document.QuerySelector(".tempo-curve .tool-rectangle");
	REQUIRE(rectangle != nullptr);
	CHECK(rectangle->IsClassSet("shown"));
	CHECK(rectangle->GetAbsoluteLeft() == Approx(fromX).margin(2.0));
	CHECK(rectangle->GetOffsetWidth() == Approx(toX - fromX).margin(2.0));
	CHECK(curve->selection() == std::vector<int64_t>{200 * g_quarter, 400 * g_quarter});
	app.ui().release(window, point(toX, toY), ui::MouseButton::Left, {});
	app.shell().step(milliseconds(0));
	CHECK(!rectangle->IsClassSet("shown"));
	CHECK(curve->selection() == std::vector<int64_t>{200 * g_quarter, 400 * g_quarter});

	// Shift-click on a selected event takes it out of the selection.
	app.ui().click(window, centre(*points[2]), ui::MouseButton::Left, 1, {"shift"});
	app.shell().step(milliseconds(0));
	CHECK(curve->selection() == std::vector<int64_t>{200 * g_quarter});

	// Shift+Delete deletes it as Delete does, and doesn't remove the project's selected track too (#2934).
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&app] { return app.appUi().trackList() != nullptr; }));
	app.appUi().trackList()->select({track});
	const auto tempoEvents = [&app] { return app.call("project.get").at("tempoTrack").size(); };
	const size_t tracks = app.call("project.get").at("tracks").size();
	const size_t before = tempoEvents();
	app.ui().key(window, "Shift+Delete");
	REQUIRE(app.waitUntil([&] { return tempoEvents() == before - 1; }));
	app.shell().step(milliseconds(0));
	CHECK(app.call("project.get").at("tracks").size() == tracks);
}

TEST_CASE("the tempo track's Activate Tempo Track and the transport bar's switch the tempo mode", "[ui]")
{
	test::UiApp app{{1024, 500}};
	showBar(app);
	const auto tempo = app.call("track.add", {{"type", "tempo"}}).at("track").at("id").get<uint64_t>();
	const std::string button = "#track-list listitem[value=\"" + std::to_string(tempo) + "\"] button.tempoTrack";
	REQUIRE(app.waitUntil([&app, &button] { return !app.ui().dom(std::nullopt, button, 0).at("elements").empty(); }));
	CHECK(app.ui().dom(std::nullopt, "#track-list listitem button[control]", 0).at("elements").size() == 2); // and Lock

	app.ui().click(std::nullopt, {button, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrackActive") == true; }));
	const auto checked = [&app](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		const Json classes = found.empty() ? Json::array() : found[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "checked") != classes.end();
	};
	REQUIRE(app.waitUntil([&] { return checked(button) && checked("#transport-bar #tempo-track"); }));

	app.ui().click(std::nullopt, {"#transport-bar #tempo-track", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrackActive") == false; }));
	REQUIRE(app.waitUntil([&] { return !checked(button) && !checked("#transport-bar #tempo-track"); }));
}

TEST_CASE("on the project window's tempo lane, Delete removes the tempo events selected last", "[ui]")
{
	test::UiApp app{{1000, 600}};
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t tempo = app.call("track.add", {{"type", "tempo"}}).at("track").at("id").get<uint64_t>();
	app.call("project.set", {{"tempoTrackActive", true}});
	app.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 100.0}});
	app.call("tempo.add", {{"position", 8 * g_quarter}, {"bpm", 140.0}});
	const uint64_t marker = app.call("marker.add", {{"position", "cursor"}}).at("marker").at("id").get<uint64_t>();
	ui::TempoCurve& curve = app.appUi().tempoLane()->curve();
	ui::MarkerLines& markers = *app.appUi().markerLines();
	const auto points = [&curve]
	{
		Rml::ElementList found;
		curve.element()->QuerySelectorAll(found, ".tempo-point");
		return found;
	};
	REQUIRE(app.waitUntil([&] { return points().size() == 3 && curve.element()->GetOffsetHeight() > 0.0F; }));
	REQUIRE(app.waitUntil([&markers] { return !markers.loading(); }));
	const auto events = [&app] { return app.call("project.get").at("tempoTrack"); };
	const auto click = [&app](Rml::Element& element)
	{
		app.ui().click(std::nullopt, centre(element), ui::MouseButton::Left, 1, {});
		app.shell().step(milliseconds(0));
	};

	// A marker, then a tempo event: Delete removes the event, which was selected last.
	markers.pick({marker});
	click(*points()[1]);
	REQUIRE(curve.selection() == std::vector<int64_t>{4 * g_quarter});
	CHECK(markers.selection().empty());
	app.ui().key(std::nullopt, "Delete");
	REQUIRE(app.waitUntil([&] { return events().size() == 2; }));
	CHECK(app.call("project.get").at("markers").size() == 1);

	// And the other way round.
	REQUIRE(app.waitUntil([&] { return points().size() == 2; }));
	click(*points()[1]);
	REQUIRE(!curve.selection().empty());
	markers.pick({marker});
	CHECK(curve.selection().empty());

	// Backspace removes all selected ones but the first, in one undo step.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return points().size() == 3; }));
	curve.selectAll();
	CHECK(markers.selection().empty());
	app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return events().size() == 1; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return points().size() == 3; }));

	// So with events, a range and time signature events: whatever was selected last.
	const uint64_t midi = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part =
		app.call("midiPart.add", {{"track", midi}, {"position", 4 * g_quarter}, {"length", 4 * g_quarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	app.call("track.add", {{"type", "signature"}});
	app.call("signature.add", {{"bar", 3}, {"numerator", 3}, {"denominator", 4}});
	ui::SignatureRow& row = app.appUi().signatureLane()->row();
	const auto signatures = [&row]
	{
		Rml::ElementList found;
		row.element()->QuerySelectorAll(found, ".signature-event");
		return found;
	};
	REQUIRE(app.waitUntil([&] { return signatures().size() == 2 && row.element()->GetOffsetHeight() > 0.0F; }));
	const auto step = [&app] { app.shell().step(milliseconds(0)); };

	display.select({part});
	step();
	click(*points()[1]);
	CHECK(display.selection().empty());
	CHECK(curve.selection().size() == 1);
	display.select({part});
	step();
	CHECK(curve.selection().empty());

	display.setRange(ui::RangeSelection{0, 48000, {midi}});
	step();
	click(*points()[2]);
	CHECK(!display.range().has_value());
	CHECK(curve.selection().size() == 1);
	display.setRange(ui::RangeSelection{0, 48000, {midi}});
	step();
	CHECK(curve.selection().empty());

	click(*signatures()[0]);
	REQUIRE(!row.selection().empty());
	click(*points()[1]);
	CHECK(row.selection().empty());
	CHECK(curve.selection().size() == 1);
	click(*signatures()[1]); // the other one, as two clicks on one soon after each other open it
	CHECK(curve.selection().empty());

	// While the track is locked nothing goes, and the display says why.
	app.call("track.set", {{"track", tempo}, {"lock", true}});
	curve.selectAll();
	app.ui().key(std::nullopt, "Delete");
	const Rml::Element* refusal = curve.element()->GetOwnerDocument()->GetElementById("edit-refused");
	REQUIRE(refusal != nullptr);
	REQUIRE(app.waitUntil(
		[refusal] { return refusal->GetAttribute<Rml::String>("text", "").find("locked") != Rml::String::npos; }));
	CHECK(events().size() == 3);

	// A lane that goes keeps none selected.
	app.call("track.remove", {{"track", tempo}});
	REQUIRE(app.waitUntil([&curve] { return curve.element()->IsClassSet("hidden"); }));
	CHECK(curve.selection().empty());
}

TEST_CASE("the tempo track editor says why a typed edit was refused and shows the project's values again", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	const uint64_t tempo = app.call("track.add", {{"type", "tempo"}}).at("track").at("id").get<uint64_t>();
	const uint64_t signature = app.call("track.add", {{"type", "signature"}}).at("track").at("id").get<uint64_t>();
	app.call("project.set", {{"tempoTrackActive", true}});
	app.call("tempo.add", {{"position", 8 * g_quarter}, {"bpm", 90.0}, {"ramp", true}});
	// Locked before the editor opens, so that no answer still on its way could put a field back.
	app.call("track.set", {{"track", tempo}, {"lock", true}});
	app.call("track.set", {{"track", signature}, {"lock", true}});
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	Rml::ElementDocument& document = editorDocument(app);
	const auto found = [&document](const char* selector)
	{
		Rml::ElementList elements;
		document.QuerySelectorAll(elements, selector);
		return elements;
	};
	REQUIRE(app.waitUntil([&found] { return found(".tempo-point").size() == 2; }));
	app.ui().click(window, centre(*found(".tempo-point")[1]), ui::MouseButton::Left, 1, {});
	auto* value = dynamic_cast<Rml::ElementFormControl*>(document.GetElementById("tempo-value"));
	auto* type = dynamic_cast<Rml::ElementFormControlSelect*>(document.GetElementById("tempo-ramp"));
	REQUIRE(value != nullptr);
	REQUIRE(type != nullptr);
	REQUIRE(app.waitUntil([value] { return value->GetValue() == "90.000"; }));

	Rml::Element* refusal = document.GetElementById("edit-refused");
	REQUIRE(refusal != nullptr);
	const auto refused = [refusal]
	{ return refusal->GetAttribute<Rml::String>("text", "").find("locked") != Rml::String::npos; };
	const auto typeInto = [&app, window](const char* selector, const std::string& text)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.ui().key(window, "Mod+A");
		app.ui().text(window, text);
		app.ui().key(window, "Enter");
	};

	typeInto("#tempo-value", "95");
	REQUIRE(app.waitUntil([&] { return refused() && value->GetValue() == "90.000"; }));
	refusal->SetAttribute("text", "");
	type->SetValue("jump");
	REQUIRE(app.waitUntil([&] { return refused() && type->GetValue() == "ramp"; }));
	refusal->SetAttribute("text", "");
	typeInto("#current-tempo", "130");
	REQUIRE(app.waitUntil(refused));

	// So with the time signature typed for an event of the locked signature track.
	refusal->SetAttribute("text", "");
	app.ui().click(window, centre(*found("#signature-area .signature-event")[0]), ui::MouseButton::Left, 1, {});
	auto* meter = dynamic_cast<Rml::ElementFormControl*>(document.GetElementById("signature-value"));
	REQUIRE(meter != nullptr);
	REQUIRE(app.waitUntil([meter] { return meter->GetValue() == "4/4"; }));
	typeInto("#signature-value", "7/8");
	REQUIRE(app.waitUntil([&] { return refused() && meter->GetValue() == "4/4"; }));
}

TEST_CASE("Tap Tempo sets the tempo the taps beat once they stop", "[ui]")
{
	test::UiApp app{{1024, 500}};
	showBar(app);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // RmlUi's time stands still but for advance()
	for (int tap = 0; tap < 4; ++tap)
	{
		if (tap > 0)
			clock->advance(0.6);
		app.ui().click(std::nullopt, {"#transport-bar #tap-tempo", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(milliseconds(0));
	}
	// Meanwhile the tempo field shows the tapped tempo, and the project's is unchanged.
	CHECK(
		app.ui().dom(std::nullopt, "#transport-bar #tempo", 0).at("elements")[0].at("attributes").at("value") == "100");
	CHECK(app.call("project.get").at("fixedTempo") == 120.0);
	clock->advance(2.5);
	const bool set = app.waitUntil([&app] { return app.call("project.get").at("fixedTempo") == 100.0; });
	clock->freeze(false);
	CHECK(set);
}

TEST_CASE("a single tap ends after the tap pause without input, and the transport bar's window draws its end", "[ui]")
{
	test::UiApp app{{1024, 500}};
	showBar(app);
	Rml::Element* button = nullptr;
	for (int i = 0; i < app.main().context().GetNumDocuments() && button == nullptr; ++i)
		button = app.main().context().GetDocument(i)->QuerySelector("#transport-bar #tap-tempo");
	REQUIRE(button != nullptr);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // RmlUi's time stands still but for advance()
	app.ui().click(std::nullopt, {"#transport-bar #tap-tempo", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	// Off the button, whose tooltip would ask for a draw of its own later.
	app.ui().move(std::nullopt, point(512, 450));
	app.shell().step(milliseconds(0));
	const bool tapping = button->IsClassSet("tapping");

	// No input from here on. One tap gives no tempo, so nothing is sent and no answer draws: the end of the tap
	// draws the window itself, in the step the pause ends in.
	clock->advance(1.0);
	app.shell().step(milliseconds(0));
	const bool waiting = button->IsClassSet("tapping");
	const uint64_t frames = app.main().frames();
	clock->advance(1.5); // past the tap pause, two seconds
	app.shell().step(milliseconds(0));
	const bool ended = !button->IsClassSet("tapping");
	const uint64_t endFrames = app.main().frames();
	clock->freeze(false);
	CHECK(tapping);
	CHECK(waiting);
	CHECK(ended);
	CHECK(endFrames == frames + 1);
	CHECK(app.call("project.get").at("fixedTempo") == 120.0);
}

TEST_CASE("Tap Tempo in tempo track mode adds a tempo event at the start of the selected part", "[ui]")
{
	test::UiApp app{{1024, 500}};
	app.setDpRatio(0.8F);
	ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.shell().step(milliseconds(0));
	app.call("track.add", {{"type", "tempo"}});
	app.call("project.set", {{"tempoTrackActive", true}});
	const auto midi = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = app.call("midiPart.add", {{"track", midi}, {"position", 4 * g_quarter}, {"length", g_quarter}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	// The reference manual, p. 1458: in tempo track mode, Automatic inserts at the start of the selected part.
	REQUIRE(app.waitUntil(
		[&]
		{
			display.select({part});
			return display.selectionStart() == 4 * g_quarter;
		}));

	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	for (int tap = 0; tap < 3; ++tap)
	{
		if (tap > 0)
			clock->advance(0.6);
		app.ui().click(std::nullopt, {"#transport-bar #tap-tempo", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(milliseconds(0));
	}
	clock->advance(2.5);
	const bool added = app.waitUntil([&app] { return app.call("project.get").at("tempo").size() == 2; });
	clock->freeze(false);
	REQUIRE(added);
	const Json tempo = app.call("project.get").at("tempo");
	CHECK(tempo[0].at("bpm") == 120.0);
	CHECK(tempo[1].at("position") == 4 * g_quarter);
	CHECK(tempo[1].at("bpm") == 100.0);
}

TEST_CASE("File > Export and File > Import > Tempo Track write and read the tempo track file chosen", "[ui]")
{
	test::UiApp app{{1000, 700}};
	const test::TempDir dir;
	app.appUi().showProject();
	for (const char* command : {"file.exportTempo", "file.importTempo"})
	{
		CHECK(app.ui()
				  .dom(std::nullopt, std::string("#file-menu menuitem[command=\"") + command + "\"]", 0)
				  .at("elements")
				  .size() == 1);
		CHECK(app.keys().canRun(command, app.main(), nullptr));
	}
	app.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 90.0}, {"ramp", false}});
	app.call("signature.add", {{"bar", 1}, {"numerator", 3}, {"denominator", 4}});
	const Json before = app.call("project.get");

	// The file chosen gets the extension .xml if it has none.
	app.keys().run("file.exportTempo", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Save);
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {dir.path() / "song"}));
	app.shell().step(milliseconds(0));
	app.call("project.revision"); // after the export, which the command thread runs first
	REQUIRE(std::filesystem::exists(dir.path() / "song.xml"));

	app.call("project.new");
	app.keys().run("file.importTempo", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Open);
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {dir.path() / "song.xml"}));
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrack").size() == 2; }));
	const Json after = app.call("project.get");
	CHECK(after.at("tempoTrack") == before.at("tempoTrack"));
	CHECK(after.at("signatures") == before.at("signatures"));
}

namespace
{
	// A part on a new linear MIDI track from the project start, seconds long, with a note at each of the times,
	// selected in the project window. At the default 120 BPM a second is two quarters.
	void selectedNotes(test::UiApp& app, ui::EventDisplay& display, const std::vector<double>& times, double seconds)
	{
		const auto track =
			app.call("track.add", {{"type", "midi"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
		const auto part =
			app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", std::llround(seconds * 48000.0)}})
				.at("part")
				.at("id")
				.get<uint64_t>();
		Json notes = Json::array();
		for (const double at : times)
			notes.push_back({{"position", std::llround(at * 2.0 * static_cast<double>(g_quarter))},
				{"length", g_quarter / 8}, {"pitch", 60}, {"velocity", 0.8}});
		app.call("note.add", {{"part", part}, {"notes", notes}});
		REQUIRE(app.waitUntil(
			[&]
			{
				app.ui().key(std::nullopt, "Mod+A");
				return display.selection() == std::vector<uint64_t>{part};
			}));
	}

	void clickButton(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(milliseconds(0));
	}

	size_t elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements").size();
	}

	double firstTempo(test::UiApp& app)
	{
		return app.call("project.get").at("tempoTrack").at(0).at("bpm").get<double>();
	}
}

TEST_CASE(
	"Project > Tempo Track > Tempo Detection detects the tempo of the selected part, which its buttons change", "[ui]")
{
	test::UiApp app{{1000, 700}};
	ui::EventDisplay& display = app.appUi().showProject();
	CHECK(elements(app, "#project-menu menuitem[command=\"tempo.detection\"]") == 1);
	std::vector<double> beats;
	beats.reserve(16);
	for (int i = 0; i < 16; ++i)
		beats.push_back(i * 60.0 / 90.0); // 90 BPM
	selectedNotes(app, display, beats, 10.5);

	app.keys().run("tempo.detection", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return elements(app, "#tempo-detection-dialog") == 1; }));
	clickButton(app, "#tempo-detection-analyze");
	REQUIRE(app.waitUntil([&app] { return std::abs(firstTempo(app) - 90.0) < 0.1; }));
	CHECK(app.call("project.get").at("tempoTrackActive") == true);
	clickButton(app, "#tempo-detection-double");
	REQUIRE(app.waitUntil([&app] { return std::abs(firstTempo(app) - 180.0) < 0.2; }));
	clickButton(app, "#tempo-detection-three-quarters");
	REQUIRE(app.waitUntil([&app] { return std::abs(firstTempo(app) - 135.0) < 0.2; }));
	clickButton(app, "#tempo-detection-analyze");
	REQUIRE(app.waitUntil([&app] { return std::abs(firstTempo(app) - 90.0) < 0.1; }));
	// Offbeat Correction and Smooth Tempo show whether they are on, and switch off again (#812).
	clickButton(app, "#tempo-detection-offbeat");
	clickButton(app, "#tempo-detection-smooth");
	CHECK(elements(app, "#tempo-detection-offbeat.checked") == 1);
	CHECK(elements(app, "#tempo-detection-smooth.checked") == 1);
	clickButton(app, "#tempo-detection-smooth");
	CHECK(elements(app, "#tempo-detection-smooth.checked") == 0);
	clickButton(app, "#tempo-detection-analyze");
	CHECK(elements(app, "#tempo-detection-offbeat.checked") == 0);
	REQUIRE(app.waitUntil([&app] { return std::abs(firstTempo(app) - 90.0) < 0.1; }));
	clickButton(app, "#tempo-detection-reset");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrack").size() == 1; }));
	app.ui().key(std::nullopt, "Escape");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#tempo-detection-dialog") == 0; }));
}

TEST_CASE("Tempo Detection shows the beats first, and a beat dragged elsewhere moves those after it", "[ui]")
{
	test::UiApp app{{1000, 700}};
	ui::EventDisplay& display = app.appUi().showProject();
	// Eighths at 90 BPM, the offbeats as loud: where the beats are is for the listener to say.
	std::vector<double> eighths;
	eighths.reserve(32);
	for (int i = 0; i < 32; ++i)
		eighths.push_back(i * 30.0 / 90.0);
	selectedNotes(app, display, eighths, 10.8);
	const Json before = app.call("project.get").at("tempoTrack");

	app.keys().run("tempo.detection", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return elements(app, ".td-beat") > 10; }));
	CHECK(app.call("project.get").at("tempoTrack") == before);
	CHECK(elements(app, "#tempo-detection-wave .ds-peak") == 32);
	CHECK(elements(app, ".td-beat.kept") == 0);
	const auto box = [&app](size_t beat)
	{ return app.ui().dom(std::nullopt, ".td-beat", 0).at("elements").at(beat).at("box"); };
	const auto x = [&box](size_t beat) { return box(beat).at("x").get<double>(); };
	const double gap = x(4) - x(3);

	// The fourth beat to the offbeat after it.
	const Json grabbed = box(3);
	const auto middle = [&grabbed](const char* at, const char* size)
	{ return static_cast<int>(std::lround(grabbed.at(at).get<double>() + (grabbed.at(size).get<double>() / 2.0))); };
	const int y = middle("y", "height");
	app.ui().drag(std::nullopt, {"", 0, ui::Point{middle("x", "width"), y}},
		{"", 0, ui::Point{middle("x", "width") + static_cast<int>(std::lround(gap / 2.0)), y}});
	REQUIRE(app.waitUntil([&app] { return elements(app, ".td-beat.kept") == 4; }));
	CHECK(std::abs(x(3) - x(2) - (gap * 1.5)) < 2.0);
	CHECK(std::abs(x(4) - x(3) - (gap * 1.5)) < gap * 0.6);
	CHECK(app.call("project.get").at("tempoTrack") == before);

	clickButton(app, "#tempo-detection-apply");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrack").size() > 5; }));
	const Json found = app.call("project.get").at("tempoTrack");
	INFO(found.dump());
	CHECK(std::count_if(found.begin(), found.end(), // the beat before the corrected one is half as long again
			  [](const Json& point) { return std::abs(point.at("bpm").get<double>() - 60.0) < 0.5; }) == 1);
	// Half as many beats, then twice as many: those up to the corrected one stay marked.
	clickButton(app, "#tempo-detection-halve");
	REQUIRE(app.waitUntil([&app] { return elements(app, ".td-beat.kept") == 2; }));
	clickButton(app, "#tempo-detection-double");
	clickButton(app, "#tempo-detection-double");
	REQUIRE(app.waitUntil([&app] { return elements(app, ".td-beat.kept") == 7; }));
	clickButton(app, "#tempo-detection-analyze");
	REQUIRE(app.waitUntil([&app] { return elements(app, ".td-beat.kept") == 0; }));
}

TEST_CASE("MIDI > Functions > Calculate Tempo from MIDI Events calculates the tempo from the selected part", "[ui]")
{
	test::UiApp app{{1000, 700}};
	ui::EventDisplay& display = app.appUi().showProject();
	CHECK(elements(app, "#midi-menu menuitem[command=\"midi.calculateTempo\"]") == 1);
	// Quarters at 100 BPM from 1.8 seconds, 3.6 quarters at 120 BPM: nearest to bar 2.
	std::vector<double> taps;
	taps.reserve(8);
	for (int i = 0; i < 8; ++i)
		taps.push_back(1.8 + (i * 0.6));
	selectedNotes(app, display, taps, 8.0);
	if (GENERATE(false, true))
	{
		// The part stays selected on a track that a folded folder hides (#2910).
		const std::vector<uint64_t> selection = display.selection();
		app.call("track.add", {{"type", "folder"}, {"tracks", {app.call("project.get").at("tracks").at(0).at("id")}}});
		REQUIRE(app.waitUntil([&display] { return display.laneTracks().size() == 2; }));
		app.keys().run("track.foldAll", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&display] { return display.laneTracks().size() == 1; }));
		REQUIRE(display.selection() == selection);
	}

	app.keys().run("midi.calculateTempo", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return elements(app, "#calculate-tempo-dialog") == 1; }));
	clickButton(app, "#calculate-tempo-bar-start");
	clickButton(app, "#calculate-tempo-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tempoTrack").size() == 8; }));
	const Json tempo = app.call("project.get").at("tempoTrack");
	CHECK(tempo[0].at("bpm").get<double>() == Approx(60.0 * 4 / 1.8)); // bar 1 lasts until the first note
	CHECK(tempo[1].at("position") == 4 * g_quarter);
	CHECK(tempo[1].at("bpm").get<double>() == Approx(100.0));
	CHECK(elements(app, "#calculate-tempo-dialog") == 0);
}
