// SPDX-License-Identifier: GPL-3.0-or-later
// The time axis of the key, drum and list editors, driven with ui::Automation as MCP's UI tools drive it: the lines of
// bars, beats and the grid (#2895), the ruler with the locators (#2883), the project cursor with Auto-Scroll (#2880)
// and Show Part Borders (#2900). docs/features/key-editor.md describes them.
#include "engine/metronome/clicks.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/editorgrid.h"
#include "ui/eventdisplay.h"
#include "ui/midieditor.h"
#include "ui/timeformat.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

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
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;
	constexpr int64_t g_beatSamples = 24000; // at 120 BPM and 48 kHz

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// A MIDI track with a part of two bars at the project start, open in the editor window as the content. A test whose
	// layout depends on the window's width, such as the drum editor's toolbar wrapping into another row, asks for a
	// window that every CI monitor fits: 1024 x 684 dp, the smallest of them (#1078).
	struct Fixture
	{
		explicit Fixture(const std::string& content = "key", bool borders = false, ui::Size size = {1200, 800})
			: app(size)
		{
			track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			part =
				app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 2 * g_bar}, {"name", "Tune"}})
					.at("part")
					.at("id")
					.get<uint64_t>();
			open(content);
			if (!borders)
				app.call("editor.set", {{"editor", "window"}, {"showPartBorders", false}});
			REQUIRE(app.waitUntil([&] { return checked("#editor-part-borders") == (borders && content != "list"); }));
		}

		void open(const std::string& content)
		{
			app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}, {"content", content}});
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
			window = app.appUi().editorWindowId();
			const std::string shown = content == "list" ? ".list-editor .list-ruler" : ".key-editor .editor-part";
			REQUIRE(app.waitUntil([&] { return elements(shown).size() == 1; }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }
		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }
		double number(const std::string& selector, const char* side) { return box(selector).at(side).get<double>(); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json names = elements(selector).at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		bool checked(const std::string& selector) { return has(selector, "checked"); }
		Json transport() { return app.call("transport.get"); }

		Rml::Element* element(const std::string& selector)
		{
			Rml::Context& context = app.shell().find(app.appUi().editorWindowId())->context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (Rml::Element* found = context.GetDocument(i)->QuerySelector(selector))
					return found;
			return nullptr;
		}

		// Where the lines of the canvas are, in pixels of the window.
		std::vector<double> lines(const std::string& selector, size_t lane = 0)
		{
			const auto* canvas = dynamic_cast<ui::EventLanes*>(element(selector));
			REQUIRE(canvas != nullptr);
			const Json place = box(selector);
			const double from = std::stod(canvas->GetAttribute<Rml::String>("start", ""));
			const double to = std::stod(canvas->GetAttribute<Rml::String>("end", ""));
			std::vector<double> found;
			if (canvas->lanes().empty())
				return found;
			for (const ui::TimeSpan& line : canvas->lanes().at(lane).events)
				found.push_back(place.at("x").get<double>() +
					((line.start - from) / (to - from) * place.at("width").get<double>()));
			return found;
		}

		// Whether a line of the kind (bars, beats or steps) is at the note's start, in the note display and the lane.
		bool lineAt(const std::string& kind, uint64_t note)
		{
			const double x = number(".key-note[note=\"" + std::to_string(note) + "\"]", "x");
			const auto near = [x](double line) { return std::abs(line - x) <= 1.5; };
			const std::vector<double> shown = lines(".key-editor-grid .grid-" + kind);
			const std::vector<double> inLane = lines(".controller-lane-area .grid-" + kind);
			return std::any_of(shown.begin(), shown.end(), near) && std::any_of(inLane.begin(), inLane.end(), near);
		}

		std::vector<uint64_t> add(const std::vector<int64_t>& positions, int pitch = 60)
		{
			Json items = Json::array();
			for (const int64_t position : positions)
				items.push_back(
					{{"position", position}, {"length", g_quarter / 4}, {"pitch", pitch}, {"velocity", 0.5}});
			std::vector<uint64_t> ids;
			const Json added = app.call("note.add", {{"part", part}, {"notes", items}});
			for (const Json& note : added.at("notes"))
				ids.push_back(note.at("id").get<uint64_t>());
			const size_t count = partJson().at("notes").size();
			REQUIRE(app.waitUntil([&] { return elements(".key-note").size() == count; }));
			step();
			return ids;
		}

		void step() { app.shell().step(std::chrono::milliseconds(0)); }

		// The ticks that the ruler shows, and a point in it: at ticks, in its upper (0.25) or lower (0.75) half.
		std::pair<double, double> shown()
		{
			const Json attributes = elements(".key-editor-ruler ruler").at(0).at("attributes");
			return {std::stod(attributes.at("start").get<std::string>()) * g_quarter,
				std::stod(attributes.at("end").get<std::string>()) * g_quarter};
		}

		ui::Target point(const std::string& selector, double ticks, double down)
		{
			const auto [from, to] = shown();
			const Json place = box(selector);
			const double x =
				place.at("x").get<double>() + ((ticks - from) / (to - from) * place.at("width").get<double>());
			const double y = place.at("y").get<double>() + (down * place.at("height").get<double>());
			return {"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::floor(y))}};
		}

		ui::Target ruler(double ticks, double down) { return point(".key-editor-ruler", ticks, down); }
		// Where the ticks are across the window, on the ruler's axis.
		int across(double ticks) { return ruler(ticks, 0.5).point.value_or(ui::Point{}).x; }

		void click(const ui::Target& target, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Left, 1, modifiers);
			step();
		}

		void drag(const ui::Target& from, const ui::Target& to)
		{
			app.ui().drag(window, from, to);
			step();
		}

		// Drags from the ticks in the ruler's lower half down by the pixels, which zooms in, or up, which zooms out.
		void dragDown(double ticks, int pixels)
		{
			const ui::Target from = ruler(ticks, 0.75);
			ui::Point to = from.point.value_or(ui::Point{});
			to.y += pixels;
			drag(from, {"", 0, to});
		}

		// Runs a command on the editor, as a menu bar's item does.
		void run(const std::string& command)
		{
			ui::Window* shownIn = window ? app.shell().find(*window) : nullptr;
			REQUIRE(shownIn != nullptr);
			app.keys().run(command, Json::object(), *shownIn, element("[focuszone=keyEditor]"));
			step();
		}

		// Zooms the note display in by 2 around the ticks, with the zoom tool.
		void zoomIn(double ticks)
		{
			const auto [from, to] = shown();
			click(of(".key-tool[key-tool=zoom]"));
			click(point(".key-editor-body .key-editor-grid", ticks, 0.5));
			REQUIRE(app.waitUntil([&, before = to - from] { return shown().second - shown().first < before; }));
			click(of(".key-tool[key-tool=objectSelection]"));
		}

		// Switches the project's Snap on and waits until the editor has read it: a click in the ruler's lower half then
		// sets the cursor to a line of the grid.
		void snapOn()
		{
			app.call("snap.set", {{"on", true}});
			REQUIRE(app.waitUntil(
				[&]
				{
					click(ruler(1.04 * g_quarter, 0.75));
					return transport().at("position") == g_beatSamples;
				}));
		}

		void locators(int64_t left, int64_t right)
		{
			app.call("transport.set", {{"left", left}, {"right", right}});
			step();
		}

		// Waits until the transport has the locators, in beats, and the ruler shows them.
		bool locatorsAt(int64_t left, int64_t right)
		{
			const bool reached = app.waitUntil(
				[&]
				{
					const Json now = transport();
					const double x = across(static_cast<double>(left * g_quarter));
					const double end = across(static_cast<double>(right * g_quarter));
					const Json handle = box(".ruler-locator[edge=right]");
					return now.at("left") == left * g_beatSamples && now.at("right") == right * g_beatSamples &&
						std::abs(number(".ruler-locator[edge=left]", "x") - x) <= 1.5 &&
						std::abs(handle.at("x").get<double>() + handle.at("width").get<double>() - end) <= 1.5;
				});
			UNSCOPED_INFO("the locators are at " << transport().at("left") << " and " << transport().at("right"));
			return reached;
		}

		Json partJson()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
					return each;
			return nullptr;
		}

		void play()
		{
			app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
			app.call("audio.start");
			app.call("transport.play");
		}

		void stop()
		{
			app.call("transport.stop");
			app.call("audio.stop");
		}

		test::UiApp app;
		std::optional<ui::WindowId> window;
		uint64_t track = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("an editor's grid has lines at bars, beats and grid steps, none closer than the minimum", "[unit]")
{
	// A 7/8 bar, then 4/4, with a grid of quarters: it counts from each bar's start.
	const time::SignatureMap signatures({{0, {7, 8}}, {1, {4, 4}}});
	const int64_t second = 7 * g_quarter / 2;
	const std::vector<time::Ticks> steps = {g_quarter};
	const int64_t end = second + g_bar;
	ui::EditorGrid grid = ui::editorGrid(signatures, 0, end, nullptr, steps, 0.0);
	CHECK(grid.bars == std::vector<time::Ticks>{0, second, end});
	CHECK(grid.beats ==
		std::vector<time::Ticks>{g_quarter / 2, g_quarter, 3 * g_quarter / 2, 2 * g_quarter, 5 * g_quarter / 2,
			3 * g_quarter, second + g_quarter, second + (2 * g_quarter), second + (3 * g_quarter)});
	CHECK(grid.steps.at(0).empty()); // every step is on a beat
	CHECK(ui::nearestGridLine(signatures, 3.1 * g_quarter, g_quarter) == 3 * g_quarter);
	CHECK(ui::nearestGridLine(signatures, 3.3 * g_quarter, g_quarter) == second);
	CHECK(ui::gridLineBefore(signatures, 3.4 * g_quarter, g_quarter) == 3 * g_quarter);
	CHECK(ui::gridLineBefore(signatures, static_cast<double>(second), g_quarter) == second);
	CHECK(ui::nextGridLine(signatures, 2 * g_quarter, g_quarter) == 3 * g_quarter);
	CHECK(ui::nextGridLine(signatures, 3 * g_quarter, g_quarter) == second);
	CHECK(ui::nextGridLine(signatures, second, g_quarter) == second + g_quarter);

	// Eighths are too close where quarters are not: the 7/8 bar has no beats, but its quarters.
	const double eighth = static_cast<double>(g_quarter) / 2 / static_cast<double>(end);
	grid = ui::editorGrid(signatures, 0, end, nullptr, steps, eighth * 1.5);
	CHECK(
		grid.beats == std::vector<time::Ticks>{second + g_quarter, second + (2 * g_quarter), second + (3 * g_quarter)});
	CHECK(grid.steps.at(0) == std::vector<time::Ticks>{g_quarter, 2 * g_quarter, 3 * g_quarter});

	// Zoomed far out, only every so many bars are left.
	grid = ui::editorGrid(time::SignatureMap(), 0, 100 * g_bar, nullptr, steps, 0.02);
	CHECK(grid.bars.size() == 51);
	CHECK(grid.bars.at(1) == 2 * g_bar);
	CHECK(grid.beats.empty());
	// The same ones in a stretch that starts a bar later, or in the middle of a bar.
	for (const int64_t from : {g_bar, 3 * g_bar / 2})
	{
		grid = ui::editorGrid(time::SignatureMap(), from, from + (100 * g_bar), nullptr, steps, 0.02);
		CHECK(grid.bars.size() == 50);
		CHECK(
			std::all_of(grid.bars.begin(), grid.bars.end(), [](time::Ticks line) { return line % (2 * g_bar) == 0; }));
	}

	// Only what is in view, also inside a bar.
	grid = ui::editorGrid(time::SignatureMap(), g_quarter + 1, 3 * g_quarter, nullptr, {g_quarter / 2}, 0.0);
	CHECK(grid.bars.empty());
	CHECK(grid.beats == std::vector<time::Ticks>{2 * g_quarter, 3 * g_quarter});
	CHECK(grid.steps.at(0) == std::vector<time::Ticks>{3 * g_quarter / 2, 5 * g_quarter / 2});
}

TEST_CASE("an editor's grid lines on metronome clicks take the accent of the click pattern there", "[unit]")
{
	// Reference manual p. 320: lines on a metronome click take the level of the click pattern's accent there. Bar 2 has
	// an own pattern with a muted second click: its line stays plain.
	const time::SignatureMap signatures({{0, {4, 4}}, {1, {4, 4}, {1, 0, 3, 4}}});
	const time::TempoMap tempo(120.0);
	const engine::metronome::PatternTable defaultPatterns; // no project patterns: the default pattern clicks
	ui::EditorGrid grid = ui::editorGrid(signatures, 0, 2 * g_bar, &tempo, {g_quarter / 4}, 0.0);
	ui::emphasizeEditorGrid(grid, signatures, tempo, 48000.0, defaultPatterns);
	const auto lines = [](const std::vector<time::Ticks>& row)
	{ return std::vector<time::Ticks>(row.begin(), row.end()); };
	CHECK(grid.bars.empty());
	CHECK(grid.beats == std::vector<time::Ticks>{5 * g_quarter});
	CHECK(lines(grid.accents.at(0).at(0)) == std::vector<time::Ticks>{0, 4 * g_quarter, 2 * g_bar});
	CHECK(lines(grid.accents.at(1).at(0)) == std::vector<time::Ticks>{g_quarter, 2 * g_quarter, 3 * g_quarter});
	CHECK(lines(grid.accents.at(2).at(0)) == std::vector<time::Ticks>{6 * g_quarter});
	CHECK(lines(grid.accents.at(3).at(0)) == std::vector<time::Ticks>{7 * g_quarter});
	// The grid's own steps between clicks stay plain.
	REQUIRE(grid.steps.size() == 1);
	CHECK_FALSE(grid.steps.at(0).empty());

	// Rows of their own snaps (the drum editor's Use Snap from Drum Map): a click on a row's line is that row's, and
	// the bars and beats every row shows are on every row.
	const time::SignatureMap eighths({{0, {4, 4}, {1, 2, 3, 4, 1, 2, 3, 4}}});
	ui::EditorGrid rows = ui::editorGrid(eighths, 0, g_bar, &tempo, {g_quarter / 2, g_quarter / 4}, 0.0);
	ui::emphasizeEditorGrid(rows, eighths, tempo, 48000.0, defaultPatterns);
	CHECK(rows.bars.empty());
	CHECK(rows.beats.empty());
	REQUIRE(rows.accents.at(0).size() == 2);
	for (size_t row = 0; row < 2; ++row)
	{
		CHECK(lines(rows.accents.at(0).at(row)) == std::vector<time::Ticks>{0, 2 * g_quarter, 4 * g_quarter});
		CHECK(lines(rows.accents.at(1).at(row)) == std::vector<time::Ticks>{g_quarter / 2, 5 * g_quarter / 2});
		CHECK(lines(rows.accents.at(2).at(row)) == std::vector<time::Ticks>{g_quarter, 3 * g_quarter});
		CHECK(lines(rows.accents.at(3).at(row)) == std::vector<time::Ticks>{3 * g_quarter / 2, 7 * g_quarter / 2});
	}
	CHECK(rows.steps.at(0).empty());
	CHECK(rows.steps.at(1) ==
		std::vector<time::Ticks>{g_quarter / 4, 3 * g_quarter / 4, 5 * g_quarter / 4, 7 * g_quarter / 4,
			9 * g_quarter / 4, 11 * g_quarter / 4, 13 * g_quarter / 4, 15 * g_quarter / 4});
}

TEST_CASE("the key editor's lines are where notes at bars, beats and grid steps are", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({g_quarter / 4, g_quarter, g_bar});
	const auto placed = [&]
	{ return f.lineAt("steps", ids[0]) && f.lineAt("beats", ids[1]) && f.lineAt("bars", ids[2]); };
	REQUIRE(f.app.waitUntil(placed));
	CHECK_FALSE(f.lineAt("bars", ids[1]));
	CHECK_FALSE(f.lineAt("beats", ids[0]));
	CHECK(f.lines(".key-editor-grid .grid-bars").size() == 3);

	// Another grid: an eighth has no line at the second sixteenth.
	f.app.call("quantize.set", {{"settings", {{"grid", "1/8"}}}});
	REQUIRE(f.app.waitUntil([&] { return !f.lineAt("steps", ids[0]); }));
	f.app.call("quantize.set", {{"settings", {{"grid", "1/16"}}}});
	REQUIRE(f.app.waitUntil(placed));

	// Zoomed in and scrolled.
	f.zoomIn(0.0);
	REQUIRE(f.app.waitUntil([&] { return f.lineAt("steps", ids[0]) && f.lineAt("beats", ids[1]); }));
	f.app.ui().wheel(f.window, of(".key-editor-body"), 0.0F, 2.0F, {"shift"});
	f.step();
	CHECK(f.shown().first > 0.0);
	REQUIRE(f.app.waitUntil([&] { return f.lineAt("beats", ids[1]); }));

	// A first bar of three quarters: the note on the fourth is on a bar's line now.
	const uint64_t fourth = f.add({3 * g_quarter}).at(0);
	CHECK_FALSE(f.lineAt("bars", fourth));
	f.app.call("signature.add", {{"bar", 0}, {"numerator", 3}, {"denominator", 4}});
	REQUIRE(f.app.waitUntil([&] { return f.lineAt("bars", fourth); }));
}

TEST_CASE("the key and drum editors' ruler menus turn grid line emphasis from the click pattern on and off", "[ui]")
{
	// Reference manual p. 320: Use Metronome Click Pattern Level for Grid Line Emphasis, the snap setting
	// clickPatternEmphasis, in the key and drum editors' ruler context menus too.
	const std::string content = GENERATE(as<std::string>(), "key", "drum");
	INFO(content);
	Fixture f(content);
	const auto near = [](const std::vector<double>& lines, double expected)
	{
		return std::any_of(
			lines.begin(), lines.end(), [expected](double line) { return std::abs(line - expected) < 1.5; });
	};
	const std::vector<double> bars = f.lines(".key-editor-grid .grid-bars");
	const std::vector<double> beats = f.lines(".key-editor-grid .grid-beats");
	const std::vector<double> laneBars = f.lines(".controller-lane-area .grid-bars");
	const std::vector<double> laneBeats = f.lines(".controller-lane-area .grid-beats");
	REQUIRE(bars.size() == 3);
	REQUIRE(beats.size() == 6);
	REQUIRE(laneBars == bars);
	REQUIRE(laneBeats == beats);
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-1").empty());
	CHECK(f.lines(".controller-lane-area .grid-accents.accent-1").empty());

	// The ruler's arrow button and a right click in the ruler open its menu, with the emphasis item unchecked.
	const std::string item = "#key-ruler-format-menu [click-emphasis]";
	f.click(of(".key-editor-ruler .ruler-format"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(item).at(0).at("visible").get<bool>(); }));
	CHECK_FALSE(f.checked(item));
	f.click(of(item));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("clickPatternEmphasis") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.checked(item); }));

	// The default pattern: bars on accent 1, the other beats on accent 2, no line left plain; the lanes show the same.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.lines(".key-editor-grid .grid-accents.accent-1") == bars &&
				f.lines(".controller-lane-area .grid-accents.accent-1") == laneBars;
		}));
	CHECK(f.lines(".key-editor-grid .grid-bars").empty());
	CHECK(f.lines(".key-editor-grid .grid-beats").empty());
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-2") == beats);
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-3").empty());
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-4").empty());
	CHECK(f.lines(".controller-lane-area .grid-bars").empty());
	CHECK(f.lines(".controller-lane-area .grid-beats").empty());
	CHECK(f.lines(".controller-lane-area .grid-accents.accent-2") == laneBeats);

	// A project pattern with a muted click on beat 2 and accents 3 and 4 on beats 3 and 4: the lines follow the
	// metronome's change while the editor is open.
	f.app.call("metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0, 3, 4}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.lines(".key-editor-grid .grid-accents.accent-1") == bars &&
				f.lines(".key-editor-grid .grid-accents.accent-3").size() == 2 &&
				f.lines(".key-editor-grid .grid-accents.accent-4").size() == 2;
		}));
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-2").empty());
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-3").at(0) == beats.at(1));
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-3").at(1) == beats.at(4));
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-4").at(0) == beats.at(2));
	CHECK(f.lines(".key-editor-grid .grid-accents.accent-4").at(1) == beats.at(5));
	REQUIRE(f.lines(".key-editor-grid .grid-beats").size() == 2);
	CHECK(near(f.lines(".key-editor-grid .grid-beats"), beats.at(0)));
	CHECK(near(f.lines(".key-editor-grid .grid-beats"), beats.at(3)));
	CHECK(f.lines(".controller-lane-area .grid-accents.accent-3").size() == 2);
	CHECK(f.lines(".controller-lane-area .grid-beats").size() == 2);

	// Another client's change shows in the menu and the lines; off again, every line is plain.
	f.app.call("snap.set", {{"clickPatternEmphasis", false}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return !f.checked(item) && f.lines(".key-editor-grid .grid-accents.accent-1").empty() &&
				f.lines(".key-editor-grid .grid-accents.accent-3").empty();
		}));
	CHECK(f.lines(".key-editor-grid .grid-bars") == bars);
	CHECK(f.lines(".key-editor-grid .grid-beats") == beats);
	CHECK(f.lines(".controller-lane-area .grid-accents.accent-3").empty());
	CHECK(f.lines(".controller-lane-area .grid-accents.accent-1").empty());
}

TEST_CASE(
	"the drumstick and the draw tool on the lanes stay on the grid's lines in 7/8 with a grid of quarters", "[ui]")
{
	Fixture f("drum");
	f.app.call("signature.add", {{"bar", 0}, {"numerator", 7}, {"denominator", 8}});
	f.app.call("quantize.set", {{"settings", {{"grid", "1/4"}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	const auto modulation = [&] { return f.elements(".controller-lane-type").at(0).at("text") == "Modulation (CC 1)"; };
	// The signature and the grid come with a read of the project, which can be later than the lane: bar 2 is where 7/8
	// puts it, and no line but the beats' is left, as a quarter is on one.
	const auto onGrid = [&]
	{
		const std::vector<double> bars = f.lines(".key-editor-grid .grid-bars");
		return bars.size() == 3 && std::abs(bars[1] - f.across(3.5 * g_quarter)) <= 1.5 &&
			f.lines(".key-editor-grid .grid-steps").empty();
	};
	REQUIRE(f.app.waitUntil([&] { return modulation() && onGrid(); }));
	const auto positions = [&](const char* kind)
	{
		const Json part = f.partJson();
		std::vector<int64_t> found;
		for (const Json& item : part.at(kind))
			found.push_back(item.at("position").get<int64_t>());
		std::sort(found.begin(), found.end());
		return found;
	};
	const int64_t second = 7 * g_quarter / 2; // bar 2's start
	const std::vector<int64_t> lines = {g_quarter, 2 * g_quarter, 3 * g_quarter, second, second + g_quarter};
	const auto grid = [&](double quarters)
	{ return f.point(".key-editor-body .key-editor-grid", quarters * g_quarter, 0.5); };
	const auto lane = [&](double quarters, double down)
	{ return f.point(".controller-lane-area", quarters * g_quarter, down); };

	f.click(of(".key-tool[key-tool=draw]"));
	f.drag(grid(1.1), grid(5.1));
	REQUIRE(f.app.waitUntil([&] { return positions("notes").size() == lines.size(); }));
	CHECK(positions("notes") == lines);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").empty(); }));

	// With Snap off a step apart from where it was pressed, bar lines or not.
	f.app.ui().drag(f.window, grid(1.1), grid(5.3), {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return positions("notes").size() == 5; }));
	const std::vector<int64_t> unsnapped = positions("notes");
	for (size_t i = 1; i < unsnapped.size(); ++i)
		CHECK(unsnapped[i] - unsnapped[i - 1] == g_quarter);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").empty(); }));

	f.drag(lane(1.1, 0.5), lane(5.1, 0.5));
	REQUIRE(f.app.waitUntil([&] { return !positions("controllers").empty(); }));
	CHECK(positions("controllers") == lines);

	// A click in bar 1's last cell, half a quarter long, leaves the note on bar 2's first beat as it is.
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "velocity"}}}}});
	f.add({3 * g_quarter, second});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-bar").size() == 2; }));
	f.click(lane(3.3, 0.1));
	const auto velocity = [&](size_t note) { return f.partJson().at("notes").at(note).at("velocity").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return velocity(0) > 0.8; }));
	CHECK(velocity(1) == Approx(0.5).margin(1e-4));
}

TEST_CASE("the drum editor's rows have the lines of their sounds' snaps with Use Snap from Drum Map", "[ui]")
{
	Fixture f("drum");
	const Json project = f.app.call("project.get");
	const uint64_t map = f.app.call("drumMap.add", {{"copy", project.at("drumMaps").at(0).at("id")}, {"name", "Kit"}})
							 .at("map")
							 .at("id")
							 .get<uint64_t>();
	f.app.call("drumMap.set",
		{{"map", map}, {"sounds", {{{"pitch", 36}, {"snap", "1/8"}}, {{"pitch", 38}, {"snap", "1/2"}}}}});
	f.app.call("track.set", {{"track", f.track}, {"drumMap", map}});
	const std::string steps = ".key-editor-grid .grid-steps";
	const auto rows = [&] { return dynamic_cast<ui::EventLanes*>(f.element(steps))->lanes(); };
	CHECK(rows().size() == 1);
	f.app.call("editor.set", {{"editor", "window"}, {"gridType", "drumMap"}});
	REQUIRE(f.app.waitUntil([&] { return rows().size() == 128; }));
	// The sounds are in rows by the map's order; the sound's row is as high as the list's.
	const auto row = [&](int pitch)
	{
		const double top = f.number(".key-editor-grid", "y");
		const std::string sound = ".drum-sound[pitch=\"" + std::to_string(pitch) + "\"]";
		return static_cast<size_t>(std::lround((f.number(sound, "y") - top) / f.number(sound, "height")));
	};
	CHECK(rows().at(row(36)).height == Approx(16.0F));
	CHECK(rows().at(row(36)).events.size() == 8); // the eighths between the beats of two bars
	CHECK(rows().at(row(38)).events.empty());     // its halves are on beats
	// The controller lanes keep the quantize grid's sixteenths: three of four are off the beats.
	CHECK(f.lines(".controller-lane-area .grid-steps").size() == 24);
	f.app.call("editor.set", {{"editor", "window"}, {"gridType", "zoom"}});
	REQUIRE(f.app.waitUntil([&] { return rows().size() == 1; }));
}

TEST_CASE("the ruler lies on the notes' axis in the editor's time format, and its lower half locates and zooms", "[ui]")
{
	const std::string content = GENERATE(as<std::string>(), "key", "drum");
	INFO(content);
	Fixture f(content);
	const std::vector<uint64_t> ids = f.add({g_quarter, g_bar});
	const auto aligned = [&](uint64_t id, int64_t ticks)
	{
		// The note's box, or the drum editor's diamond around its start.
		const Json note = f.box(".key-note[note=\"" + std::to_string(id) + "\"]");
		const double x = note.at("x").get<double>() + (content == "drum" ? note.at("width").get<double>() / 2.0 : 0.0);
		return std::abs(x - f.across(static_cast<double>(ticks))) <= 2.0;
	};
	const auto axis = [&]
	{
		return f.number(".key-editor-ruler", "x") == f.number(".key-editor-grid", "x") &&
			f.number(".key-editor-ruler", "width") == f.number(".key-editor-grid", "width") &&
			f.number(".controller-lane-area", "x") == f.number(".key-editor-grid", "x") &&
			f.number(".controller-lane-area", "width") == f.number(".key-editor-grid", "width") &&
			f.number(".controller-lanes-cursor", "x") == f.number(".key-editor-grid", "x") &&
			f.number(".controller-lanes-cursor", "width") == f.number(".key-editor-grid", "width");
	};
	CHECK(axis());
	CHECK(f.shown() == std::pair<double, double>{0.0, 2.0 * g_bar});
	CHECK(aligned(ids[1], g_bar));

	// A click in the lower half locates, snapped to the grid while the project's Snap is on.
	f.snapOn();
	f.app.call("snap.set", {{"on", false}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			f.click(f.ruler(2.1 * g_quarter, 0.75));
			const double beats = f.transport().at("position").get<double>() / g_beatSamples;
			return std::abs(beats - 2.1) < 0.02;
		}));

	// A drag down zooms in, around the press; the notes and the lanes stay on the ruler's axis.
	f.dragDown(g_quarter, 40);
	CHECK(f.shown().second - f.shown().first == Approx(g_bar).margin(2));
	CHECK(aligned(ids[0], g_quarter));
	CHECK(axis());
	f.app.ui().wheel(f.window, of(".key-editor-body"), 0.0F, 3.0F, {"shift"});
	f.step();
	CHECK(aligned(ids[1], g_bar));
	f.dragDown(f.shown().first + g_quarter, -80);
	CHECK(f.shown() == std::pair<double, double>{0.0, 2.0 * g_bar});

	// The bars follow the signature: the ruler labels bar 2 where the note on the fourth quarter starts.
	f.app.call("signature.add", {{"bar", 0}, {"numerator", 3}, {"denominator", 4}});
	const uint64_t second = f.add({3 * g_quarter}).at(0);
	std::vector<ui::RulerMark> marks;
	ui::rulerScaleInQuarters(ui::TimeFormat::BarsBeats, ui::projectTime(f.app.call("project.get")))
		.marks(0.0, 8.0, 1.0, marks);
	const auto bar =
		std::find_if(marks.begin(), marks.end(), [](const ui::RulerMark& mark) { return mark.label == "2"; });
	REQUIRE(bar != marks.end());
	CHECK(bar->position == Approx(3.0));
	CHECK(aligned(second, 3 * g_quarter));

	// The arrow button's and a right click's menu has the formats.
	const auto format = [&]
	{ return f.elements(".key-editor-ruler ruler").at(0).at("attributes").value("format", std::string()); };
	CHECK(format() == "barsBeats");
	for (const char* each : {"seconds", "timecode", "samples", "userFrames", "barsBeats"})
	{
		const std::string item = std::string("#key-ruler-format-menu [ruler-time-format=") + each + "]";
		if (std::string(each) == "seconds")
			f.app.ui().click(f.window, f.ruler(f.shown().first + 1.0, 0.75), ui::MouseButton::Right, 1, {});
		else
			f.click(of(".key-editor-ruler .ruler-format"));
		REQUIRE(f.app.waitUntil([&] { return f.elements(item).at(0).at("visible").get<bool>(); }));
		f.click(of(item));
		REQUIRE(f.app.waitUntil([&] { return format() == each; }));
		CHECK(f.elements(item).at(0).at("attributes").contains("checked"));
	}
}

TEST_CASE("a zoom by a drag in the ruler is one step of the editor's zoom history", "[ui]")
{
	// Reference manual pp. 101, 104.
	const std::string content = GENERATE(as<std::string>(), "key", "drum");
	INFO(content);
	Fixture f(content);
	const std::pair<double, double> whole = f.shown();

	// The only zoom; a click in the ruler is none.
	f.dragDown(g_quarter, 40);
	CHECK(f.shown() != whole);
	f.click(f.ruler(g_quarter, 0.75));
	f.run("zoom.undo");
	CHECK(f.shown() == whole);

	// After another zoom, each goes back and forward by itself.
	f.run("zoom.in");
	const std::pair<double, double> zoomed = f.shown();
	CHECK(zoomed != whole);
	f.dragDown((zoomed.first + zoomed.second) / 2.0, 30);
	const std::pair<double, double> dragged = f.shown();
	CHECK(dragged != zoomed);
	f.run("zoom.undo");
	CHECK(f.shown() == zoomed);
	f.run("zoom.undo");
	CHECK(f.shown() == whole);
	f.run("zoom.redo");
	CHECK(f.shown() == zoomed);
	f.run("zoom.redo");
	CHECK(f.shown() == dragged);

	// A drag leaves nothing to redo.
	f.run("zoom.undo");
	f.dragDown((zoomed.first + zoomed.second) / 2.0, 20);
	const std::pair<double, double> again = f.shown();
	CHECK(again != zoomed);
	f.run("zoom.redo");
	CHECK(f.shown() == again);
	f.run("zoom.undo");
	CHECK(f.shown() == zoomed);
}

TEST_CASE("the ruler's upper half shows and sets the locators and cycle mode", "[ui]")
{
	Fixture f;
	const auto off = [&](const std::string& selector) { return f.has(selector, "off"); };
	CHECK(off(".ruler-locator-range"));
	CHECK(off(".key-editor-locators"));
	f.snapOn();

	// A drag defines the range, whichever way it goes, snapped.
	f.drag(f.ruler(3.03 * g_quarter, 0.25), f.ruler(1.02 * g_quarter, 0.25));
	REQUIRE(f.locatorsAt(1, 3));
	const double beat = f.number(".key-editor-grid", "width") / 8.0;
	const double left = f.number(".key-editor-grid", "x");
	const auto spans = [&](const std::string& selector, double from, double to)
	{
		return !off(selector) && std::abs(f.number(selector, "x") - left - (from * beat)) <= 1.5 &&
			std::abs(f.number(selector, "width") - ((to - from) * beat)) <= 1.5;
	};
	REQUIRE(
		f.app.waitUntil([&] { return spans(".ruler-locator-range", 1, 3) && spans(".key-editor-locators", 1, 3); }));

	// A click inside the range switches cycle mode; a drag there moves the range, not before the project start.
	CHECK_FALSE(f.transport().at("cycle").get<bool>());
	f.click(f.ruler(2 * g_quarter, 0.25));
	REQUIRE(f.app.waitUntil(
		[&] { return f.transport().at("cycle").get<bool>() && f.has(".key-editor-locators", "cycle"); }));
	f.drag(f.ruler(2 * g_quarter, 0.25), f.ruler(4.05 * g_quarter, 0.25));
	REQUIRE(f.locatorsAt(3, 5));
	CHECK(f.transport().at("cycle").get<bool>());
	f.drag(f.ruler(4 * g_quarter, 0.25), f.ruler(0.0, 0.25));
	REQUIRE(f.locatorsAt(0, 2));
	f.click(f.ruler(g_quarter, 0.25));
	REQUIRE(f.app.waitUntil([&] { return !f.transport().at("cycle").get<bool>(); }));

	// A drag of a handle moves that locator, past the other one too: playback skips the range then.
	f.drag(of(".ruler-locator[edge=right]"), f.ruler(6 * g_quarter, 0.25));
	REQUIRE(f.locatorsAt(0, 6));
	f.drag(of(".ruler-locator[edge=left]"), f.ruler(7 * g_quarter, 0.25));
	REQUIRE(f.locatorsAt(7, 6));
	CHECK(f.has(".ruler-locator-range", "reversed"));

	// Ctrl (Cmd) and a click sets the left locator, Alt (Opt) the right one, also inside the range, and both keys both.
	f.click(f.ruler(2 * g_quarter, 0.25), {"ctrl"});
	REQUIRE(f.locatorsAt(2, 6));
	f.click(f.ruler(4 * g_quarter, 0.25), {"alt"});
	REQUIRE(f.locatorsAt(2, 4));
	f.click(f.ruler(5 * g_quarter, 0.25), {"ctrl", "alt"});
	REQUIRE(f.locatorsAt(5, 5));
	CHECK_FALSE(f.transport().at("cycle").get<bool>());

	// They follow the transport, zoom and scroll; the note display shows the range only without the part borders.
	f.locators(4 * g_beatSamples, 8 * g_beatSamples);
	REQUIRE(f.app.waitUntil([&] { return spans(".ruler-locator-range", 4, 8); }));
	f.zoomIn(0.0);
	REQUIRE(f.app.waitUntil([&] { return off(".ruler-locator-range"); }));
	f.app.call("editor.set", {{"editor", "window"}, {"showPartBorders", true}});
	REQUIRE(f.app.waitUntil([&] { return f.checked("#editor-part-borders"); }));
	f.locators(0, g_beatSamples);
	REQUIRE(f.app.waitUntil([&] { return !off(".ruler-locator-range"); }));
	CHECK(off(".key-editor-locators"));
}

TEST_CASE("a press in the ruler's upper half that moves less than 3 dp is a click", "[ui]")
{
	Fixture f;
	const auto slip = [&](double ticks)
	{
		const ui::Target from = f.ruler(ticks, 0.25);
		ui::Point to = from.point.value_or(ui::Point{});
		to.x += 2;
		f.drag(from, {"", 0, to});
	};
	const auto cycles = [&](bool on)
	{ return f.app.waitUntil([&] { return f.has(".ruler-locator-range", "cycle") == on; }); };

	// Without snap: inside the range it switches cycle mode, beside the range and on a handle it does nothing.
	f.locators(2 * g_beatSamples, 4 * g_beatSamples);
	REQUIRE(f.locatorsAt(2, 4));
	slip(3 * g_quarter);
	CHECK(cycles(true));
	CHECK(f.locatorsAt(2, 4));
	slip(6 * g_quarter);
	slip((2 * g_quarter) + (g_quarter / 50.0));
	CHECK(f.locatorsAt(2, 4));
	CHECK(f.transport().at("cycle").get<bool>());

	// With snap too, and a longer drag with both ends at one grid line defines no range.
	f.snapOn();
	slip(6 * g_quarter);
	CHECK(f.locatorsAt(2, 4));
	f.drag(f.ruler(5.92 * g_quarter, 0.25), f.ruler(6.08 * g_quarter, 0.25));
	CHECK(f.locatorsAt(2, 4));
	slip(3 * g_quarter);
	CHECK(cycles(false));
	CHECK(f.locatorsAt(2, 4));
}

TEST_CASE("the independent track loop shows in the key and drum editors' ruler, and its clicks set it", "[ui]")
{
	// #719, reference manual pp. 1142, 1230: the loop in a color of its own in the ruler, which hides the project's
	// locators, Ctrl (Cmd) and a click setting its start and Alt (Opt) and a click its end.
	const std::string content = GENERATE(as<std::string>(), "key", "drum");
	INFO(content);
	Fixture f(content);
	using Range = std::pair<int64_t, int64_t>;
	const auto loop = [&]
	{
		const Json view = f.app.call("editor.get", {{"editor", "window"}});
		return Range{view.at("trackLoopStart").get<int64_t>(), view.at("trackLoopEnd").get<int64_t>()};
	};
	const auto shows = [&](const std::string& selector)
	{ return f.elements(selector).at(0).at("visible").get<bool>(); };
	// Whether the bar spans the quarters from and to of the part, which starts at the project start, as far as they lie
	// in the stretch the ruler shows.
	const auto spans = [&](double from, double to)
	{
		const auto [first, last] = f.shown();
		const double quarter = f.number(".key-editor-grid", "width") * g_quarter / (last - first);
		const double left = f.number(".key-editor-grid", "x");
		return f.has(".ruler-track-loop", "shown") &&
			std::abs(f.number(".ruler-track-loop", "x") - left - ((from - (first / g_quarter)) * quarter)) <= 1.5 &&
			std::abs(f.number(".ruler-track-loop", "width") - ((to - from) * quarter)) <= 1.5;
	};
	const auto transport = [&](const char* side) { return f.transport().at(side).get<int64_t>(); };

	// The loop is off: the ruler has no bar, and its upper half shows the project's locators.
	f.locators(2 * g_beatSamples, 4 * g_beatSamples);
	REQUIRE(f.locatorsAt(2, 4));
	CHECK(f.elements(".ruler-track-loop").size() == 1);
	CHECK(!f.has(".ruler-track-loop", "shown"));
	CHECK(shows(".ruler-locator-range"));
	REQUIRE(f.app.waitUntil([&] { return shows(".key-editor-locators"); }));
	f.snapOn();

	// Turned on without a range, the loop takes the active part's: the bar spans the stretch shown, and the project's
	// locators make way for it (p. 1142).
	f.app.call("editor.set", {{"editor", "window"}, {"trackLoop", true}});
	REQUIRE(f.app.waitUntil([&] { return loop() == Range{0, 2 * g_bar}; }));
	REQUIRE(f.app.waitUntil([&] { return spans(0, 8); }));
	REQUIRE(f.app.waitUntil([&] { return !shows(".ruler-locator-range") && !shows(".ruler-locator[edge=left]"); }));
	// The band across the notes shows the same locators, so it goes with them while the loop is on (p. 1142).
	REQUIRE(f.app.waitUntil([&] { return !shows(".key-editor-locators"); }));

	// Ctrl (Cmd) and a click set its start, Alt (Opt) and a click its end, snapped, and the project's locators stay
	// where they were.
	f.click(f.ruler(2.04 * g_quarter, 0.25), {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return loop() == Range{2 * g_quarter, 2 * g_bar}; }));
	f.click(f.ruler(5.04 * g_quarter, 0.25), {"alt"});
	REQUIRE(f.app.waitUntil([&] { return loop() == Range{2 * g_quarter, 5 * g_quarter}; }));
	REQUIRE(f.app.waitUntil([&] { return spans(2, 5); }));
	CHECK(transport("left") == 2 * g_beatSamples);
	CHECK(transport("right") == 4 * g_beatSamples);

	// A press in the upper half without those keys sets neither the loop nor, its locators hidden, the project's range;
	// a click in the lower half still locates.
	f.drag(f.ruler(g_quarter, 0.25), f.ruler(4 * g_quarter, 0.25));
	CHECK(loop() == Range{2 * g_quarter, 5 * g_quarter});
	CHECK(transport("left") == 2 * g_beatSamples);
	CHECK(transport("right") == 4 * g_beatSamples);
	f.click(f.ruler(3.04 * g_quarter, 0.75));
	REQUIRE(f.app.waitUntil([&] { return transport("position") == 3 * g_beatSamples; }));

	// Zoomed in, the bar shows what of the loop lies in the stretch shown, and nothing where it lies beyond it.
	f.zoomIn(0.0);
	REQUIRE(f.app.waitUntil([&] { return spans(2, 4); }));
	f.app.call(
		"editor.set", {{"editor", "window"}, {"trackLoopStart", 32 * g_quarter}, {"trackLoopEnd", 36 * g_quarter}});
	REQUIRE(f.app.waitUntil([&] { return loop() == Range{32 * g_quarter, 36 * g_quarter}; }));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ruler-track-loop", "shown"); }));

	// Turned off, the bar goes and the project's locators show again, which Ctrl (Cmd) and a click set as before.
	f.app.call("editor.set", {{"editor", "window"}, {"trackLoop", false}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ruler-track-loop", "shown"); }));
	REQUIRE(f.app.waitUntil([&] { return shows(".ruler-locator-range"); }));
	REQUIRE(f.app.waitUntil([&] { return shows(".key-editor-locators"); }));
	f.click(f.ruler(1.04 * g_quarter, 0.25), {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return transport("left") == g_beatSamples; }));
}

TEST_CASE("the independent track loop's start and end show in the key and drum editors' status line", "[ui]")
{
	// #719, reference manual pp. 1142, 1230: below the toolbar, the status line has Track Loop Start and Track Loop End
	// while the loop is on, in the ruler's time format.
	const std::string content = GENERATE(as<std::string>(), "key", "drum");
	INFO(content);
	// CI's monitors are 1024 pixels wide, where the drum editor's toolbar wraps into another row and the lower zone
	// has less room below it: the window is the same everywhere, so that what the rows take is too.
	Fixture f(content, false, {1024, 684});
	const auto line = [&] { return f.elements(".key-editor-status"); };
	const auto text = [&](const char* side)
	{
		const Json found = f.elements(std::string(".key-editor-status .status-field[status=") + side + "]");
		return found.empty() ? std::string() : found.at(0).value("text", "");
	};
	const auto shows = [&] { return !line().empty() && line().at(0).at("visible").get<bool>(); };

	// The line is there, and shows nothing while the loop is off, also with a loop range set.
	REQUIRE(line().size() == 1);
	CHECK(!shows());
	f.app.call(
		"editor.set", {{"editor", "window"}, {"trackLoopStart", 2 * g_quarter}, {"trackLoopEnd", 6 * g_quarter}});
	CHECK(!shows());

	// Turned on, it shows the loop's start and end in the ruler's time format.
	f.app.call("editor.set", {{"editor", "window"}, {"trackLoop", true}, {"timeFormat", "samples"}});
	REQUIRE(f.app.waitUntil([&] { return shows(); }));
	REQUIRE(f.app.waitUntil([&] { return text("loopStart") == "48000" && text("loopEnd") == "144000"; }));

	// Another ruler format changes them, and a moved end follows.
	f.app.call("editor.set", {{"editor", "window"}, {"timeFormat", "barsBeats"}});
	REQUIRE(
		f.app.waitUntil([&] { return text("loopStart") == "0001.03.01.000" && text("loopEnd") == "0002.03.01.000"; }));
	f.app.call("editor.set", {{"editor", "window"}, {"trackLoopEnd", 8 * g_quarter}});
	REQUIRE(f.app.waitUntil([&] { return text("loopEnd") == "0003.01.01.000"; }));

	// Turned off, the status line goes and its fields are emptied.
	f.app.call("editor.set", {{"editor", "window"}, {"trackLoop", false}});
	REQUIRE(f.app.waitUntil([&] { return !shows(); }));
	CHECK(text("loopStart").empty());
	CHECK(text("loopEnd").empty());

	// The lower zone of the project window has a status line of its own, and its document says how that one looks
	// (#719): this one gives up none of the editor's height while the loop is off, and shows below the toolbar with
	// the loop on.
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	f.window = f.app.main().id();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}, {"content", content}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#lower-zone .key-editor-status").size() == 1; }));
	const auto lower = [&] { return f.elements("#lower-zone .key-editor-status"); };
	const auto lowerShows = [&] { return !lower().empty() && lower().at(0).at("visible").get<bool>(); };
	const auto lowerText = [&](const char* side)
	{
		const Json found = f.elements(std::string("#lower-zone .key-editor-status .status-field[status=") + side + "]");
		return found.empty() ? std::string() : found.at(0).value("text", "");
	};
	const auto height = [&](const std::string& selector)
	{ return f.elements(selector).at(0).at("box").at("height").get<double>(); };
	const auto bottom = [&](const std::string& selector)
	{
		const Json found = f.elements(selector).at(0).at("box");
		return found.at("y").get<double>() + found.at("height").get<double>();
	};
	// The room the rows above the note display leave to it and the lanes, from where the note display starts to the
	// editor's end. A row that gave way keeps the box it had, as a hidden element does: in the drum editor the ruler
	// is hidden here already, its toolbar taking three rows, so the rows' own heights don't add up to the room.
	const auto room = [&] { return bottom("#lower-zone .key-editor") - f.number("#lower-zone .key-editor-body", "y"); };
	// Laid out, the line gives up none of the editor's height: the note display and the lanes have all of the room
	// the rows above them leave.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return !lowerShows() && height("#lower-zone .key-editor-body") > 0.0 &&
				height("#lower-zone .controller-lanes") > 0.0;
		}));
	const double withoutLine = height("#lower-zone .key-editor-body") + height("#lower-zone .controller-lanes");
	INFO("off: line " << (lower().empty() ? -1.0 : height("#lower-zone .key-editor-status")));
	CHECK(!lowerShows());
	CHECK(height("#lower-zone .key-editor-status") == 0.0);
	CHECK(std::abs(withoutLine - room()) <= 1.0);

	// On, it has its 20 dp below the toolbar and both of the loop's ends.
	f.app.call("editor.set",
		{{"editor", "lower"}, {"trackLoopStart", 2 * g_quarter}, {"trackLoopEnd", 6 * g_quarter}, {"trackLoop", true},
			{"timeFormat", "samples"}});
	REQUIRE(f.app.waitUntil([&] { return lowerShows(); }));
	REQUIRE(f.app.waitUntil([&] { return lowerText("loopStart") == "48000" && lowerText("loopEnd") == "144000"; }));
	CHECK(height("#lower-zone .key-editor-status") >= 20.0 - 0.5);
	// Its 20 dp come out of the note display's and the lanes' room, which they fill: laid out with the line, nothing
	// of them sticks out below the editor.
	REQUIRE(f.app.waitUntil(
		[&] { return bottom("#lower-zone .controller-lanes") <= bottom("#lower-zone .key-editor") + 0.5; }));
	const double withLine = height("#lower-zone .key-editor-body") + height("#lower-zone .controller-lanes");
	INFO("on: line " << height("#lower-zone .key-editor-status"));
	CHECK(std::abs(withLine - room()) <= 1.0);

	// In a lower zone too low for it the line gives way, as the ruler does (KeyEditor::fitStatusLine): it shows
	// nothing and takes no room while the loop stays on.
	f.app.appUi().docking().setSize("project", "lower", 200.0);
	REQUIRE(f.app.waitUntil([&] { return f.has("#lower-zone .key-editor-status", "off") && !lowerShows(); }));

	// Higher again, it comes back with both of the loop's ends, and the rows below take the room the zone gives them:
	// the note display keeps a row of notes and the lanes' footer stays inside the editor. At this width the drum
	// editor's toolbar takes three rows, so the lower zone has to be this high for both (a lower one leaves the note
	// display nothing, with the line or without it).
	f.app.appUi().docking().setSize("project", "lower", 240.0);
	REQUIRE(f.app.waitUntil([&] { return lowerShows(); }));
	REQUIRE(f.app.waitUntil([&] { return lowerText("loopStart") == "48000" && lowerText("loopEnd") == "144000"; }));
	REQUIRE(f.app.waitUntil([&] { return height("#lower-zone .key-editor-body") >= 12.0 - 0.5; }));
	CHECK(bottom("#lower-zone .key-editor-body") <= bottom("#lower-zone .key-editor") + 0.5);
	CHECK(bottom("#lower-zone .controller-lanes-footer") <= bottom("#lower-zone .key-editor") + 0.5);
	CHECK(std::abs(height("#lower-zone .key-editor-body") + height("#lower-zone .controller-lanes") - room()) <= 1.0);

	// Turned off again, it leaves no height behind: the note display and the lanes have the room they had before.
	f.app.call("editor.set", {{"editor", "lower"}, {"trackLoop", false}});
	REQUIRE(f.app.waitUntil([&] { return !lowerShows(); }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const double now = height("#lower-zone .key-editor-body") + height("#lower-zone .controller-lanes");
			return std::abs(now - withoutLine) <= 1.0;
		}));
}

TEST_CASE("the key editor's ruler and status line give way to the parts' rows of several tracks", "[ui]")
{
	// #719: the parts below the info line take a row per track (KeyEditor::partsRml), and the ruler and the status
	// line count the rows that are there (fitRuler, fitStatusLine): in a lower zone with room for one row and not for
	// five, both give way, so that the note display keeps its row of notes and the lanes' footer stays inside the
	// editor.
	const std::string content = GENERATE(as<std::string>(), "key", "drum");
	INFO(content);
	Fixture f(content, false, {1024, 684});
	// A part at the start of each of five tracks.
	Json parts = Json::array({f.part});
	for (int track = 0; track < 4; ++track)
	{
		const uint64_t id = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
		parts.push_back(f.app.call("midiPart.add", {{"track", id}, {"position", 0}, {"length", 2 * g_bar}})
				.at("part")
				.at("id")
				.get<uint64_t>());
	}
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	f.window = f.app.main().id();
	f.app.appUi().docking().setSize("project", "lower", 400.0);
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", parts}, {"content", content}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#lower-zone .editor-part-row").size() == 5; }));
	const auto height = [&](const std::string& selector) { return f.number(selector, "height"); };
	const auto bottom = [&](const std::string& selector)
	{ return f.number(selector, "y") + f.number(selector, "height"); };
	const auto shown = [&](const std::string& selector)
	{ return !f.elements(selector).empty() && f.elements(selector).at(0).at("visible").get<bool>(); };
	// Where the rows below the toolbar end, in the editor: what the ruler and the line judge, the room below them
	// being a row of notes and the lanes' footer, and the ruler's or the line's 20 dp with it.
	const auto rowsEnd = [&]
	{
		return bottom("#lower-zone .key-editor-toolbar") + height("#lower-zone .key-editor-info") +
			height("#lower-zone .editor-parts") - f.number("#lower-zone .key-editor", "y");
	};
	REQUIRE(f.app.waitUntil([&] { return height("#lower-zone .key-editor-body") > 0.0; }));
	const double row = height("#lower-zone .editor-part-row");
	REQUIRE(row >= 18.0 - 0.5);
	// The editor at a height where the five rows leave the room below them 44 dp: a row of notes and the footer,
	// and 10 more, which is short of the ruler's and the line's 20 dp. One row leaves 116 dp there, which they both
	// fit in. The editor follows the zone's size one to one, so the zone moves by as much as it has to.
	const double target = rowsEnd() + 44.0;
	f.app.appUi().docking().setSize("project", "lower", 400.0 + target - height("#lower-zone .key-editor"));
	REQUIRE(f.app.waitUntil([&] { return std::abs(height("#lower-zone .key-editor") - target) <= 1.5; }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#lower-zone .key-editor-ruler", "off"); }));
	CHECK(!shown("#lower-zone .key-editor-ruler"));
	REQUIRE(f.app.waitUntil([&] { return height("#lower-zone .key-editor-body") >= 12.0 - 0.5; }));
	CHECK(bottom("#lower-zone .key-editor-body") <= bottom("#lower-zone .key-editor") + 0.5);
	CHECK(bottom("#lower-zone .controller-lanes-footer") <= bottom("#lower-zone .key-editor") + 0.5);

	// The status line judges the same rows: with the loop on it gives way here too, and leaves the note display its
	// row of notes.
	f.app.call("editor.set",
		{{"editor", "lower"}, {"trackLoopStart", 2 * g_quarter}, {"trackLoopEnd", 6 * g_quarter}, {"trackLoop", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has("#lower-zone .key-editor-status", "shown"); }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#lower-zone .key-editor-status", "off"); }));
	CHECK(!shown("#lower-zone .key-editor-status"));
	REQUIRE(f.app.waitUntil([&] { return height("#lower-zone .key-editor-body") >= 12.0 - 0.5; }));
	CHECK(bottom("#lower-zone .controller-lanes-footer") <= bottom("#lower-zone .key-editor") + 0.5);

	// One track's parts leave the room that both need at that height: the ruler comes back, and the line with it.
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}, {"content", content}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#lower-zone .editor-part-row").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return !f.has("#lower-zone .key-editor-ruler", "off"); }));
	REQUIRE(f.app.waitUntil(
		[&] { return !f.has("#lower-zone .key-editor-status", "off") && shown("#lower-zone .key-editor-status"); }));
	CHECK(shown("#lower-zone .key-editor-ruler"));
	REQUIRE(f.app.waitUntil([&] { return height("#lower-zone .key-editor-body") >= 12.0 - 0.5; }));
	CHECK(bottom("#lower-zone .key-editor-body") <= bottom("#lower-zone .key-editor") + 0.5);
	CHECK(bottom("#lower-zone .controller-lanes-footer") <= bottom("#lower-zone .key-editor") + 0.5);
}

TEST_CASE("the project cursor lies over the notes and the lanes, and Auto-Scroll keeps it in view", "[ui]")
{
	const std::string content = GENERATE(as<std::string>(), "key", "drum");
	INFO(content);
	Fixture f(content);
	const std::string cursor = ".key-editor-grid .project-cursor";
	const std::string laneCursor = ".controller-lanes .project-cursor";
	const auto at = [&](double beats)
	{
		const double x = f.across(beats * g_quarter);
		return !f.has(cursor, "off") && !f.has(laneCursor, "off") && std::abs(f.number(cursor, "x") - x) <= 1.5 &&
			std::abs(f.number(laneCursor, "x") - x) <= 1.5;
	};
	REQUIRE(f.app.waitUntil([&] { return at(0); }));
	f.app.call("transport.locate", {{"position", 3 * g_beatSamples}});
	REQUIRE(f.app.waitUntil([&] { return at(3); }));

	// It stays where it is relative to the notes while the display zooms and scrolls, and goes outside of it.
	f.zoomIn(2.0 * g_quarter);
	CHECK(at(3));
	f.app.ui().wheel(f.window, of(".key-editor-body"), 0.0F, 1.0F, {"shift"});
	f.step();
	CHECK(at(3));
	f.app.call("transport.locate", {{"position", 0}});
	f.zoomIn(3.0 * g_quarter);
	REQUIRE(f.shown().first > 0.0);
	REQUIRE(f.app.waitUntil([&] { return f.has(cursor, "off") && f.has(laneCursor, "off"); }));

	// Playback past the right edge scrolls nothing while Auto-Scroll is off.
	const std::pair<double, double> before = f.shown();
	f.play();
	f.app.call("transport.locate", {{"position", 6 * g_beatSamples}});
	REQUIRE(f.app.waitUntil([&] { return f.transport().at("position") >= 6 * g_beatSamples; }));
	f.step();
	CHECK(f.shown() == before);

	// F switches the focused editor's, not the project window's. Page Scroll turns the page to the cursor.
	f.click(f.point(".key-editor-body .key-editor-grid", f.shown().first + 1.0, 0.5));
	f.app.ui().key(f.window, "F");
	REQUIRE(f.app.waitUntil([&] { return f.checked(".key-auto-scroll"); }));
	CHECK_FALSE(f.app.appUi().showProject().autoScroll());
	f.app.call("transport.locate", {{"position", 5 * g_beatSamples}});
	REQUIRE(f.app.waitUntil([&] { return f.shown().first >= 5 * g_quarter && !f.has(cursor, "off"); }));

	// The menu's Stationary Cursor keeps it in the middle, as far as the parts go.
	const auto choose = [&](const std::string& item)
	{
		f.click(of(".key-auto-scroll-settings"));
		f.click(of("#key-auto-scroll-menu [auto-scroll=" + item + "]"));
	};
	choose("stationary");
	f.app.call("transport.locate", {{"position", 2 * g_beatSamples}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = f.shown();
			const double share =
				(f.number(cursor, "x") - f.number(".key-editor-grid", "x")) / f.number(".key-editor-grid", "width");
			return from > 0.0 && from < 3 * g_quarter && std::abs(share - 0.5) < 0.01;
		}));

	// Suspend Auto-Scroll when Editing: a press in the note display stops it until playback does.
	choose("suspend");
	f.click(f.point(".key-editor-body .key-editor-grid", f.shown().first + 1.0, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-auto-scroll", "suspended"); }));
	const std::pair<double, double> suspended = f.shown();
	f.app.call("transport.locate", {{"position", 6 * g_beatSamples}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cursor, "off"); }));
	CHECK(f.shown() == suspended);
	// A click on the button resumes it, a press on a controller lane suspends it again.
	f.click(of(".key-auto-scroll"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-auto-scroll", "suspended"); }));
	CHECK(f.checked(".key-auto-scroll"));
	f.click(f.point(".controller-lane-area", f.shown().first + 1.0, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-auto-scroll", "suspended"); }));
	f.stop();
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-auto-scroll", "suspended"); }));
	CHECK(f.app.call("history.get").at("steps").size() == 2); // the track and the part: a view changes no project
}

TEST_CASE("the project cursor stays at its beat over the notes and the lanes when the tempo changes", "[ui]")
{
	// The transport keeps its musical position (#2881). A linear part spans half as many bars at half the tempo, which
	// shows that the editor has the new one.
	Fixture f;
	f.app.call("track.set", {{"track", f.track}, {"timeBase", "linear"}});
	const auto at = [&](double beats)
	{
		const double x = f.across(beats * g_quarter);
		return std::abs(f.number(".key-editor-grid .project-cursor", "x") - x) <= 1.5 &&
			std::abs(f.number(".controller-lanes .project-cursor", "x") - x) <= 1.5;
	};
	f.app.call("transport.locate", {{"position", 3 * g_beatSamples}});
	REQUIRE(f.app.waitUntil([&] { return at(3); }));
	f.app.call("project.set", {{"tempo", 60.0}});
	CHECK(f.transport().at("position") == 6 * g_beatSamples);
	REQUIRE(f.app.waitUntil([&] { return f.shown().second == g_bar && at(3); }));
	f.app.call("history.undo");
	CHECK(f.transport().at("position") == 3 * g_beatSamples);
	REQUIRE(f.app.waitUntil([&] { return f.shown().second == 2.0 * g_bar && at(3); }));
}

TEST_CASE("auto-scroll is as it was after GNUbase starts again", "[ui]")
{
	Fixture f;
	f.click(of(".key-auto-scroll"));
	f.click(of(".key-auto-scroll-settings"));
	f.click(of("#key-auto-scroll-menu [auto-scroll=stationary]"));
	ui::EventDisplay& project = f.app.appUi().showProject();
	project.setSuspendAutoScrollWhenEditing(true);
	project.setAutoScroll(true);
	const auto value = [&](const char* key) { return f.app.call("settings.get", {{"key", key}}).at("value"); };
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return value("ui.editorAutoScroll").at("mode") == "stationary" && value("ui.autoScroll").at("on") == true;
		}));

	f.app.restart();
	const ui::EventDisplay& again = f.app.appUi().showProject();
	REQUIRE(f.app.waitUntil([&] { return again.autoScroll(); }));
	CHECK(again.suspendAutoScrollWhenEditing());
	CHECK(again.autoScrollMode() == ui::AutoScrollMode::Page);
	f.track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	f.part = f.app.call("midiPart.add", {{"track", f.track}, {"position", 0}, {"length", g_bar}, {"name", "Tune"}})
				 .at("part")
				 .at("id")
				 .get<uint64_t>();
	f.open("key");
	REQUIRE(f.app.waitUntil([&] { return f.checked(".key-auto-scroll"); }));
	CHECK(f.elements("#key-auto-scroll-menu [auto-scroll=stationary]").at(0).at("attributes").contains("checked"));
	CHECK_FALSE(f.elements("#key-auto-scroll-menu [auto-scroll=suspend]").at(0).at("attributes").contains("checked"));
}

TEST_CASE("Show Part Borders shows the active part's ends, and a drag of one resizes the part", "[ui]")
{
	Fixture f("key", true);
	// Room for a bar after the part, and its name at both ends.
	const auto [from, to] = f.shown();
	CHECK(from == 0.0);
	CHECK(to == 3.0 * g_bar);
	const auto border = [&](const std::string& edge, double ticks)
	{
		const std::string line = ".part-border-line[edge=" + edge + "]";
		return !f.has(line, "off") && std::abs(f.number(line, "x") - f.across(ticks)) <= 1.5;
	};
	CHECK(border("start", 0));
	CHECK(border("end", 2 * g_bar));
	CHECK(f.elements(".part-border[edge=end]").at(0).at("text") == "Tune");
	CHECK(f.has(".part-outside[edge=start]", "off"));
	CHECK_FALSE(f.has(".part-outside[edge=end]", "off"));

	// Nothing to draw into after the end, until the end is dragged there, snapped.
	const auto draw = [&](double ticks)
	{
		f.click(of(".key-tool[key-tool=draw]"));
		f.click(f.point(".key-editor-body .key-editor-grid", ticks, 0.5));
	};
	draw(2.3 * g_bar);
	CHECK(f.partJson().at("notes").empty());
	f.drag(of(".part-border[edge=end]"), f.ruler(1.0, 0.5)); // back over the start: stops there
	// The editor shows a drag, and what it shows around the part, after the engine has it: an undo waits for that, or
	// the editor as it was before the drag would pass for the undone one, and move below the mouse later.
	const auto undo = [&]
	{
		const std::pair undone(0.0, 3.0 * g_bar);
		REQUIRE(f.app.waitUntil([&] { return f.shown() != undone; }));
		f.app.call("history.undo");
		REQUIRE(f.app.waitUntil([&] { return f.shown() == undone; }));
	};
	REQUIRE(f.app.waitUntil([&] { return f.partJson().at("length") < g_bar; }));
	undo();
	REQUIRE(f.app.waitUntil([&] { return border("end", 2 * g_bar) && f.partJson().at("length") == 2 * g_bar; }));
	const Json flag = f.box(".part-border[edge=end]");
	const double middle = (flag.at("x").get<double>() + (flag.at("width").get<double>() / 2.0));
	const double bar = f.number(".key-editor-grid", "width") / 3.0;
	const auto y = static_cast<int>(flag.at("y").get<double>() + 4.0);
	const auto toBar = [&](double bars)
	{ return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(middle + (bars * bar))), y}}; };
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.app.ui().press(f.window, toBar(0.0), ui::MouseButton::Left);
	f.app.ui().move(f.window, toBar(0.51));
	CHECK(border("end", 2.5 * g_bar)); // while the drag goes on
	CHECK(f.partJson().at("length") == 2 * g_bar);
	f.app.ui().release(f.window, toBar(0.51), ui::MouseButton::Left);
	REQUIRE(f.app.waitUntil([&] { return f.partJson().at("length") == 5 * g_bar / 2; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps); // in place of the step undone
	REQUIRE(f.app.waitUntil([&] { return f.shown().second == 3.5 * g_bar && border("end", 2.5 * g_bar); }));
	draw(2.3 * g_bar);
	REQUIRE(f.app.waitUntil([&] { return f.partJson().at("notes").size() == 1; }));
	f.app.call("history.undo");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return border("end", 2 * g_bar); }));

	// The start.
	f.drag(of(".part-border[edge=start]"),
		{"", 0,
			ui::Point{static_cast<int>(std::lround(f.number(".part-border[edge=start]", "x") +
						  (f.number(".part-border[edge=start]", "width") / 2.0) + bar)),
				y}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json part = f.partJson();
			return part.at("position") == g_bar && part.at("length") == g_bar;
		}));
	undo();
	REQUIRE(f.app.waitUntil([&] { return border("start", 0); }));

	// With the editor's Snap off it goes where the mouse does, between two lines of the grid.
	f.app.call("editor.set", {{"editor", "window"}, {"snap", false}});
	f.step();
	f.drag(toBar(0.0), toBar(0.53));
	REQUIRE(f.app.waitUntil([&] { return f.partJson().at("length") != 2 * g_bar; }));
	CHECK(f.partJson().at("length").get<int64_t>() % (g_quarter / 4) != 0);
	undo();
	REQUIRE(f.app.waitUntil([&] { return border("end", 2 * g_bar); }));

	// The button switches them, and with them the room after the part.
	f.click(of("#editor-part-borders"));
	REQUIRE(f.app.waitUntil([&] { return f.shown().second == 2.0 * g_bar; }));
	CHECK(f.has(".part-border[edge=end]", "off"));

	// A locked part keeps its size.
	f.app.call("editor.set", {{"editor", "window"}, {"showPartBorders", true}});
	f.app.call("event.set", {{"events", {f.part}}, {"lock", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".part-border[edge=end]", "locked"); }));

	// So does one on a locked track.
	f.app.call("event.set", {{"events", {f.part}}, {"lock", false}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".part-border[edge=end]", "locked"); }));
	f.app.call("track.set", {{"track", f.track}, {"lock", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".part-border[edge=end]", "locked"); }));
}

TEST_CASE("Show Part Borders grays out the notes of the parts that are not active", "[ui]")
{
	const std::string content = GENERATE(as<std::string>(), "key", "drum");
	INFO(content);
	Fixture f(content, true);
	const uint64_t own = f.add({0}).at(0);
	// Another track's part at the same time.
	const uint64_t track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part =
		f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 2 * g_bar}, {"name", "Other"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	f.app.call("note.add",
		{{"part", part},
			{"notes",
				Json::array({{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}})}});
	f.app.call("editor.open",
		{{"editor", "window"}, {"parts", Json::array({f.part, part})}, {"activePart", f.part}, {"content", content}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	const std::string ownNote = ".key-note[note=\"" + std::to_string(own) + "\"]";
	const std::string otherNote = ".key-note[part=\"" + std::to_string(part) + "\"]";
	// Grayed out without its event color, which the style sheets' look would not show through.
	const auto gray = [&](const std::string& note)
	{
		const bool other = f.has(note, "other-part");
		CHECK(f.elements(note).at(0).at("attributes").contains("color") != other);
		return other;
	};
	REQUIRE(f.app.waitUntil([&] { return f.has(otherNote, "other-part"); }));
	CHECK(gray(otherNote));
	CHECK_FALSE(gray(ownNote));

	f.app.call("editor.set", {{"editor", "window"}, {"activePart", part}});
	REQUIRE(f.app.waitUntil([&] { return f.has(ownNote, "other-part"); }));
	CHECK(gray(ownNote));
	CHECK_FALSE(gray(otherNote));

	f.click(of("#editor-part-borders"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(ownNote, "other-part"); }));
	CHECK_FALSE(gray(ownNote));
	CHECK_FALSE(gray(otherNote));
}

TEST_CASE("a part border's flag near the note display's left edge stays off the keyboard", "[ui]")
{
	Fixture f("key", true);
	const std::string end = ".part-border[edge=end]";
	f.zoomIn(2.9 * g_bar);
	f.zoomIn(2.9 * g_bar);
	REQUIRE(f.has(end, "off"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			f.app.ui().wheel(f.window, of(".key-editor-body"), 0.0F, -0.25F, {"shift"});
			f.step();
			return !f.has(end, "off");
		}));
	const Json grid = f.box(".key-editor-grid");
	const Json flag = f.box(end);
	const auto left = static_cast<int>(std::lround(grid.at("x").get<double>()));
	const auto y = static_cast<int>(flag.at("y").get<double>() + 4.0);
	REQUIRE(flag.at("x").get<double>() < left - 10);
	const auto onFlag = [&](int x)
	{
		const Json under = f.app.ui().move(f.window, {"", 0, ui::Point{x, y}}).at("element");
		return under.dump().find("part-border") != std::string::npos;
	};
	CHECK(onFlag(left + 2));
	CHECK_FALSE(onFlag(left - 8));
}

TEST_CASE("a right click on the locators and the part borders in a ruler opens the time format menu", "[ui]")
{
	const std::string content = GENERATE(as<std::string>(), "key", "list");
	INFO(content);
	Fixture f(content, true);
	std::vector<std::string> targets = {".part-border[edge=start]", ".part-border[edge=end]"};
	std::string item = "#key-ruler-format-menu [ruler-time-format=seconds]";
	if (content == "list")
	{
		f.click(of("#editor-part-borders"));
		item = "#list-ruler-format-menu [list-format=seconds]";
	}
	else
	{
		f.locators(g_beatSamples, 4 * g_beatSamples);
		REQUIRE(f.app.waitUntil([&] { return !f.has(".ruler-locator-range", "off"); }));
		targets.insert(targets.end(), {".ruler-locator-range", ".ruler-locator[edge=left]"});
	}
	REQUIRE(f.app.waitUntil([&] { return !f.has(".part-border[edge=end]", "off"); }));
	const auto open = [&] { return f.elements(item).at(0).at("visible").get<bool>(); };
	for (const std::string& target : targets)
	{
		INFO(target);
		f.app.ui().click(f.window, of(target), ui::MouseButton::Right, 1, {});
		REQUIRE(f.app.waitUntil(open));
		f.app.ui().key(f.window, "Escape");
		REQUIRE(f.app.waitUntil([&] { return !open(); }));
	}
}

TEST_CASE("the list editor shows the part borders in its event display when Show Part Borders is on", "[ui]")
{
	Fixture f("list");
	const std::string end = ".list-editor .part-border[edge=end]";
	CHECK_FALSE(f.checked("#editor-part-borders"));
	CHECK(f.has(end, "off"));
	f.click(of("#editor-part-borders"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(end, "off"); }));
	const double bar = f.number(".list-ruler", "width") / 3.0;
	const auto at = [&](double bars)
	{
		return std::abs(f.number(".list-editor .part-border-line[edge=end]", "x") - f.number(".list-ruler", "x") -
				   (bars * bar)) <= 1.5;
	};
	CHECK(at(2.0));
	const Json flag = f.box(end);
	const auto x = static_cast<int>(flag.at("x").get<double>() + 40.0);
	const auto y = static_cast<int>(flag.at("y").get<double>() + 4.0);
	f.drag({"", 0, ui::Point{x, y}}, {"", 0, ui::Point{x + static_cast<int>(std::lround(bar / 2.0)), y}});
	REQUIRE(f.app.waitUntil([&] { return f.partJson().at("length") == 5 * g_bar / 2; }));
	// The key editor has its own state of the button, on at first.
	f.app.call("editor.set", {{"editor", "window"}, {"showPartBorders", false}});
	f.open("key");
	REQUIRE(f.app.waitUntil([&] { return f.checked("#editor-part-borders"); }));
}

TEST_CASE("the key editor looks as in the golden image with its grid, ruler, locators, cursor and borders", "[ui]")
{
	Fixture f("key", true);
	f.app.setDpRatio(1.0F);
	f.add({0, g_quarter, 2 * g_quarter, 11 * g_quarter / 4, g_bar});
	f.locators(g_beatSamples, 3 * g_beatSamples);
	f.app.call("transport.set", {{"cycle", true}});
	f.app.call("transport.locate", {{"position", 5 * g_beatSamples}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".ruler-locator-range", "cycle"); }));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow()->keyEditor()->scrollToPitch(60); }));
	// The note's row and those above and below it, under the ruler.
	auto* body = f.element(".key-editor-body");
	body->SetScrollTop(body->GetScrollTop() + (body->GetClientHeight() / 2.0F) - 70.0F);
	f.step();
	const ui::Image shown = f.app.ui().screenshot(f.window, {});
	const int left = f.box(".key-editor-ruler").at("x").get<int>();
	const int top = f.box(".key-editor-ruler").at("y").get<int>();
	ui::Image part{480, 160, {}};
	REQUIRE(left + part.width <= shown.width);
	REQUIRE(top + part.height <= shown.height);
	for (int y = top; y < top + part.height; ++y)
	{
		const auto begin = shown.pixels.begin() + (((static_cast<ptrdiff_t>(y) * shown.width) + left) * 4);
		part.pixels.insert(part.pixels.end(), begin, begin + (static_cast<ptrdiff_t>(part.width) * 4));
	}
	test::UiApp::checkGolden("key-editor-grid", part);
}
