// SPDX-License-Identifier: GPL-3.0-or-later
// The key editor's marker lines (#2727, docs/features/key-editor.md, reference manual pp. 422, 425-426), driven with
// ui::Automation as MCP's UI tools drive it: a line at each marker behind the notes and across the controller lanes,
// the user setting ui.markerLines, and the mouse input that still reaches the notes and the lanes.
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/midieditor.h"
#include "uiapp.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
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
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;

	// A MIDI track with a one-bar part at the project start, open in the editor window, and a project with two
	// marker tracks: the first has a position marker at the first quarter and a cycle marker from the second to the
	// third, the second, which is active, a position marker in the middle of the last quarter.
	struct Fixture
	{
		Fixture() : app(ui::Size{1200, 800})
		{
			track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "Keys"}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			for (const char* editor : {"window", "lower"}) // the note display then spans just the parts
				app.call("editor.set", {{"editor", editor}, {"showPartBorders", false}});
			app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
			window = app.appUi().editorWindowId();
			REQUIRE(app.waitUntil([&] { return elements(".editor-part").size() == 1; }));
		}

		void addMarkers()
		{
			first = app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
			app.call("marker.add", {{"position", g_quarter}});
			app.call("marker.add", {{"type", "cycle"}, {"position", 2 * g_quarter}, {"end", 3 * g_quarter}});
			second = app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
			app.call("marker.add", {{"position", 7 * g_quarter / 2}});
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		static bool hasClass(const Json& element, const std::string& name)
		{
			const Json names = element.value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		// Where the lines of a layer are, as a fraction of the box that spans the time axis, from its left; those that
		// the time axis leaves out don't count.
		std::vector<double> lines(const std::string& lineSelector, const std::string& spanSelector)
		{
			const Json span = box(spanSelector);
			std::vector<double> found;
			for (const Json& line : elements(lineSelector))
				if (!hasClass(line, "off"))
					found.push_back((line.at("box").at("x").get<double>() - span.at("x").get<double>()) /
						span.at("width").get<double>());
			std::sort(found.begin(), found.end());
			return found;
		}

		std::vector<double> noteLines() { return lines(".key-editor-marker-line", ".key-editor-grid"); }

		std::vector<double> laneLines(int lane) { return this->lines(area(lane) + " .lane-marker-line", area(lane)); }

		static std::string area(int lane) { return ".controller-lane-area[lane=\"" + std::to_string(lane) + "\"]"; }

		// Waits until the lines are at the fractions of the time axis.
		bool linesAt(const std::vector<double>& expected)
		{
			const auto same = [&expected](const std::vector<double>& found)
			{
				return found.size() == expected.size() &&
					std::equal(found.begin(), found.end(), expected.begin(),
						[](double a, double b) { return std::abs(a - b) < 0.004; });
			};
			const bool shown = app.waitUntil([&] { return same(noteLines()) && same(laneLines(0)); });
			INFO("note display " << Json(noteLines()).dump() << ", lane " << Json(laneLines(0)).dump());
			return shown;
		}

		std::vector<uint64_t> add(const std::vector<std::pair<int64_t, int>>& notes)
		{
			Json items = Json::array();
			for (const auto& [position, pitch] : notes)
				items.push_back({{"position", position}, {"length", g_quarter}, {"pitch", pitch}, {"velocity", 0.5}});
			const Json added = app.call("note.add", {{"part", part}, {"notes", items}});
			std::vector<uint64_t> ids;
			for (const Json& note : added.at("notes"))
				ids.push_back(note.at("id").get<uint64_t>());
			REQUIRE(app.waitUntil([&] { return elements(".key-note").size() == ids.size(); }));
			REQUIRE(
				app.waitUntil([&] { return app.appUi().editorWindow()->keyEditor()->scrollToPitch(notes[0].second); }));
			app.shell().step(std::chrono::milliseconds(0));
			return ids;
		}

		static std::string noteSelector(uint64_t id) { return ".key-note[note=\"" + std::to_string(id) + "\"]"; }

		std::vector<uint64_t> selection()
		{
			std::vector<uint64_t> notes;
			const Json view = app.call("editor.get", {{"editor", "window"}});
			for (const Json& selected : view.at("selection"))
				notes.push_back(selected.at("note").get<uint64_t>());
			return notes;
		}

		Json markers() { return app.call("project.get").at("markers"); }

		test::UiApp app;
		std::optional<ui::WindowId> window;
		uint64_t track = 0;
		uint64_t part = 0;
		uint64_t first = 0;
		uint64_t second = 0;
	};
}

TEST_CASE("the key editor shows marker lines of the active marker track, every marker track or none", "[ui]")
{
	Fixture f;
	CHECK(f.elements(".key-editor-marker-line").empty()); // no markers yet
	f.addMarkers();

	// The active marker track's: the second's one position marker, three quarters and a half across.
	REQUIRE(f.linesAt({7.0 / 8.0}));
	// Cycle markers have a line at their start and their end.
	f.app.call("marker.activateTrack", {{"track", f.first}});
	REQUIRE(f.linesAt({0.25, 0.5, 0.75}));

	// The user setting shows every marker track's, or none, at once.
	f.app.call("settings.set", {{"key", "ui.markerLines"}, {"value", "all"}});
	REQUIRE(f.linesAt({0.25, 0.5, 0.75, 7.0 / 8.0}));
	f.app.call("settings.set", {{"key", "ui.markerLines"}, {"value", "off"}});
	REQUIRE(f.linesAt({}));
	f.app.call("settings.set", {{"key", "ui.markerLines"}, {"value", "active"}});
	REQUIRE(f.linesAt({0.25, 0.5, 0.75}));
}

TEST_CASE("the key editor's marker lines follow changes of the markers and of the project", "[ui]")
{
	Fixture f;
	f.addMarkers();
	f.app.call("marker.activateTrack", {{"track", f.first}});
	REQUIRE(f.linesAt({0.25, 0.5, 0.75}));

	// A marker moved, then one removed, then one added, and the undo of each.
	Json position;
	for (const Json& marker : f.markers())
		if (marker.at("track") == f.first && marker.at("type") == "position")
			position = marker.at("id");
	f.app.call("marker.set", {{"marker", position}, {"position", g_quarter / 2}});
	REQUIRE(f.linesAt({0.125, 0.5, 0.75}));
	f.app.call("marker.remove", {{"markers", {position}}});
	REQUIRE(f.linesAt({0.5, 0.75}));
	f.app.call("marker.add", {{"position", 3 * g_quarter}, {"track", f.first}});
	REQUIRE(f.linesAt({0.5, 0.75, 0.75}));
	f.app.call("history.undo");
	f.app.call("history.undo");
	REQUIRE(f.linesAt({0.125, 0.5, 0.75}));

	f.app.call("history.undo");
	REQUIRE(f.linesAt({0.25, 0.5, 0.75}));
}

TEST_CASE("the marker lines stay with the notes at other zoom levels and across the controller lanes", "[ui]")
{
	Fixture f;
	f.first = f.app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	for (const int64_t at : {g_quarter / 2, 2 * g_quarter, 5 * g_quarter / 2})
		f.app.call("marker.add", {{"position", at}});
	const std::vector<uint64_t> ids = f.add({{2 * g_quarter, 62}, {5 * g_quarter / 2, 64}});
	REQUIRE(f.linesAt({0.125, 0.5, 0.625}));
	const auto aligned = [&](const std::vector<double>& expected)
	{
		const auto same = [&](const std::vector<double>& found)
		{
			return found.size() == expected.size() &&
				std::equal(found.begin(), found.end(), expected.begin(),
					[](double a, double b) { return std::abs(a - b) < 0.004; });
		};
		return f.app.waitUntil([&] { return same(f.noteLines()) && same(f.laneLines(0)); });
	};

	// Each line is at the start of the note at its marker, in the note display and on the Velocity lane.
	const auto edge = [&](uint64_t note, const std::string& selector)
	{ return f.box(selector).at("x").get<double>() - f.box(Fixture::noteSelector(note)).at("x").get<double>(); };
	CHECK(std::abs(edge(ids[0], ".key-editor-marker-line:nth-child(2)")) <= 1.5);
	CHECK(std::abs(f.box(".controller-lane-area[lane=\"0\"] .controller-bar[note=\"" + std::to_string(ids[0]) + "\"]")
					   .at("x")
					   .get<double>() -
			  f.box(Fixture::area(0) + " .lane-marker-line:nth-child(2)").at("x").get<double>()) <= 1.5);

	// A click with the zoom tool zooms in around the middle: the window is from the quarter to the third quarter. The
	// line at the half quarter lies outside, the others move with the notes.
	f.app.ui().click(f.window, ui::Target{".key-tool[key-tool=zoom]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	const Json grid = f.box(".key-editor-grid");
	f.app.ui().click(f.window,
		ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(grid.at("x").get<double>() + (grid.at("width").get<double>() / 2))),
				static_cast<int>(std::lround(grid.at("y").get<double>() + (grid.at("height").get<double>() / 2)))}},
		ui::MouseButton::Left, 1, {});
	REQUIRE(aligned({0.5, 0.75})); // quarters 2 and 2.5 of the window from 1 to 3
	CHECK(f.elements(".key-editor-marker-line").size() == 3);
	CHECK(std::abs(edge(ids[0], ".key-editor-marker-line:nth-child(2)")) <= 1.5);
	CHECK(std::abs(edge(ids[1], ".key-editor-marker-line:nth-child(3)")) <= 1.5);
}

TEST_CASE("the mouse reaches the notes and the controller lanes through the marker lines", "[ui]")
{
	Fixture f;
	f.first = f.app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	f.app.call("marker.add", {{"position", g_quarter}});
	const std::vector<uint64_t> ids = f.add({{0, 60}, {g_quarter, 64}});
	REQUIRE(f.linesAt({0.25}));

	// A click on the line's pixel in the middle of the note that starts there selects it.
	const Json line = f.box(".key-editor-marker-line");
	const Json note = f.box(Fixture::noteSelector(ids[1]));
	const auto x = static_cast<int>(std::ceil(line.at("x").get<double>()));
	f.app.ui().click(f.window,
		ui::Target{"", 0,
			ui::Point{
				x, static_cast<int>(std::lround(note.at("y").get<double>() + (note.at("height").get<double>() / 2)))}},
		ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[1]}; }));

	// A drag on the velocity bar of that note, on the line's pixel, changes the velocity.
	const Json lane = f.box(Fixture::area(0));
	const auto bottom = [&](double value)
	{
		return ui::Target{"", 0,
			ui::Point{x,
				static_cast<int>(
					std::lround(lane.at("y").get<double>() + ((1.0 - value) * lane.at("height").get<double>())))}};
	};
	f.app.ui().drag(f.window, bottom(0.25), bottom(0.5));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto velocity = [&]
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts").at(0).at("notes"))
			if (each.at("id") == ids[1])
				return each.at("velocity").get<double>();
		return 0.0;
	};
	REQUIRE(f.app.waitUntil([&] { return velocity() > 0.7; }));
	CHECK(velocity() == Approx(0.75).margin(0.03));
}

TEST_CASE("the drum editor shows the marker lines too", "[ui]")
{
	Fixture f;
	f.addMarkers();
	f.app.call("editor.set", {{"editor", "window"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.appUi().editorWindow()->keyEditor() != nullptr &&
				f.app.appUi().editorWindow()->keyEditor()->drum();
		}));
	REQUIRE(f.linesAt({7.0 / 8.0}));
}

TEST_CASE("the in-place editor shows the marker lines on the project window's timeline", "[ui]")
{
	test::UiApp app{ui::Size{1200, 800}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	app.call("midiPart.add", {{"track", track}, {"position", g_bar}, {"length", g_bar}, {"name", "Keys"}});
	app.call("track.add", {{"type", "marker"}});
	app.call("marker.add", {{"position", g_bar + g_quarter}});
	app.call("editor.inPlace", {{"tracks", {track}}, {"open", true}});
	const std::string editor = ".in-place-editor[track=\"" + std::to_string(track) + "\"]";
	const auto elements = [&](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	// The line at the marker where the event display's timeline has it.
	const auto timelineX = [&](int64_t ticks)
	{
		const double seconds = display.time().tempo.toSecondsExact(static_cast<double>(ticks));
		const ui::TimelineView& shown = display.view();
		return elements(".event-area").at(0).at("box").at("x").get<double>() + ((seconds - shown.start) / shown.scale);
	};
	REQUIRE(app.waitUntil([&] { return elements(editor + " .key-editor-marker-line").size() == 1; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json lines = elements(editor + " .key-editor-marker-line");
			return lines.size() == 1 &&
				std::abs(lines.at(0).at("box").at("x").get<double>() - timelineX(g_bar + g_quarter)) <= 1.5;
		}));
}

TEST_CASE("the key editor leaves out the marker lines of marker tracks hidden in the Visibility tab", "[ui]")
{
	Fixture f;
	f.addMarkers();
	f.app.call("marker.activateTrack", {{"track", f.first}});
	f.app.call("settings.set", {{"key", "ui.markerLines"}, {"value", "all"}});
	REQUIRE(f.linesAt({0.25, 0.5, 0.75, 7.0 / 8.0}));

	// Hiding the first marker track takes its lines away at once, with no edit, in every mode; showing it brings
	// them back.
	f.app.call("trackVisibility.set", {{"hidden", {f.first}}});
	REQUIRE(f.linesAt({7.0 / 8.0}));
	f.app.call("settings.set", {{"key", "ui.markerLines"}, {"value", "active"}}); // the hidden track is the active one
	REQUIRE(f.linesAt({}));
	f.app.call("trackVisibility.set", {{"hidden", Json::array()}});
	REQUIRE(f.linesAt({0.25, 0.5, 0.75}));

	// A track hidden before the editor reads the project is left out too, and the drum editor and the in-place editor
	// show the same.
	f.app.call("trackVisibility.set", {{"hidden", {f.second}}});
	f.app.call("settings.set", {{"key", "ui.markerLines"}, {"value", "all"}});
	REQUIRE(f.linesAt({0.25, 0.5, 0.75}));
	f.app.call("editor.set", {{"editor", "window"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow()->keyEditor()->drum(); }));
	REQUIRE(f.linesAt({0.25, 0.5, 0.75}));
	f.app.call("trackVisibility.set", {{"hidden", Json::array()}});
	REQUIRE(f.linesAt({0.25, 0.5, 0.75, 7.0 / 8.0}));
}

TEST_CASE("the in-place editor leaves out the marker lines of hidden marker tracks", "[ui]")
{
	test::UiApp app{ui::Size{1200, 800}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	app.call("midiPart.add", {{"track", track}, {"position", g_bar}, {"length", g_bar}, {"name", "Keys"}});
	const uint64_t markerTrack = app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	app.call("marker.add", {{"position", g_bar + g_quarter}});
	app.call("editor.inPlace", {{"tracks", {track}}, {"open", true}});
	const std::string editor = ".in-place-editor[track=\"" + std::to_string(track) + "\"]";
	const auto lines = [&]
	{ return app.ui().dom(std::nullopt, editor + " .key-editor-marker-line", 0).at("elements"); };
	REQUIRE(app.waitUntil([&] { return lines().size() == 1; }));
	app.call("trackVisibility.set", {{"hidden", {markerTrack}}});
	REQUIRE(app.waitUntil([&] { return lines().empty(); }));
	// A view change of the in-place editor shows the display's project again: the lines stay away.
	const std::string name = "inPlace:" + std::to_string(track);
	const auto changeView = [&](size_t count)
	{
		Json laneList = Json::array({{{"type", "velocity"}}});
		if (count == 2)
			laneList.push_back({{"type", "controller"}, {"number", 1}});
		app.call("editor.set", {{"editor", name}, {"lanes", laneList}});
		REQUIRE(app.waitUntil([&]
			{ return app.ui().dom(std::nullopt, editor + " .controller-lane", 0).at("elements").size() == count; }));
	};
	changeView(2);
	REQUIRE(lines().empty());
	app.call("trackVisibility.set", {{"hidden", Json::array()}});
	REQUIRE(app.waitUntil([&] { return lines().size() == 1; }));
	changeView(1);
	REQUIRE(lines().size() == 1);
}
