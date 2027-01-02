// SPDX-License-Identifier: GPL-3.0-or-later
// The key editor in the app (#127, docs/features/key-editor.md), driven with ui::Automation as MCP's UI tools drive
// it: the note display and its keyboard, every tool, the transpose palette, the info line, step and MIDI input and the
// inspector's Chord Editing section. tests/keyeditor_tests.cpp checks the engine's side.
#include "engine/plugins/pluginmanager.h"
#include "engine/time/tempomap.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/keyeditor.h"
#include "ui/midieditor.h"
#include "ui/rmlui.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/StyleSheetContainer.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_sixteenth = g_quarter / 4;
	constexpr int64_t g_bar = 4 * g_quarter;

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	std::string noteSelector(uint64_t id)
	{
		return ".key-note[note=\"" + std::to_string(id) + "\"]";
	}

	// A recorded MPE note's tuning, a point every few milliseconds (#1671): count points over the note's length, one
	// at 10 semitones, the next at -10.
	Json densePoints(int count, int64_t length)
	{
		Json points = Json::array();
		for (int i = 0; i < count; ++i)
			points.push_back(
				{{"type", "tuning"}, {"position", length * i / count}, {"value", i % 2 == 0 ? 10.0 : -10.0}});
		return points;
	}

	// A MIDI track (or a track of the type) with a one-bar part at the project start, open in the editor window.
	struct Fixture
	{
		explicit Fixture(ui::Size size = {1200, 800}, const std::string& type = "midi", bool pseudo = false)
			: app(size, pseudo)
		{
			track = app.call("track.add", {{"type", type}}).at("track").at("id").get<uint64_t>();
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

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		// Adds notes {position, pitch, length} to the part and waits until the display shows them; returns their ids.
		std::vector<uint64_t> add(const std::vector<std::tuple<int64_t, int, int64_t>>& notes)
		{
			Json items = Json::array();
			for (const auto& [position, pitch, length] : notes)
				items.push_back({{"position", position}, {"length", length}, {"pitch", pitch}, {"velocity", 0.5}});
			const Json added = app.call("note.add", {{"part", part}, {"notes", items}});
			std::vector<uint64_t> ids;
			for (const Json& note : added.at("notes"))
				ids.push_back(note.at("id").get<uint64_t>());
			const size_t count = partNotes().size();
			REQUIRE(app.waitUntil([&] { return elements(".key-note").size() == count; }));
			scroll(notes.empty() ? 60 : std::get<1>(notes.front()));
			return ids;
		}

		void scroll(int pitch)
		{
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow()->keyEditor()->scrollToPitch(pitch); }));
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json partNotes()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
				{
					std::vector<Json> sorted(each.at("notes").begin(), each.at("notes").end());
					std::sort(sorted.begin(), sorted.end(),
						[](const Json& a, const Json& b)
						{
							return std::make_pair(a.at("position").get<int64_t>(), a.at("pitch").get<int>()) <
								std::make_pair(b.at("position").get<int64_t>(), b.at("pitch").get<int>());
						});
					return sorted;
				}
			return Json::array();
		}

		Json note(uint64_t id)
		{
			for (const Json& each : partNotes())
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		Json view() { return app.call("editor.get", {{"editor", "window"}}); }

		// Whether the note is shown on the pitch's row (at() takes the time too, which the row doesn't depend on).
		bool on(uint64_t id, double sixteenths, int pitch)
		{
			const Json found = elements(noteSelector(id));
			if (found.empty())
				return false;
			const auto y = static_cast<double>(at(sixteenths, pitch).point.value_or(ui::Point{}).y);
			const Json shown = found.at(0).at("box");
			return shown.at("y").get<double>() <= y &&
				y <= shown.at("y").get<double>() + shown.at("height").get<double>();
		}

		// Pixels of the editor window's layout in desktop coordinates, which setBounds takes: at a monitor scale of 2,
		// as on a HiDPI Mac, half as many (#1746).
		int desktop(double pixels)
		{
			const ui::WindowId id = app.appUi().editorWindowId();
			const ui::Window* shown = app.shell().find(id);
			REQUIRE(shown != nullptr);
			const double scale = static_cast<double>(app.shell().bounds(id).width) /
				static_cast<double>(std::max(shown->context().GetDimensions().x, 1));
			return static_cast<int>(std::lround(pixels * scale));
		}

		// Waits until a note with at least four expression points per pixel shows one line per pixel at most, and
		// lines for four in five pixels at least, as the lines built for the width it has now (#1671; a line joined
		// for fewer pixels spans several). Returns the note's width.
		double linesFit(uint64_t id)
		{
			const std::string steps = noteSelector(id) + " .key-expression-step";
			double width = 0.0;
			double shown = 0.0;
			const bool fit = app.waitUntil(
				[&]
				{
					width = box(noteSelector(id)).at("width").get<double>();
					shown = static_cast<double>(elements(steps).size());
					return shown <= width + 2 && shown >= width * 0.8;
				});
			INFO("width " << width << ", lines " << shown);
			CHECK(fit);
			return width;
		}

		// Waits until the display shows the part's notes as the engine has them, each at its time and pitch.
		void settle()
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json grid = box(".key-editor-grid");
					const auto width = grid.at("width").get<double>();
					const Json notes = partNotes();
					if (elements(".key-note").size() != notes.size())
						return false;
					return std::all_of(notes.begin(), notes.end(),
						[&](const Json& note)
						{
							const Json found = elements(noteSelector(note.at("id").get<uint64_t>()));
							if (found.empty())
								return false;
							const Json shown = found.at(0).at("box");
							const double x = grid.at("x").get<double>() +
								(static_cast<double>(note.at("position").get<int64_t>()) / g_bar * width);
							const double length = static_cast<double>(note.at("length").get<int64_t>()) / g_bar * width;
							const double y = grid.at("y").get<double>() +
								((127.0 - note.at("pitch").get<double>()) / 128.0 * grid.at("height").get<double>());
							return std::abs(shown.at("x").get<double>() - x) <= 1.5 &&
								std::abs(shown.at("width").get<double>() - length) <= 1.5 &&
								std::abs(shown.at("y").get<double>() - y) <= 1.5;
						});
				}));
		}

		std::vector<uint64_t> selection()
		{
			std::vector<uint64_t> notes;
			const Json shown = view();
			for (const Json& selected : shown.at("selection"))
				notes.push_back(selected.at("note").get<uint64_t>());
			return notes;
		}

		// A point of the note display: at sixteenths from the project start, on the pitch's row.
		ui::Target at(double sixteenths, int pitch)
		{
			const Json grid = box(".key-editor-grid");
			const double x = grid.at("x").get<double>() + (sixteenths / 16.0 * grid.at("width").get<double>());
			const double y = grid.at("y").get<double>() + ((127.5 - pitch) / 128.0 * grid.at("height").get<double>());
			return {"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
		}

		// A point of the expression editor's area, x and y from 0 at its top left to 1 at its bottom right, kept
		// inside its box.
		ui::Target expressionArea(double x, double y)
		{
			const Json shown = box(".key-expression-area");
			const double left = shown.at("x").get<double>();
			const double top = shown.at("y").get<double>();
			const double width = shown.at("width").get<double>();
			const double height = shown.at("height").get<double>();
			return {"", 0,
				ui::Point{static_cast<int>(std::lround(left + (std::clamp(x, 0.0, 0.999) * width))),
					static_cast<int>(std::lround(top + (std::clamp(y, 0.0, 0.999) * height)))}};
		}

		// Whether the expression editor shows these points of a tuning curve, for a note this long in ticks: each step
		// starts at its point's position, at its value. The display lags the engine.
		bool showsExpression(const Json& points, int64_t length)
		{
			const Json steps = elements(".key-expression-area .key-expression-step");
			const Json area = box(".key-expression-area");
			return std::equal(steps.begin(), steps.end(), points.begin(), points.end(),
				[&area, length](const Json& step, const Json& point)
				{
					const double time =
						static_cast<double>(point.at("position").get<int64_t>()) / static_cast<double>(length);
					const double level = std::clamp((point.at("value").get<double>() + 48.0) / 96.0, 0.0, 1.0);
					const double x = area.at("x").get<double>() + (time * area.at("width").get<double>());
					const double y = area.at("y").get<double>() + ((1.0 - level) * area.at("height").get<double>());
					const Json& shown = step.at("box");
					return std::abs(shown.at("x").get<double>() - x) <= 3.0 &&
						std::abs(shown.at("y").get<double>() - y) <= 3.0;
				});
		}

		double dpRatio()
		{
			const ui::Window* shown = app.shell().find(window.value_or(0));
			return shown != nullptr ? shown->context().GetDensityIndependentPixelRatio() : 1.0;
		}

		// A point of the expression editor's area a few dp inside its left or right side and its top or bottom.
		ui::Target expressionBorder(double xDp, double yDp, bool right = false, bool bottom = false)
		{
			const Json shown = box(".key-expression-area");
			const double left = shown.at("x").get<double>();
			const double top = shown.at("y").get<double>();
			const double width = shown.at("width").get<double>();
			const double height = shown.at("height").get<double>();
			const double ratio = dpRatio();
			return {"", 0,
				ui::Point{static_cast<int>(std::lround(right ? left + width - (xDp * ratio) : left + (xDp * ratio))),
					static_cast<int>(std::lround(bottom ? top + height - (yDp * ratio) : top + (yDp * ratio)))}};
		}

		// A point of the expression editor's area at a time or value fraction, a few dp inside its top, bottom or right
		// border.
		ui::Target expressionTop(double x, double insideDp = 3.0)
		{
			const Json shown = box(".key-expression-area");
			return {"", 0,
				ui::Point{static_cast<int>(std::lround(shown.at("x").get<double>() +
							  (std::clamp(x, 0.0, 0.999) * shown.at("width").get<double>()))),
					static_cast<int>(std::lround(shown.at("y").get<double>() + (insideDp * dpRatio())))}};
		}

		ui::Target expressionBottom(double x, double insideDp = 3.0)
		{
			const Json shown = box(".key-expression-area");
			const double top = shown.at("y").get<double>();
			const double height = shown.at("height").get<double>();
			return {"", 0,
				ui::Point{static_cast<int>(std::lround(shown.at("x").get<double>() +
							  (std::clamp(x, 0.0, 0.999) * shown.at("width").get<double>()))),
					static_cast<int>(std::lround(top + height - (insideDp * dpRatio())))}};
		}

		ui::Target expressionRight(double y, double insideDp = 3.0)
		{
			const Json shown = box(".key-expression-area");
			const double left = shown.at("x").get<double>();
			const double top = shown.at("y").get<double>();
			const double width = shown.at("width").get<double>();
			const double height = shown.at("height").get<double>();
			return {"", 0,
				ui::Point{static_cast<int>(std::lround(left + width - (insideDp * dpRatio()))),
					static_cast<int>(std::lround(top + (std::clamp(y, 0.0, 0.999) * height)))}};
		}

		void click(const ui::Target& target, int count = 1, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Left, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void drag(const ui::Target& from, const ui::Target& to)
		{
			app.ui().drag(window, from, to);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void tool(const std::string& name)
		{
			click(of(".key-tool[key-tool=" + name + "]"));
			REQUIRE(has(".key-tool[key-tool=" + name + "]", "checked"));
		}

		// Gives the track the instrument noteProbe, so that plays() hears what the keyboard's keys play (reference
		// manual p. 1204).
		void probe() { sound.emplace(app, track); }

		// Renders until the note ons and offs the instrument played since the last clearSound() are the expected ones.
		bool plays(const std::vector<std::vector<int>>& expected)
		{
			if (!sound)
				FAIL("probe() first");
			return sound->plays(expected);
		}

		void clearSound()
		{
			if (!sound)
				FAIL("probe() first");
			sound->clear();
		}

		// A point on the keyboard: x across the window, in the middle of the pitch's row.
		ui::Target key(int x, int pitch)
		{
			const Json grid = box(".key-editor-grid");
			const double y = grid.at("y").get<double>() + ((127.5 - pitch) / 128.0 * grid.at("height").get<double>());
			return {"", 0, ui::Point{x, static_cast<int>(std::lround(y))}};
		}

		test::UiApp app;
		std::optional<ui::WindowId> window;
		uint64_t track = 0;
		uint64_t part = 0;
		std::optional<test::NoteProbe> sound;
	};
}

TEST_CASE("the key editor shows its part's notes on a grid of pitches beside a keyboard", "[ui]")
{
	Fixture f;
	CHECK(f.elements(".key-editor-key").size() == 128);
	CHECK(f.elements(".key-editor-key.black").size() == 53);
	CHECK(f.elements(".key-editor-key[pitch=\"60\"]").at(0).at("text") == "C3");
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 64, 2 * g_quarter}});
	// Each note at its time and pitch: the grid's width is the part's bar.
	const Json grid = f.box(".key-editor-grid");
	const Json second = f.box(noteSelector(ids[1]));
	const double width = grid.at("width").get<double>();
	CHECK(std::abs(second.at("x").get<double>() - grid.at("x").get<double>() - (width / 4)) <= 1);
	CHECK(std::abs(second.at("width").get<double>() - (width / 2)) <= 1);
	const double row = grid.at("height").get<double>() / 128;
	CHECK(std::abs(second.at("y").get<double>() - grid.at("y").get<double>() - ((127 - 64) * row)) <= 1);
	CHECK(std::abs(second.at("height").get<double>() - row) <= 1);
	// The parts by track above the notes; the keys of selected notes are lit.
	CHECK(f.elements(".editor-part-row").size() == 1);
	f.click(of(noteSelector(ids[1])));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-key[pitch=\"64\"]", "selected"); }));
	CHECK(f.has(noteSelector(ids[1]), "selected"));
	CHECK_FALSE(f.has(".key-editor-key[pitch=\"60\"]", "selected"));
}

TEST_CASE("the key editor's keyboard is a piano keyboard aligned with the grid's rows", "[ui]")
{
	Fixture f({1024, 600});
	const auto blackKey = [](int pitch)
	{
		const int key = pitch % 12;
		return key == 1 || key == 3 || key == 6 || key == 8 || key == 10;
	};
	// At a fractional UI scale too: the keys are placed in percent of the keyboard, the grid's rows are stacked
	// blocks, and the two must not drift apart by rounding. The golden image below is at a dp ratio of 1.
	double row = 0.0;
	int width = 0;
	for (const float ratio : {1.5F, 1.0F})
	{
		INFO("dp ratio " << ratio);
		f.app.setDpRatio(ratio);
		f.scroll(66); // the octave of C3 in view, for the mouse below
		const Json keyboard = f.box(".key-editor-keys");
		const Json grid = f.box(".key-editor-grid");
		const auto top = grid.at("y").get<double>();
		row = grid.at("height").get<double>() / 128;
		const auto x = keyboard.at("x").get<int>();
		width = keyboard.at("width").get<int>();
		CHECK(std::abs(keyboard.at("y").get<double>() - top) <= 1);
		CHECK(std::abs(keyboard.at("height").get<double>() - grid.at("height").get<double>()) <= 1);
		for (int pitch = 0; pitch < 128; ++pitch)
		{
			INFO("pitch " << pitch);
			const Json key = f.box(".key-editor-key[pitch=\"" + std::to_string(pitch) + "\"]");
			CHECK(key.at("x").get<int>() == x);
			if (blackKey(pitch))
			{
				// Narrower than the white keys, drawn at the left, exactly as high as the pitch's row.
				CHECK(key.at("width").get<int>() < width * 3 / 4);
				CHECK(key.at("width").get<int>() > width / 2);
				CHECK(std::abs(key.at("y").get<double>() - top - ((127 - pitch) * row)) <= 1);
				CHECK(std::abs(key.at("height").get<double>() - row) <= 1);
			}
			else if (pitch < 120)
			{
				// The white keys of a whole octave share its 12 rows equally and span the keyboard's width.
				CHECK(key.at("width").get<int>() == width);
				CHECK(std::abs(key.at("height").get<double>() - (row * 12 / 7)) <= 1);
				const int octave = pitch / 12;
				int white = 0;
				for (int each = octave * 12; each < pitch; ++each)
					white += blackKey(each) ? 0 : 1;
				const double bottom = top + ((128 - (octave * 12)) * row) - (white * row * 12 / 7);
				CHECK(std::abs(key.at("y").get<double>() + key.at("height").get<double>() - bottom) <= 1);
			}
		}
		// The top octave ends with the keyboard at G8 (127): its white keys are as high as the others, the last one
		// cut.
		CHECK(std::abs(f.box(".key-editor-key[pitch=\"124\"]").at("height").get<double>() - (row * 12 / 7)) <= 1);
		CHECK(std::abs(f.box(".key-editor-key[pitch=\"127\"]").at("y").get<double>() - top) <= 1);
		CHECK(f.elements(".key-editor-key[pitch=\"48\"]").at(0).at("text") == "C2");

		// The mouse over a black key's row: at the left on the black key, at the right on the white key next to it,
		// whichever's share of the octave that is. C3's octave starts at the bottom of row 60.
		const double octaveBottom = top + ((128 - 60) * row);
		const auto pitchAt = [&](int at, double rows)
		{
			const Json under = f.app.ui().move(
				f.window, {"", 0, ui::Point{at, static_cast<int>(std::lround(octaveBottom - (rows * row)))}});
			const Json& element = under.at("element");
			return element.is_null() ? -1 : std::stoi(element.at("attributes").value("pitch", std::string("-1")));
		};
		// Just right of the keyboard's left part, where a drag zooms (p. 1261): over the keys themselves.
		const int left = x + static_cast<int>(std::ceil(12.0 * ratio)) + 2;
		const int right = x + width - 2;
		CHECK(pitchAt(left, 1.3) == 61);   // C#3
		CHECK(pitchAt(right, 1.3) == 60);  // C3, up to 12/7 rows
		CHECK(pitchAt(right, 1.9) == 62);  // D3
		CHECK(pitchAt(left, 3.5) == 63);   // D#3
		CHECK(pitchAt(right, 3.2) == 62);  // D3, up to 24/7 rows
		CHECK(pitchAt(right, 3.7) == 64);  // E3
		CHECK(pitchAt(left, 10.5) == 70);  // A#3
		CHECK(pitchAt(right, 10.1) == 69); // A3, up to 72/7 rows
		CHECK(pitchAt(right, 10.5) == 71); // B3
	}

	// The keyboard as it looks in the default theme, a black and a white key lit for selected notes: the two octaves
	// from C2 to B3.
	const std::vector<uint64_t> ids = f.add({{0, 61, g_quarter}, {g_quarter, 64, g_quarter}});
	// Selected through the engine: a click would leave the focus, and its ring, in the note display.
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection", Json::array({{{"part", f.part}, {"note", ids[0]}}, {{"part", f.part}, {"note", ids[1]}}})}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.has(".key-editor-key[pitch=\"61\"]", "selected") &&
				f.has(".key-editor-key[pitch=\"64\"]", "selected");
		}));
	f.scroll(60);
	const Json body = f.box(".key-editor-body");
	// The inspector's sections change with the selection, which could move the note display.
	const auto shownTop = f.box(".key-editor-grid").at("y").get<double>();
	const auto shownX = f.box(".key-editor-keys").at("x").get<int>();
	const auto from = static_cast<int>(std::lround(shownTop + ((127 - 71) * row)));
	const auto to = static_cast<int>(std::lround(shownTop + ((128 - 48) * row)));
	REQUIRE(from >= body.at("y").get<int>());
	REQUIRE(to <= body.at("y").get<int>() + body.at("height").get<int>());
	const ui::Image shown = f.app.ui().screenshot(f.window, {});
	REQUIRE(shownX >= 0);
	REQUIRE(shownX + width <= shown.width);
	ui::Image keys{width, to - from, {}};
	for (int y = from; y < to; ++y)
	{
		const auto begin = shown.pixels.begin() + (((static_cast<ptrdiff_t>(y) * shown.width) + shownX) * 4);
		keys.pixels.insert(keys.pixels.end(), begin, begin + (static_cast<ptrdiff_t>(width) * 4));
	}
	test::UiApp::checkGolden("key-editor-keyboard", keys);
}

TEST_CASE("a click on a key of the keyboard plays its pitch on the track's instrument while the mouse is down", "[ui]")
{
	// Reference manual p. 1204.
	Fixture f({1024, 600}, "instrument");
	f.app.setDpRatio(1.0F);
	f.probe();
	// Notes of the keys' pitches, C3 selected: a click on a key leaves the selection as it was. The selection goes
	// first, as the inspector's sections change with it and could move the note display.
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 61, g_quarter}});
	f.app.call(
		"editor.set", {{"editor", "window"}, {"selection", Json::array({{{"part", f.part}, {"note", ids[0]}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-key[pitch=\"60\"]", "selected"); }));
	f.scroll(60);
	const Json keyboard = f.box(".key-editor-keys");
	const int left = keyboard.at("x").get<int>() + 2;
	const int right = keyboard.at("x").get<int>() + keyboard.at("width").get<int>() - 2;

	// The right part of a white key beside a black key: in C#3's row, at the keyboard's right, C3 plays until the
	// mouse is released.
	f.app.ui().press(f.window, f.key(right, 61), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.plays({{0x90, 60, 100}}));
	f.app.ui().release(f.window, f.key(right, 61), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}}));

	// At the left of that row the black key, C#3; released outside the key editor, over the editor window's toolbar,
	// it ends too. Neither click selects or deselects a note.
	f.clearSound();
	f.app.ui().press(f.window, f.key(left, 61), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.plays({{0x90, 61, 100}}));
	f.app.ui().release(f.window, of("#editor-keep-contents"), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.plays({{0x90, 61, 100}, {0x80, 61, 0}}));
	CHECK(f.selection() == std::vector<uint64_t>{ids[0]});

	// Released outside the window, where no mouseup arrives, D3 ends when the mouse leaves the window.
	f.clearSound();
	f.app.ui().press(f.window, f.key(right, 62), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.plays({{0x90, 62, 100}}));
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	context.ProcessMouseMove(-50, -50, 0);
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.plays({{0x90, 62, 100}, {0x80, 62, 0}}));
}

TEST_CASE("the key at the mouse's pitch lights while the mouse is in the note display", "[ui]")
{
	// Reference manual p. 1204.
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	f.add({{0, 60, 2 * g_quarter}});
	// A white key's row: C3, over the note there.
	f.app.ui().move(f.window, f.at(4.0, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-key[pitch=\"60\"]", "mouse-pitch"); }));
	CHECK_FALSE(f.has(".key-editor-key[pitch=\"61\"]", "mouse-pitch"));
	// A black key's row: C#3.
	f.app.ui().move(f.window, f.at(4.0, 61));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-key[pitch=\"61\"]", "mouse-pitch"); }));
	CHECK_FALSE(f.has(".key-editor-key[pitch=\"60\"]", "mouse-pitch"));
	// Off the note display, on the toolbar, nothing lights.
	f.app.ui().move(f.window, of("#editor-keep-contents"));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-editor-key[pitch=\"61\"]", "mouse-pitch"); }));
	// Back in the note display, then the mouse leaves the window.
	f.app.ui().move(f.window, f.at(4.0, 67));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-key[pitch=\"67\"]", "mouse-pitch"); }));
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	context.ProcessMouseMove(-50, -50, 0);
	context.ProcessMouseLeave();
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-editor-key[pitch=\"67\"]", "mouse-pitch"); }));
}

TEST_CASE("the key at the mouse's pitch follows the rows scrolling under a resting mouse", "[ui]")
{
	// Reference manual p. 1204. Scrolling moves another pitch's row under the mouse without a mouse move.
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	f.add({{0, 60, 2 * g_quarter}, {0, 72, 2 * g_quarter}});
	f.app.ui().move(f.window, f.at(4.0, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-key[pitch=\"60\"]", "mouse-pitch"); }));
	// The mouse rests; the body scrolls the note of pitch 72 into its place.
	f.scroll(72);
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-key[pitch=\"72\"]", "mouse-pitch"); }));
	CHECK_FALSE(f.has(".key-editor-key[pitch=\"60\"]", "mouse-pitch"));
}

TEST_CASE("dragging the keyboard's left part zooms the pitches and scrolls the note display", "[ui]")
{
	// Reference manual p. 1261: to the right or left it zooms vertically, up or down it scrolls.
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	f.add({{0, 60, g_quarter}, {g_quarter, 64, 2 * g_quarter}});
	f.scroll(127); // the top of the pitches in view, where a zoom in keeps them
	const Json keyboard = f.box(".key-editor-keys");
	const Json body = f.box(".key-editor-body");
	const int left = keyboard.at("x").get<int>() + 4; // the keyboard's left 12 dp
	const double top = keyboard.at("y").get<double>();
	const auto at = [&](int x, int y) { return ui::Target{"", 0, ui::Point{x, y}}; };
	const int high = body.at("y").get<int>() + 150;
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - 10.0) <= 0.5);

	// A drag 100 px to the right doubles the rows' height; the pitch at the top of the view stays there.
	f.drag(at(left, high), at(left + 100, high));
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - 20.0) <= 0.5);
	CHECK(std::abs(f.box(".key-editor-keys").at("height").get<double>() - 2560.0) <= 1);
	CHECK(std::abs(f.box(".key-editor-grid").at("height").get<double>() - 2560.0) <= 1);
	CHECK(std::abs(f.box(".key-editor-key[pitch=\"127\"]").at("y").get<double>() - top) <= 1);

	// A drag 80 px up scrolls the pitches down by as much; the rows keep their height.
	f.drag(at(left, high), at(left, high - 80));
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - 20.0) <= 0.5);
	CHECK(std::abs(f.box(".key-editor-key[pitch=\"127\"]").at("y").get<double>() - (top - 80)) <= 1);

	// Two drags 200 px to the left zoom out, the second to the least: rows of 2.5 dp.
	f.drag(at(left, high), at(left - 200, high));
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - 5.0) <= 0.5);
	f.drag(at(left, high), at(left - 200, high));
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - 2.5) <= 0.5);
	CHECK(std::abs(f.box(".key-editor-keys").at("height").get<double>() - 320.0) <= 1);

	// A drag 500 px to the right zooms in to the most: rows of 40 dp.
	f.drag(at(left, high), at(left + 500, high));
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - 40.0) <= 0.5);
	CHECK(std::abs(f.box(".key-editor-keys").at("height").get<double>() - 5120.0) <= 1);

	// A click without a drag leaves the zoom as it is.
	f.click(at(left, high));
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - 40.0) <= 0.5);
}

namespace
{
	// Adds the style sheet to the key editor's document, as a theme or another style change would.
	void restyle(Fixture& f, const std::string& rcss)
	{
		ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
		REQUIRE(window != nullptr);
		Rml::Context& context = window->context();
		Rml::ElementDocument* document = nullptr;
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (context.GetDocument(i)->QuerySelector(".key-editor-rows") != nullptr)
				document = context.GetDocument(i);
		REQUIRE(document != nullptr);
		auto style = Rml::MakeShared<Rml::StyleSheetContainer>();
		style->MergeStyleSheetContainer(*document->GetStyleSheetContainer());
		style->MergeStyleSheetContainer(*Rml::Factory::InstanceStyleSheetString(rcss));
		document->SetStyleSheetContainer(std::move(style));
		f.app.shell().step(std::chrono::milliseconds(0));
	}

	double rowHeight(Fixture& f)
	{
		return f.box(".key-editor-row").at("height").get<double>();
	}

	double keyboardHeight(Fixture& f)
	{
		return f.box(".key-editor-keys").at("height").get<double>();
	}

	// A drag on the keyboard's left part, dx px to the right.
	void zoomDrag(Fixture& f, int dx)
	{
		const int left = f.box(".key-editor-keys").at("x").get<int>() + 4;
		const int high = f.box(".key-editor-body").at("y").get<int>() + 150;
		f.drag({"", 0, ui::Point{left, high}}, {"", 0, ui::Point{left + dx, high}});
	}
}

TEST_CASE("the keyboard's zoom scales the rows' height that the style sheet gives them", "[ui]")
{
	// A theme or style change that gives the rows another height is what the zoom scales (#1369), and the keyboard
	// is as high as the rows without a height of its own (#1547).
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	f.add({{0, 60, g_quarter}});
	restyle(f, ".key-editor-rows .key-editor-row { height: 14dp; }");
	f.scroll(127);
	CHECK(std::abs(rowHeight(f) - 14.0) <= 0.5);
	CHECK(std::abs(keyboardHeight(f) - (128 * 14.0)) <= 1);

	// A drag 100 px to the right doubles the rows' height.
	zoomDrag(f, 100);
	CHECK(std::abs(rowHeight(f) - 28.0) <= 0.5);
	CHECK(std::abs(keyboardHeight(f) - (128 * 28.0)) <= 1);
}

TEST_CASE("a zoomed key editor follows a style change to the rows' height", "[ui]")
{
	// The zoom scales the height the style sheet gives the rows, not the one it gave them itself (#1547).
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	f.add({{0, 60, g_quarter}});
	f.scroll(127);
	zoomDrag(f, 100);
	CHECK(std::abs(rowHeight(f) - 20.0) <= 0.5);

	// At that zoom the next press on the keyboard's left part scales the new height, a click or a drag.
	restyle(f, ".key-editor-rows .key-editor-row { height: 14dp; }");
	const int left = f.box(".key-editor-keys").at("x").get<int>() + 4;
	f.click({"", 0, ui::Point{left, f.box(".key-editor-body").at("y").get<int>() + 150}});
	CHECK(std::abs(rowHeight(f) - 28.0) <= 0.5);
	CHECK(std::abs(keyboardHeight(f) - (128 * 28.0)) <= 1);

	// Back at zoom 1 the rows have the style sheet's height and follow its next change at once.
	zoomDrag(f, -100);
	CHECK(std::abs(rowHeight(f) - 14.0) <= 0.5);
	restyle(f, ".key-editor-body .key-editor-rows .key-editor-row { height: 12dp; }");
	CHECK(std::abs(rowHeight(f) - 12.0) <= 0.5);
	CHECK(std::abs(keyboardHeight(f) - (128 * 12.0)) <= 1);
}

TEST_CASE("the keyboard's zoom zooms nothing when the style sheet gives the rows no length", "[ui]")
{
	// Rows sized by their content or a minimum, not a height, have nothing to scale: the zoom leaves them and the
	// keyboard as they are (#1547).
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	f.add({{0, 60, g_quarter}});
	restyle(f, ".key-editor-rows .key-editor-row { height: auto; min-height: 10dp; }");
	f.scroll(60); // away from the top, where a zoom would move the pitches in view
	const double top = f.box(".key-editor-key[pitch=\"60\"]").at("y").get<double>();
	CHECK(std::abs(rowHeight(f) - 10.0) <= 0.5);
	zoomDrag(f, 100);
	CHECK(std::abs(rowHeight(f) - 10.0) <= 0.5);
	CHECK(std::abs(keyboardHeight(f) - 1280.0) <= 1);
	CHECK(std::abs(f.box(".key-editor-key[pitch=\"60\"]").at("y").get<double>() - top) <= 1);

	// The rows keep no height of the zoom's: a later style's length applies at once (#1627).
	restyle(f, ".key-editor-body .key-editor-rows .key-editor-row { height: 12dp; min-height: 0; }");
	CHECK(std::abs(rowHeight(f) - 12.0) <= 0.5);
	CHECK(std::abs(keyboardHeight(f) - (128 * 12.0)) <= 1);
}

TEST_CASE("the keyboard's zoom snaps to 1 near it, and the rows follow a style change at once again", "[ui]")
{
	// A drag back rarely lands on exactly the zoom it started from; near 1 the zoom is 1, so the zoom's heights go
	// and a theme or style change reaches the rows without a press on the keyboard (#1627).
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	f.add({{0, 60, g_quarter}});
	f.scroll(127);
	zoomDrag(f, 100);
	CHECK(std::abs(rowHeight(f) - 20.0) <= 0.5);
	zoomDrag(f, -97); // 3 dp short of zoom 1
	CHECK(std::abs(rowHeight(f) - 10.0) <= 0.5);
	restyle(f, ".key-editor-body .key-editor-rows .key-editor-row { height: 12dp; }");
	CHECK(std::abs(rowHeight(f) - 12.0) <= 0.5);

	// Further away it zooms as before.
	zoomDrag(f, 20);
	CHECK(std::abs(rowHeight(f) - (12.0 * std::exp2(0.2))) <= 0.5);
}

TEST_CASE("a click and a drag on the keyboard's left part leave the selected notes and the history alone", "[ui]")
{
	// The zoom gesture's release edits nothing, and no note an earlier press remembered (review of #1365).
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 64, 2 * g_quarter}});
	// A click on the second note selects it; the press remembers it as the note pressed.
	f.click(f.at(8.5, 64));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[1]}; }));
	f.scroll(127);
	const Json before = f.partNotes();
	const auto steps = f.app.call("history.get").at("steps").size();
	const Json keyboard = f.box(".key-editor-keys");
	const Json body = f.box(".key-editor-body");
	const int left = keyboard.at("x").get<int>() + 4; // the keyboard's left 12 dp
	const auto at = [&](int x, int y) { return ui::Target{"", 0, ui::Point{x, y}}; };
	const int high = body.at("y").get<int>() + 100;

	// A click there plays its pitch and edits nothing.
	f.click(at(left, high));
	CHECK(f.selection() == std::vector<uint64_t>{ids[1]});
	CHECK(f.app.call("history.get").at("steps").size() == steps);
	CHECK(f.partNotes() == before);

	// A drag there zooms, and its release doesn't stretch the selected note to where the mouse went.
	f.drag(at(left, high), at(left + 80, high + 60));
	CHECK(f.box(".key-editor-row").at("height").get<double>() > 10.5);
	CHECK(f.selection() == std::vector<uint64_t>{ids[1]});
	CHECK(f.app.call("history.get").at("steps").size() == steps);
	CHECK(f.partNotes() == before);
}

TEST_CASE("a key of the keyboard held while the key editor goes ends its pitch", "[ui]")
{
	Fixture f({1024, 600}, "instrument");
	f.app.setDpRatio(1.0F);
	f.probe();
	const auto keyEditor = [&]() -> ui::KeyEditor*
	{
		ui::MidiEditor* window = f.app.appUi().editorWindow();
		return window != nullptr ? window->keyEditor() : nullptr;
	};
	const auto press = [&](int pitch)
	{
		f.scroll(pitch);
		const Json keyboard = f.box(".key-editor-keys");
		f.app.ui().press(f.window, f.key(keyboard.at("x").get<int>() + 2, pitch), ui::MouseButton::Left, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// The editor switching to the drum editor builds a key editor of its own: the key's pitch ends with the old one,
	// and the mouse going up in the new one ends nothing more.
	press(60);
	CHECK(f.plays({{0x90, 60, 100}}));
	f.app.call("editor.set", {{"editor", "window"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil([&] { return keyEditor() != nullptr && keyEditor()->drum(); }));
	CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}}));
	f.app.ui().release(f.window, of(".key-editor-grid"), ui::MouseButton::Left, {});
	for (int block = 0; block < 4; ++block) // what the release could send has arrived after a few UI steps and blocks
	{
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}}));
	}

	// The editor closing through the engine API, as a key command closes it, ends the pitch with the editor window.
	f.clearSound();
	f.app.call("editor.set", {{"editor", "window"}, {"content", "key"}});
	REQUIRE(f.app.waitUntil([&] { return keyEditor() != nullptr && !keyEditor()->drum(); }));
	press(62);
	CHECK(f.plays({{0x90, 62, 100}}));
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	CHECK(f.plays({{0x90, 62, 100}, {0x80, 62, 0}}));

	// The user closing the editor window, as its close button does: the shell drops the window and its document first.
	// The document's mouseout, which RmlUi sends it as it goes, ends the pitch while the key editor is still there, and
	// the destructor, which runs after the window, is the backstop; the check holds either one, not each alone.
	f.clearSound();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return keyEditor() != nullptr; }));
	f.window = f.app.appUi().editorWindowId();
	// The key editor is built before the engine answers: a press needs its view.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-part").size() == 1; }));
	press(64);
	CHECK(f.plays({{0x90, 64, 100}}));
	f.app.ui().close(f.window, false);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	CHECK(f.plays({{0x90, 64, 100}, {0x80, 64, 0}}));
}

TEST_CASE("a key of the keyboard held while the lower zone's Editor panel goes ends its pitch", "[ui]")
{
	// The docking system owns the Editor panel and its key editor. A key held in the panel's window ends its pitch when
	// that window is closed, as its close button does, and when the panel is docked again. Docking::applyFloating drops
	// the panel's content before the shell closes the window of a panel docked again, so there the key editor's
	// destructor sends the note off; the editor window's check can't hold that.
	Fixture f({1024, 600}, "instrument");
	f.app.setDpRatio(1.0F);
	f.probe();
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	ui::Docking& docking = f.app.appUi().docking();
	const auto keyEditor = [&]() -> ui::KeyEditor*
	{
		ui::MidiEditor* editor = f.app.appUi().lowerZoneEditor();
		return editor != nullptr ? editor->keyEditor() : nullptr;
	};
	// The part in the lower zone's editor, the Editor panel in a window of its own and C3 held on its keyboard. The
	// panel's key editor is new each time: the editor view is opened again, as the panel going closes it.
	const auto floatAndPress = [&]
	{
		docking.setFloating("editor", true);
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(docking.windowOf("editor") != nullptr);
		f.window = docking.windowOf("editor")->id();
		f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
		REQUIRE(f.app.waitUntil([&] { return keyEditor() != nullptr; }));
		// The key editor is built before the engine answers: a press needs its view and the project, which the one
		// part in the panel's window shows.
		REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-part").size() == 1; }));
		REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor-keys").size() == 1; }));
		REQUIRE(f.app.waitUntil([&] { return keyEditor() != nullptr && keyEditor()->scrollToPitch(60); }));
		f.app.shell().step(std::chrono::milliseconds(0));
		const Json keyboard = f.box(".key-editor-keys");
		f.app.ui().press(f.window, f.key(keyboard.at("x").get<int>() + 2, 60), ui::MouseButton::Left, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(f.plays({{0x90, 60, 100}}));
	};

	// The panel's window closed, as its close button does: the panel is docked again by the shell's close request.
	floatAndPress();
	f.app.ui().close(f.window, false);
	REQUIRE(f.app.waitUntil([&] { return docking.windowOf("editor") == nullptr; }));
	CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}}));

	// The panel docked again, as the window's Dock button does.
	f.clearSound();
	floatAndPress();
	docking.setFloating("editor", false);
	REQUIRE(f.app.waitUntil([&] { return docking.windowOf("editor") == nullptr; }));
	CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}}));
}

TEST_CASE("a key of the keyboard held while the lower zone's Editor panel is hidden or floated ends its pitch", "[ui]")
{
	// The panel in the lower zone of the project window, its key editor kept when the panel goes: the held key's pitch
	// ends however the panel goes, at the latest when the mouse is released.
	Fixture f({1024, 600}, "instrument");
	f.app.setDpRatio(1.0F);
	f.probe();
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	f.window = std::nullopt;
	ui::Docking& docking = f.app.appUi().docking();
	const auto keyEditor = [&]() -> ui::KeyEditor*
	{
		ui::MidiEditor* editor = f.app.appUi().lowerZoneEditor();
		return editor != nullptr ? editor->keyEditor() : nullptr;
	};
	const auto pressDocked = [&]
	{
		f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
		REQUIRE(f.app.waitUntil([&] { return keyEditor() != nullptr; }));
		REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-part").size() == 1; }));
		REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor-keys").size() == 1; }));
		REQUIRE(f.app.waitUntil([&] { return keyEditor() != nullptr && keyEditor()->scrollToPitch(60); }));
		f.app.shell().step(std::chrono::milliseconds(0));
		const Json keyboard = f.box(".key-editor-keys");
		f.app.ui().press(f.window, f.key(keyboard.at("x").get<int>() + 2, 60), ui::MouseButton::Left, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(f.plays({{0x90, 60, 100}}));
	};

	// The tab hidden.
	pressDocked();
	docking.setTabHidden("editor", true);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().release(f.window, ui::Target{"", 0, ui::Point{500, 300}}, ui::MouseButton::Left, {});
	CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}}));
	docking.setTabHidden("editor", false);
	f.app.shell().step(std::chrono::milliseconds(0));

	// The panel opened in a window of its own.
	f.clearSound();
	pressDocked();
	docking.setFloating("editor", true);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(docking.windowOf("editor") != nullptr);
	f.app.ui().release(f.window, ui::Target{"", 0, ui::Point{500, 300}}, ui::MouseButton::Left, {});
	CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}}));
}

TEST_CASE("the object selection tool selects, moves, resizes, inserts and deletes notes", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter}});
	// A click selects, Ctrl and a click adds, a click in the empty grid deselects (p. 1211).
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.has(noteSelector(ids[0]), "selected"); }));
	f.click(of(noteSelector(ids[1])), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	f.click(f.at(12.5, 70));
	REQUIRE(f.app.waitUntil([&] { return f.selection().empty(); }));

	// A drag moves the note in time and pitch, snapped to the quantize grid (p. 1213).
	f.drag(f.at(2, 60), f.at(4.2, 63));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 63; }));
	f.settle();
	CHECK(f.note(ids[0]).at("position") == 2 * g_sixteenth);
	// A drag at a note's end resizes it (p. 1214).
	{
		const ui::Target from = f.at(7.95, 62);
		const Json box = f.box(noteSelector(ids[1]));
		f.drag(from, f.at(12, 62));
		Json note;
		const bool resized = f.app.waitUntil(
			[&]
			{
				note = f.note(ids[1]);
				return note.at("length") == 2 * g_quarter;
			});
		const ui::Point pressed = from.point.value_or(ui::Point{});
		INFO("pressed at " << pressed.x << ", " << pressed.y << " on the note's box " << box.dump() << ", the note now "
						   << note.dump());
		REQUIRE(resized);
	}
	f.settle();
	CHECK(f.note(ids[1]).at("position") == g_quarter);

	// A double click in the empty grid inserts a note of the length quantize's length, on a note deletes it.
	f.click(f.at(12.5, 67), 2);
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
	f.settle();
	const Json inserted = f.partNotes().back();
	CHECK(inserted.at("pitch") == 67);
	CHECK(inserted.at("position") == 3 * g_quarter);
	CHECK(inserted.at("length") == g_sixteenth); // Quantize Link: the 1/16 grid
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).is_null(); }));
	f.settle();
}

TEST_CASE(
	"a drag from the empty note display selects the notes in its rectangle, Shift adds them, Ctrl toggles them", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter},
		{2 * g_quarter, 64, g_quarter}, {3 * g_quarter, 72, g_quarter}});
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[0]}; }));

	// The rectangle shows while it is dragged, and selects the notes with any part of their box in it in place of the
	// selection: the one on 62, not the one on 60 below it or the one on 64 right of it.
	f.app.ui().press(f.window, f.at(2, 66), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(4, 63));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(6, 61));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.has(".key-editor-grid .tool-rectangle", "shown"));
	f.app.ui().release(f.window, f.at(6, 61), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.has(".key-editor-grid .tool-rectangle", "shown"));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[1]}; }));

	// With Shift held at the press the notes in it join the selection.
	f.app.ui().drag(f.window, f.at(9, 70), f.at(15, 63), {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	CHECK(f.selection() == std::vector<uint64_t>{ids[1], ids[2]});

	// With Ctrl (Cmd) they toggle within it: the one on 64 goes, the one on 72 comes.
	f.app.ui().drag(f.window, f.at(1, 73), f.at(13, 63), {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[1], ids[3]}; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 2; }));

	// One that holds no note selects none.
	f.drag(f.at(13, 50), f.at(15, 45));
	REQUIRE(f.app.waitUntil([&] { return f.selection().empty(); }));
}

TEST_CASE("with Sizing Applies Time Stretch a resize stretches the selected notes with their expression and selected "
		  "controllers",
	"[ui]")
{
	// Reference manual pp. 266, 1214 (#1856): the selection's notes are moved and resized to fit its new length.
	Fixture f;
	const std::vector<uint64_t> ids =
		f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter}, {3 * g_quarter, 64, g_quarter}});
	const auto tuning = [](int64_t position, double value)
	{ return Json{{"type", "tuning"}, {"position", position}, {"value", value}}; };
	f.app.call("note.set",
		{{"part", f.part}, {"notes", {{{"id", ids[0]}, {"expressions", {tuning(0, 0.0), tuning(g_sixteenth, 2.0)}}}}}});
	const Json controller =
		f.app
			.call("controller.add",
				{{"part", f.part}, {"controllers", {{{"position", g_quarter}, {"number", 1}, {"value", 0.5}}}}})
			.at("controllers")
			.at(0)
			.at("id");
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection", {{{"part", f.part}, {"note", ids[0]}}, {{"part", f.part}, {"note", ids[1]}}}},
			{"controllerSelection", {{{"part", f.part}, {"controller", controller}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	const Json before = f.partNotes();

	// The chosen object selection tool's button opens the menu of its sizing modes.
	f.click(of(".key-tool[key-tool=objectSelection]"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#key-select-menu menuitem[sizing=timeStretch]").at(0).at("visible") == true; }));
	f.click(of("#key-select-menu menuitem[sizing=timeStretch]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor[sizing=timeStretch]").size() == 1; }));

	// The selection's end from 8 to 12 sixteenths: everything in it gets half as long again.
	f.drag(f.at(7.95, 62), f.at(12, 62));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("length") == 3 * g_quarter / 2; }));
	f.settle();
	CHECK(f.note(ids[0]).at("position") == 0);
	CHECK(f.note(ids[0]).at("length") == 3 * g_quarter / 2);
	CHECK(f.note(ids[0]).at("expressions") == Json::array({tuning(0, 0.0), tuning(3 * g_sixteenth / 2, 2.0)}));
	CHECK(f.note(ids[1]).at("position") == 3 * g_quarter / 2);
	CHECK(f.note(ids[2]) == before.at(2)); // not selected: it stays
	const Json controllers = f.app.call("project.get").at("midiParts").at(0).at("controllers");
	CHECK(controllers.at(0).at("position") == 3 * g_quarter / 2);

	// One undo step restores every note.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes() == before; }));

	// With a Stretch Curve of 1 it is a ritardando (midi.stretch): the second note starts at a quarter of the new
	// span, the first one ends there, and the second gets the rest.
	f.settle(); // the notes shown where the undo put them
	f.app.call("settings.set", {{"key", "editing.stretchCurve"}, {"value", 1.0}});
	f.app.shell().step(std::chrono::milliseconds(0)); // settings.changed
	f.drag(f.at(7.95, 62), f.at(12, 62));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("position") != g_quarter; }));
	CHECK(f.note(ids[1]).at("position") == 3 * g_quarter / 4);
	CHECK(f.note(ids[0]).at("length") == 3 * g_quarter / 4);
	CHECK(f.note(ids[1]).at("length") == 9 * g_quarter / 4);
}

TEST_CASE("with Sizing Applies Time Stretch a start resize moves the span's start, shown while dragging, and nothing "
		  "before a part's start",
	"[ui]")
{
	// Reference manual pp. 266, 1214 (#1856): the selection's notes of two parts, from 2 to 12 sixteenths.
	Fixture f;
	const std::vector<uint64_t> ids =
		f.add({{2 * g_sixteenth, 60, 4 * g_sixteenth}, {6 * g_sixteenth, 62, 4 * g_sixteenth}});
	const uint64_t track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t second =
		f.app.call("midiPart.add", {{"track", track}, {"position", 8 * g_sixteenth}, {"length", 8 * g_sixteenth}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t other =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes", {{{"position", 0}, {"length", 4 * g_sixteenth}, {"pitch", 64}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));
	f.scroll(62);
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection",
				{{{"part", f.part}, {"note", ids[0]}}, {{"part", f.part}, {"note", ids[1]}},
					{{"part", second}, {"note", other}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 3; }));
	f.click(of(".key-tool[key-tool=objectSelection]"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#key-select-menu menuitem[sizing=timeStretch]").at(0).at("visible") == true; }));
	f.click(of("#key-select-menu menuitem[sizing=timeStretch]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor[sizing=timeStretch]").size() == 1; }));
	const auto otherNote = [&]
	{
		const Json project = f.app.call("project.get"); // a range over a temporary's member dangles
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == second)
				return part.at("notes").at(0);
		return Json();
	};

	const auto shownAt = [&](uint64_t id, double sixteenths)
	{
		const Json grid = f.box(".key-editor-grid");
		const double x = grid.at("x").get<double>() + (sixteenths / 16.0 * grid.at("width").get<double>());
		return std::abs(f.box(noteSelector(id)).at("x").get<double>() - x) <= 1.5;
	};

	// The span's start to 0 would put the second part's note at 7.2 sixteenths, before its part: nothing moves.
	// (settle() compares with the first part's notes only.)
	f.drag(f.at(2.05, 60), f.at(0.1, 60));
	REQUIRE(f.app.waitUntil([&] { return shownAt(ids[0], 2.0) && shownAt(ids[1], 6.0) && shownAt(other, 8.0); }));
	CHECK(f.note(ids[0]).at("position") == 2 * g_sixteenth);
	CHECK(otherNote().at("position") == 0);

	// To 4: the span gets 0.8 times as long. While dragging the notes show where the release puts them.
	f.app.ui().press(f.window, f.at(2.05, 60), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(3, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(4, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return shownAt(ids[0], 4.0) && shownAt(ids[1], 7.2) && shownAt(other, 8.8); }));
	f.app.ui().release(f.window, f.at(4, 60), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("position") == 4 * g_sixteenth; }));
	// Each end goes where the start of a note touching it goes: lengths of 3.2 sixteenths.
	const int64_t length = 16 * g_sixteenth / 5;
	CHECK(f.note(ids[0]).at("length") == length);
	CHECK(f.note(ids[1]).at("position") == (4 * g_sixteenth) + length);
	CHECK(f.note(ids[1]).at("length") == length);
	CHECK(otherNote().at("position") == 4 * g_sixteenth / 5);
	CHECK(otherNote().at("length") == length);
}

TEST_CASE("the selection rectangle selects only the notes the note display shows", "[ui]")
{
	// The grid holds all rows inside the scrolled note display: a rectangle dragged past its top ends there, and a note
	// on a row scrolled out of view stays unselected (review of #679).
	Fixture f;
	const uint64_t shown = f.add({{g_quarter, 64, g_quarter}}).at(0);
	const Json grid = f.box(".key-editor-grid");
	const double top = f.box(".key-editor-body").at("y").get<double>();
	const double row = grid.at("height").get<double>() / 128.0;
	// The pitch whose row lies two rows above the note display, below the window's top.
	const auto pitch = static_cast<int>(std::lround(127.5 - ((top - (2.0 * row) - grid.at("y").get<double>()) / row)));
	REQUIRE(pitch > 64);
	REQUIRE(pitch < 128);
	f.app.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", g_quarter}, {"length", g_quarter}, {"pitch", pitch}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	f.scroll(64);
	uint64_t hidden = 0;
	for (const Json& note : f.partNotes())
		if (note.at("pitch") == pitch)
			hidden = note.at("id").get<uint64_t>();
	const Json box = f.box(noteSelector(hidden));
	REQUIRE(box.at("y").get<double>() > 0.0);
	REQUIRE(box.at("y").get<double>() + box.at("height").get<double>() <= top);

	// Released on the hidden note's row, the rectangle ends at the display's top: only the shown note is in it.
	ui::Target above = f.at(6, 64);
	above.point = ui::Point{above.point.value_or(ui::Point{}).x,
		static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0)))};
	f.drag(f.at(2, 62), above);
	REQUIRE(f.app.waitUntil([&] { return !f.selection().empty(); }));
	CHECK(f.selection() == std::vector<uint64_t>{shown});
}

TEST_CASE("a view older than a click that deselects leaves the notes and the controller lanes deselected", "[ui]")
{
	// On a loaded machine the engine's answers to an earlier selection, such as its editor.changed, can come in after a
	// click selected anew, before the click's own answer. Until that, the notes stay as the click selected them, so a
	// drag right after the click moves only those (#1817), and the controller lanes show the click's selection too, so
	// that a lane edit acts on the same notes (#1897).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter}});
	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 2; }));
	f.settle();
	const Json project = f.app.call("project.get");
	const Json older = f.view();
	REQUIRE(older.at("selection").size() == 2);
	// A click in the empty grid deselects; the view with both notes selected comes in before its answer.
	f.app.ui().click(f.window, f.at(12.5, 70), ui::MouseButton::Left, 1, {});
	f.app.appUi().editorWindow()->keyEditor()->show(project, older, 0);
	CHECK(f.elements(".key-note.selected").empty());
	CHECK(f.elements(".controller-bar").size() == 2);
	CHECK(f.elements(".controller-bar.selected").empty());
	f.drag(f.at(2, 60), f.at(4.2, 63));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 63; }));
	f.settle();
	CHECK(f.note(ids[1]).at("pitch") == 62);
	CHECK(f.note(ids[1]).at("position") == g_quarter);
}

TEST_CASE("a press whose selection the engine refuses shows the view's selection again", "[ui]")
{
	// The display shows a note the engine no longer has, as when another client has just deleted it: the press's
	// editor.set is refused, and once it is answered the notes and the controller lanes show the view's selection
	// again, not the press's (#1897).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}});
	f.settle();
	Json project = f.app.call("project.get");
	const Json view = f.view();
	REQUIRE(view.at("selection").empty());
	uint64_t gone = 0;
	for (Json& part : project.at("midiParts"))
		if (part.at("id") == f.part)
		{
			Json note = part.at("notes").at(0);
			gone = note.at("id").get<uint64_t>() + 1000;
			note["id"] = gone;
			note["position"] = g_quarter;
			note["pitch"] = 62;
			part.at("notes").push_back(note);
		}
	REQUIRE(gone != 0);
	// No read is out that would show the engine's project again before the click is answered.
	ui::EngineBinding& binding = f.app.appUi().binding();
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("project.get") == 0 && binding.waiting("editor.get") == 0; }));
	f.app.appUi().editorWindow()->keyEditor()->show(project, view, 0);
	REQUIRE(f.elements(".key-note").size() == 2);
	// A move of it released outside the key editor: no edit and no click, which would activate the part with an
	// editor.set of its own, whose editor.changed would show the view again anyway.
	f.app.ui().press(f.window, of(noteSelector(gone)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(8.5, 62));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().release(f.window, of("#editor-keep-contents"), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").empty(); }));
	CHECK(f.elements(".controller-bar.selected").empty());
	CHECK(f.selection().empty());
	CHECK(f.partNotes().size() == 1);
	CHECK(f.note(ids[0]).at("position") == 0);
}

TEST_CASE("the draw tool draws notes of the length quantize's length or a multiple of it", "[ui]")
{
	Fixture f;
	f.add({});
	f.tool("draw");
	f.click(f.at(4.5, 64));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	f.settle();
	CHECK(f.partNotes()[0].at("position") == g_quarter);
	CHECK(f.partNotes()[0].at("length") == g_sixteenth);
	CHECK(f.partNotes()[0].at("pitch") == 64);
	// With an eighth as the length quantize, a drag over two and a half eighths draws three.
	f.click(of("#key-length-quantize"));
	f.click(of("#key-length-menu menuitem[length=\"1/8\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("lengthQuantize") == "1/8"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#key-length-quantize").at(0).value("text", "") == "1/8"; }));
	f.drag(f.at(8.5, 60), f.at(13, 60));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	f.settle();
	CHECK(f.partNotes()[1].at("position") == 2 * g_quarter);
	CHECK(f.partNotes()[1].at("length") == 6 * g_sixteenth);
}

TEST_CASE("while the draw tool draws, up and down change the velocity, with Alt the pitch, with Shift the time", "[ui]")
{
	Fixture f;
	f.add({});
	f.tool("draw");
	const double inserted = f.view().at("insertVelocity").get<double>();
	const auto below = [&](double sixteenths, int pitch, int pixels)
	{
		ui::Target target = f.at(sixteenths, pitch);
		target.point = ui::Point{target.point.value_or(ui::Point{}).x, target.point.value_or(ui::Point{}).y + pixels};
		return target;
	};

	// Down lowers the velocity, up raises it (p. 1212); the note keeps its place and length.
	f.drag(f.at(4.5, 64), below(4.5, 64, 60));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	f.settle();
	CHECK(f.partNotes()[0].at("velocity").get<double>() < inserted - 0.1);
	CHECK(f.partNotes()[0].at("position") == g_quarter);
	CHECK(f.partNotes()[0].at("length") == g_sixteenth);
	CHECK(f.partNotes()[0].at("pitch") == 64);
	f.drag(f.at(0.5, 64), below(0.5, 64, -20));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	f.settle();
	CHECK(f.partNotes()[0].at("velocity").get<double>() > inserted);

	// With Alt up and down change the pitch instead, the velocity stays.
	f.app.ui().drag(f.window, f.at(8.5, 60), f.at(8.5, 67), {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
	f.settle();
	CHECK(f.partNotes()[2].at("pitch") == 67);
	CHECK(f.partNotes()[2].at("position") == 2 * g_quarter);
	CHECK(std::abs(f.partNotes()[2].at("velocity").get<double>() - inserted) < 1e-4);

	// With Shift left and right move it, snapped, at its length.
	f.app.ui().drag(f.window, f.at(8.5, 55), f.at(12.4, 55), {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	f.settle();
	CHECK(f.partNotes()[3].at("pitch") == 55);
	CHECK(f.partNotes()[3].at("position") == 3 * g_quarter);
	CHECK(f.partNotes()[3].at("length") == g_sixteenth);
}

TEST_CASE("the line tool draws notes along its line every length quantize step, with Ctrl at one pitch", "[ui]")
{
	Fixture f;
	f.add({});
	f.tool("line");
	const auto pitches = [&](size_t from, size_t count)
	{
		std::vector<int> found;
		for (size_t i = from; i < from + count; ++i)
			found.push_back(f.partNotes()[i].at("pitch").get<int>());
		return found;
	};

	// A drag draws a note every sixteenth (Quantize Link) from the press to the mouse, rising along the line
	// (p. 1213), shown while dragged.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.app.ui().press(f.window, f.at(0.5, 60), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.at(2.5, 62));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".key-note.drawing").size() == 3);
	f.app.ui().move(f.window, f.at(4.5, 64));
	f.app.ui().release(f.window, f.at(4.5, 64), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 5; }));
	f.settle();
	CHECK(f.elements(".key-note.drawing").empty());
	CHECK(pitches(0, 5) == std::vector<int>{60, 61, 62, 63, 64});
	for (size_t i = 0; i < 5; ++i)
	{
		CHECK(f.partNotes()[i].at("position") == static_cast<int64_t>(i) * g_sixteenth);
		CHECK(f.partNotes()[i].at("length") == g_sixteenth);
	}
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);

	// With Ctrl (Cmd) the notes stay at the press's pitch; a drag to the left draws from the mouse to the press.
	f.app.ui().drag(f.window, f.at(11.5, 50), f.at(8.5, 57), {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 9; }));
	f.settle();
	CHECK(pitches(5, 4) == std::vector<int>{50, 50, 50, 50});
	CHECK(f.partNotes()[5].at("position") == 8 * g_sixteenth);

	// Square alternates between the press's and the mouse's pitch every half quantize grid: with notes of a 32nd,
	// one each.
	f.click(of("#key-length-quantize"));
	f.click(of("#key-length-menu menuitem[length=\"1/32\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("lengthQuantize") == "1/32"; }));
	f.click(of(".key-tool[key-tool=line]"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#key-line-menu menuitem[line-mode=square]").at(0).at("visible") == true; }));
	f.click(of("#key-line-menu menuitem[line-mode=square]"));
	f.drag(f.at(12.25, 55), f.at(13.75, 60));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 13; }));
	f.settle();
	CHECK(pitches(9, 4) == std::vector<int>{55, 60, 55, 60});
	CHECK(f.partNotes()[12].at("position") == (12 * g_sixteenth) + (3 * g_sixteenth / 2));
	CHECK(f.partNotes()[12].at("length") == g_sixteenth / 2);
}

TEST_CASE("the line tool's Paint mode draws a note at the pitch under the mouse at every step it goes over", "[ui]")
{
	Fixture f;
	f.add({});
	f.tool("line");
	f.click(of(".key-tool[key-tool=line]"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#key-line-menu menuitem[line-mode=paint]").at(0).at("visible") == true; }));
	f.click(of("#key-line-menu menuitem[line-mode=paint]"));
	REQUIRE(f.has(".key-tool[key-tool=line]", "checked"));
	// Up to 57 and back down to 52, a path no line takes: each step gets the pitch the mouse went over there.
	const std::vector<int> path{50, 52, 55, 57, 57, 55, 54, 52};
	f.app.ui().press(f.window, f.at(0.5, path[0]), ui::MouseButton::Left);
	for (size_t i = 1; i < path.size(); ++i)
	{
		f.app.ui().move(f.window, f.at(static_cast<double>(i) + 0.5, path[i]));
		f.app.shell().step(std::chrono::milliseconds(0));
	}
	f.app.ui().release(f.window, f.at(7.5, path.back()), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == path.size(); }));
	f.settle();
	for (size_t i = 0; i < path.size(); ++i)
	{
		const Json note = f.partNotes()[i];
		INFO("note " << i);
		CHECK(note.at("position") == static_cast<int64_t>(i) * g_sixteenth);
		CHECK(note.at("pitch") == path[i]);
	}
}

TEST_CASE("a move released outside the key editor ends without its effect, a draw released there draws", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_sixteenth}});
	const auto x = [&] { return f.box(noteSelector(ids[0])).at("x").get<double>(); };
	const double before = x();
	// A move of the note released over the editor window's toolbar, outside the key editor, ends there with the note
	// where it was: back over the editor it doesn't follow the mouse, and a click on the parts' row above the grid
	// moves nothing.
	f.app.ui().press(f.window, f.at(0.5, 60), ui::MouseButton::Left);
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[0]}; }));
	f.app.ui().move(f.window, f.at(6.0, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(6.5, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return std::abs(x() - before) > 1.5; }));
	f.app.ui().release(f.window, of("#editor-keep-contents"), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return std::abs(x() - before) <= 1.5; }));
	f.app.ui().move(f.window, f.at(8.5, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(x() - before) <= 1.5);
	f.click(of(".editor-parts"));
	CHECK_FALSE(f.app.waitUntil([&] { return f.note(ids[0]).at("position") != 0; }, std::chrono::milliseconds(300)));
	CHECK(f.note(ids[0]).at("pitch") == 60);
	// The draw tool's drag released above the editor draws as one released in it: from 8 sixteenths over three and a
	// half, a note of four.
	f.tool("draw");
	const ui::Point later = f.at(11.5, 64).point.value_or(ui::Point{});
	f.drag(f.at(8.3, 64), {"", 0, ui::Point{later.x, f.box(".key-editor").at("y").get<int>() - 4}});
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	CHECK(f.partNotes()[1].at("position") == 8 * g_sixteenth);
	CHECK(f.partNotes()[1].at("length") == 4 * g_sixteenth);
	CHECK(f.partNotes()[1].at("pitch") == 64);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.drawing").empty(); }));
	// So does the line tool's: with Ctrl released above the editor, a note every sixteenth at the press's pitch up to
	// the mouse's step.
	f.tool("line");
	const ui::Point end = f.at(15.5, 60).point.value_or(ui::Point{});
	f.app.ui().drag(
		f.window, f.at(12.5, 60), {"", 0, ui::Point{end.x, f.box(".key-editor").at("y").get<int>() - 4}}, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 6; }));
	for (size_t i = 2; i < 6; ++i)
	{
		INFO("note " << i);
		CHECK(f.partNotes()[i].at("position") == static_cast<int64_t>(i + 10) * g_sixteenth);
		CHECK(f.partNotes()[i].at("pitch") == 60);
	}
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.drawing").empty(); }));
}

TEST_CASE(
	"a draw whose release was lost ends without its effect as the mouse leaves the window or at the next press", "[ui]")
{
	Fixture f;
	f.scroll(64);
	f.tool("draw");
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	// The mouse leaves the window before it moves, as when the window loses the focus: no drag starts, so no dragend
	// comes, and the draw ends at the leave, without its effect: the drawn note doesn't follow the mouse back over the
	// editor with the button up (#1756).
	f.app.ui().press(f.window, f.at(4.3, 64), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.elements(".key-note.drawing").size() == 1);
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".key-note.drawing").empty());
	CHECK_FALSE(f.has(".key-editor", "in-gesture"));
	f.app.ui().move(f.window, f.at(8.5, 64));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".key-note.drawing").empty());
	CHECK_FALSE(f.app.waitUntil([&] { return !f.partNotes().empty(); }, std::chrono::milliseconds(300)));

	// A draw whose mouseup never comes at all ends at the next press, here on the drawn note: the end takes the note
	// out while the press still has it as its target, and the press draws nothing either.
	clock->advance(1.0); // no double click with the press before
	f.app.ui().press(f.window, f.at(4.3, 64), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.elements(".key-note.drawing").size() == 1);
	const Json drawn = f.box(".key-note.drawing");
	const ui::Point on{
		static_cast<int>(std::lround(drawn.at("x").get<double>() + (drawn.at("width").get<double>() / 2))),
		static_cast<int>(std::lround(drawn.at("y").get<double>() + (drawn.at("height").get<double>() / 2)))};
	const Rml::Element* hit = context.GetElementAtPoint({static_cast<float>(on.x), static_cast<float>(on.y)});
	REQUIRE(hit != nullptr);
	REQUIRE(hit->IsClassSet("drawing"));
	clock->advance(1.0);
	f.app.ui().press(f.window, {"", 0, on}, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".key-note.drawing").empty());
	f.app.ui().release(f.window, {"", 0, on}, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.app.waitUntil([&] { return !f.partNotes().empty(); }, std::chrono::milliseconds(300)));
	CHECK(f.elements(".key-note.drawing").empty());
	CHECK_FALSE(f.has(".key-editor", "in-gesture"));
}

TEST_CASE("a move whose release was lost ends without its effect as the mouse leaves the window", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_sixteenth}});
	const auto x = [&] { return f.box(noteSelector(ids[0])).at("x").get<double>(); };
	const double before = x();
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	// The mouse leaves the window before it moves, as when the window loses the focus: no drag starts, so no dragend
	// comes. The move ends at the leave (#1756): the grid is no drag element any more, the note doesn't follow the
	// mouse back over the grid with the button up, and the button going up there moves nothing.
	f.app.ui().press(f.window, f.at(0.5, 60), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.has(".key-editor", "in-gesture"));
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.has(".key-editor", "in-gesture"));
	f.app.ui().move(f.window, f.at(6.5, 62));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(x() - before) <= 1.5);
	f.app.ui().release(f.window, f.at(6.5, 62), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.app.waitUntil([&] { return f.note(ids[0]).at("position") != 0; }, std::chrono::milliseconds(300)));
	CHECK(f.note(ids[0]).at("pitch") == 60);
	f.settle();
}

TEST_CASE("a resize released outside the key editor ends without its effect", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}});
	const auto width = [&] { return f.box(noteSelector(ids[0])).at("width").get<double>(); };
	// A resize in the editor ends with the release: the grid is a drag element only while it goes on.
	f.drag(f.at(3.95, 60), f.at(6, 60));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("length") == 6 * g_sixteenth; }));
	CHECK_FALSE(f.has(".key-editor", "in-gesture"));
	// The note keeps the resize's preview until the engine's change arrives, so settle() alone can pass before it, and
	// the change arriving during the next resize puts the note back at its length. The info line shows the editor's
	// notes: once it has the new end, the change has arrived.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.elements(".key-editor-info textdisplay[field=end]").at(0).at("attributes").at("value") ==
				"0001.02.03.000";
		}));
	f.settle();
	const double before = width();
	// At the note's end to the right, then released over the editor window's toolbar: the note keeps its length.
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->advance(1.0); // no double click with the press before
	f.app.ui().press(f.window, f.at(5.95, 60), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.at(8.5, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(9.5, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	{
		double now = 0.0;
		const bool wider = f.app.waitUntil(
			[&]
			{
				now = width();
				return now > before + 10;
			});
		// A press that starts a move instead of a resize, or a re-render that loses the preview, shows here (#1808).
		INFO("the note " << now << " px wide, " << before << " before the resize, the key editor "
						 << (f.has(".key-editor", "in-gesture") ? "in" : "not in") << " a gesture");
		REQUIRE(wider);
	}
	// The display shown again during the resize, as when the engine's answers to the last edit come in only now, still
	// shows the note where the mouse takes it, although the mouse doesn't move (#1789).
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array(
					{{{"position", 12 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 64}, {"velocity", 0.5}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	CHECK(width() > before + 10);
	f.app.ui().release(f.window, of("#editor-keep-contents"), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return std::abs(width() - before) <= 1.5; }));
	CHECK_FALSE(f.has(".key-editor", "in-gesture"));
	CHECK_FALSE(f.app.waitUntil(
		[&] { return f.note(ids[0]).at("length") != 6 * g_sixteenth; }, std::chrono::milliseconds(300)));
	f.settle();
}

TEST_CASE("a move shows its notes at the time under the mouse as the editor's range changes during it", "[ui]")
{
	// An in-place editor's range follows the project window's scroll and zoom (setTimeRange): during a move the notes
	// go where the release would put them at once, not only at the next mouse move (#1808).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_sixteenth}});
	const Json grid = f.box(".key-editor-grid");
	const auto x = [&] { return f.box(noteSelector(ids[0])).at("x").get<double>(); };
	const auto shownAt = [&](double fraction)
	{ return grid.at("x").get<double>() + (fraction * grid.at("width").get<double>()); };
	f.app.ui().press(f.window, f.at(0.5, 60), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.at(4.0, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(4.25, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	// From half a sixteenth to 4.25: the note 4 sixteenths on, snapped.
	REQUIRE(f.app.waitUntil([&] { return std::abs(x() - shownAt(4.0 / 16.0)) <= 1.5; }));
	// The range twice as long: the mouse is at 8.5 sixteenths now, the note 8 sixteenths on.
	f.app.appUi().editorWindow()->keyEditor()->setTimeRange(std::make_pair(int64_t{0}, 2 * g_bar));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(x() - shownAt(8.0 / 32.0)) <= 1.5);
	f.app.ui().release(f.window, f.at(4.25, 60), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("position") == 8 * g_sixteenth; }));
	CHECK(f.note(ids[0]).at("pitch") == 60);
}

TEST_CASE("the key editor's draw and the drag on the keyboard's left part go on past the window's edge until the "
		  "button goes up",
	"[ui]")
{
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	f.scroll(64);
	f.tool("draw");
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	// To the right over 3.5 sixteenths, then 40 px past the window's right edge, where the platform captures the mouse
	// while the button is held and nothing is hovered: released there, the note reaches the sixteenth out there.
	const Json grid = f.box(".key-editor-grid");
	f.app.ui().press(f.window, f.at(0.3, 64), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.at(3.5, 64));
	f.app.shell().step(std::chrono::milliseconds(0));
	const int y = f.at(3.5, 64).point.value_or(ui::Point{}).y;
	const int out = context.GetDimensions().x + 40;
	context.ProcessMouseMove(out, y, 0);
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	const double sixteenths = (out - grid.at("x").get<double>()) / grid.at("width").get<double>() * 16.0;
	CHECK(f.partNotes()[0].at("position") == 0);
	CHECK(f.partNotes()[0].at("length") == static_cast<int64_t>(std::ceil(sixteenths)) * g_sixteenth);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.drawing").empty(); }));
	CHECK_FALSE(f.has(".key-editor", "in-gesture"));

	// The keyboard's left part dragged 60 px past the window's left edge zooms out by as much as in the window. Zoomed
	// in first, as the left zone puts the keyboard about 200 px into the window: from 1, a drag to the edge alone would
	// reach the least zoom (#1756).
	const int left = f.box(".key-editor-keys").at("x").get<int>() + 4;
	const int high = f.box(".key-editor-body").at("y").get<int>() + 150;
	REQUIRE(std::abs(f.box(".key-editor-row").at("height").get<double>() - 10.0) <= 0.5);
	f.drag({"", 0, ui::Point{left, high}}, {"", 0, ui::Point{left + 200, high}});
	REQUIRE(std::abs(f.box(".key-editor-row").at("height").get<double>() - 40.0) <= 0.5);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->advance(1.0); // no double click with the press before
	f.app.ui().press(f.window, {"", 0, ui::Point{left, high}}, ui::MouseButton::Left);
	f.app.ui().move(f.window, {"", 0, ui::Point{left - 4, high}});
	f.app.shell().step(std::chrono::milliseconds(0));
	context.ProcessMouseMove(-60, high, 0);
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	const double zoomed = 40.0 * std::exp2((-60.0 - left) / 100.0);
	REQUIRE(zoomed > 3.0); // not the least zoom's 2.5 px
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - zoomed) <= 0.5);
	CHECK_FALSE(f.has(".key-editor", "in-gesture"));
	// Back in the window with the button up, the mouse zooms no more.
	f.app.ui().move(f.window, {"", 0, ui::Point{left + 200, high}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(f.box(".key-editor-row").at("height").get<double>() - zoomed) <= 0.5);
}

TEST_CASE("the draw tool follows a quantize grid changed in the project window", "[ui]")
{
	Fixture f;
	f.add({});
	f.app.call("quantize.set", {{"settings", {{"grid", "1/8"}}}});         // no undo step, so no history.changed
	f.app.waitUntil([] { return false; }, std::chrono::milliseconds(300)); // time for the editor to fetch the project
	f.tool("draw");
	// On the eighth grid a click at three and a half sixteenths draws an eighth note (Quantize Link) at one eighth.
	f.click(f.at(3.5, 64));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	f.settle();
	CHECK(f.partNotes()[0].at("position") == 2 * g_sixteenth);
	CHECK(f.partNotes()[0].at("length") == 2 * g_sixteenth);
}

TEST_CASE("the erase, trim, split and glue tools", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter},
		{2 * g_quarter, 64, g_quarter}, {3 * g_quarter, 64, 2 * g_sixteenth}});

	// Erase deletes the note clicked (p. 1212).
	f.tool("erase");
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).is_null(); }));
	f.settle();

	// Trim cuts off the end from the mouse on, with Alt the start (p. 1215).
	f.tool("trim");
	f.click(f.at(7, 62));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("length").get<int64_t>() < g_quarter; }));
	f.settle();
	CHECK(std::abs(f.note(ids[1]).at("length").get<int64_t>() - (3 * g_sixteenth)) < g_sixteenth / 4);
	f.click(f.at(5, 62), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("position").get<int64_t>() > g_quarter; }));
	f.settle();
	CHECK(std::abs(f.note(ids[1]).at("position").get<int64_t>() - (5 * g_sixteenth)) < g_sixteenth / 4);

	// Split cuts the note in two at the snapped position (p. 1215), its expression too: the rest starts with the
	// values at the cut.
	const auto tuning = [](int64_t position, double value)
	{ return Json{{"type", "tuning"}, {"position", position}, {"value", value}}; };
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				{{{"id", ids[2]},
					{"expressions", {tuning(0, 0.0), tuning(g_sixteenth, 2.0), tuning(3 * g_sixteenth, 4.0)}}}}}});
	f.tool("split");
	f.click(f.at(10.2, 64));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	f.settle();
	CHECK(f.note(ids[2]).at("length") == 2 * g_sixteenth);
	const Json pieces = f.partNotes();
	CHECK(pieces[2].at("position") == 10 * g_sixteenth);
	CHECK(pieces[2].at("length") == 2 * g_sixteenth);
	CHECK(pieces[2].at("pitch") == 64);
	CHECK(f.note(ids[2]).at("expressions") == Json::array({tuning(0, 0.0), tuning(g_sixteenth, 2.0)}));
	CHECK(pieces[2].at("expressions") == Json::array({tuning(0, 2.0), tuning(g_sixteenth, 4.0)}));

	// Glue joins the note to the next one of its pitch (p. 1215), back to the expression it had before the cut.
	f.tool("glue");
	f.click(f.at(8.5, 64));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
	f.settle();
	CHECK(f.note(ids[2]).at("length") == g_quarter);
	CHECK(f.note(ids[2]).at("expressions") ==
		Json::array({tuning(0, 0.0), tuning(g_sixteenth, 2.0), tuning(3 * g_sixteenth, 4.0)}));
	f.click(f.at(8.5, 64));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	f.settle();
	CHECK(f.note(ids[2]).at("length") == 6 * g_sixteenth);
	CHECK(f.note(ids[3]).is_null());
}

TEST_CASE("the mute tool mutes and unmutes the note clicked or the notes a rectangle encloses", "[ui]")
{
	// Reference manual p. 1139: a click or a rectangle mutes notes, and unmutes muted ones; muted notes are dimmed.
	Fixture f;
	const std::vector<uint64_t> ids =
		f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter}, {2 * g_quarter, 64, g_quarter}});
	const auto muted = [&](uint64_t id) { return f.note(id).value("mute", false); };
	f.tool("mute");
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return muted(ids[0]) && f.has(noteSelector(ids[0]), "muted"); }));
	f.settle();
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return !muted(ids[0]) && !f.has(noteSelector(ids[0]), "muted"); }));
	f.settle();

	// The rectangle toggles each note it touches, in one undo step; a muted one in it is unmuted.
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", ids[2]}, {"mute", true}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(noteSelector(ids[2]), "muted"); }));
	f.drag(f.at(6, 65), f.at(10, 61));
	REQUIRE(f.app.waitUntil([&] { return muted(ids[1]); }));
	f.settle();
	CHECK_FALSE(muted(ids[0]));
	CHECK_FALSE(muted(ids[2]));
	CHECK(f.selection().empty()); // the mute tool selects nothing
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return !muted(ids[1]) && muted(ids[2]); }));
}

TEST_CASE("the range selection tool selects the notes in its time range", "[ui]")
{
	// Reference manual pp. 285-289: a drag makes a selection range across the note display, which selects all note
	// events in the time range; a click defines the range's start, of length zero.
	Fixture f;
	const std::vector<uint64_t> ids =
		f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter}, {2 * g_quarter, 64, g_quarter}});
	f.tool("rangeSelection");
	f.drag(f.at(1, 60), f.at(7, 64));
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	CHECK(f.selection() == std::vector<uint64_t>{ids[0], ids[1]}); // the note at 8/16 starts after the range's end
	REQUIRE(f.app.waitUntil([&] { return !f.view().at("range").is_null(); }));
	CHECK(f.view().at("range").at("start").get<int64_t>() == g_sixteenth);
	CHECK(f.view().at("range").at("end").get<int64_t>() == 7 * g_sixteenth);
	// The range band spans the whole note display from its start to its end.
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-range", "shown"); }));
	const Json grid = f.box(".key-editor-grid");
	const Json band = f.box(".key-editor-range");
	const double width = grid.at("width").get<double>();
	CHECK(band.at("y").get<double>() == grid.at("y").get<double>());
	CHECK(band.at("height").get<double>() == grid.at("height").get<double>());
	CHECK(std::abs(band.at("x").get<double>() - (grid.at("x").get<double>() + (width / 16.0))) <= 1.5);
	CHECK(std::abs(band.at("width").get<double>() - (6.0 / 16.0 * width)) <= 1.5);
	// A click defines the range's start, of length zero: the note at it is selected, the range shows.
	f.click(f.at(5, 62));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.view().at("range").at("start").get<int64_t>() == 5 * g_sixteenth &&
				f.view().at("range").at("end").get<int64_t>() == 5 * g_sixteenth;
		}));
	CHECK(f.selection() == std::vector<uint64_t>{ids[1]});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-range", "shown"); }));
	// Another tool keeps the range and its selection.
	f.tool("objectSelection");
	CHECK(f.view().at("range").at("start").get<int64_t>() == 5 * g_sixteenth);
	CHECK(f.has(".key-editor-range", "shown"));
	CHECK(f.selection() == std::vector<uint64_t>{ids[1]});
}

TEST_CASE("the zoom tool zooms the note display in and out around the click", "[ui]")
{
	// Reference manual pp. 101, 1193: a click with the zoom tool zooms in one step around it, with Alt (Opt) out.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}});
	f.settle();
	const Json grid = f.box(".key-editor-grid");
	const double width = grid.at("width").get<double>();
	const auto shown = [&] { return f.box(noteSelector(ids[0])).at("width").get<double>(); };
	CHECK(std::abs(shown() - (width / 4.0)) <= 1.5); // the bar fits the width: a quarter is a quarter of it
	f.tool("zoom");
	// A click at 8/16 (the middle) zooms in by 2 around it, which stays at the middle: the window is 4/16 to 12/16,
	// so that the note at 4/16 starts at the grid's left edge and spans half the width.
	f.click(f.at(8, 60));
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(noteSelector(ids[1])).at("width").get<double>() - (width / 2.0)) <= 1.5; }));
	CHECK(std::abs(f.box(noteSelector(ids[1])).at("x").get<double>() - grid.at("x").get<double>()) <= 1.5);
	CHECK(std::abs(shown() - (width / 2.0)) <= 1.5); // the note at 0 is half a width left of the grid
	// The zoom stays as the engine answers an edit: selecting a note shows the project again.
	f.tool("objectSelection");
	f.click(of(noteSelector(ids[1])));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[1]}; }));
	CHECK(std::abs(f.box(noteSelector(ids[1])).at("width").get<double>() - (width / 2.0)) <= 1.5);
	// With Alt the click zooms out, back to the whole bar, and no further.
	f.tool("zoom");
	f.click(f.at(8, 60), 1, {"Alt"});
	REQUIRE(f.app.waitUntil([&] { return std::abs(shown() - (width / 4.0)) <= 1.5; }));
	f.click(f.at(8, 60), 1, {"Alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(shown() - (width / 4.0)) <= 1.5);
	// Zooming in stops at a sixteenth note: four clicks at 8/16 leave one sixteenth around it, so that the quarter
	// note spans four widths, and a fifth click changes nothing.
	for (int i = 0; i < 4; ++i)
		f.click(f.at(8, 60));
	REQUIRE(f.app.waitUntil([&] { return std::abs(shown() - (4.0 * width)) <= 1.5; }));
	f.click(f.at(8, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(shown() - (4.0 * width)) <= 1.5);
}

TEST_CASE("the key editor scrolls its note display horizontally with the wheel and the scrollbar, keeping its items "
		  "aligned",
	"[ui]")
{
	// Reference manual pp. 1133, 1189-1204: the key editor scrolls horizontally once zoomed in, with the wheel and a
	// horizontal scrollbar, and the parts, notes, cursor, range, expression lines and controller lanes follow the
	// scrolled time axis.
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_sixteenth}, {4 * g_sixteenth, 62, 2 * g_sixteenth},
		{8 * g_sixteenth, 64, 2 * g_sixteenth}, {12 * g_sixteenth, 67, 2 * g_sixteenth}});
	const Json points = Json::array({{{"type", "volume"}, {"position", 0}, {"value", 0.5}},
		{{"type", "volume"}, {"position", g_sixteenth}, {"value", 1.0}}});
	f.app.call("note.set", {{"part", f.part}, {"notes", Json::array({{{"id", ids[2]}, {"expressions", points}}})}});
	f.app.call("editor.set",
		{{"editor", "window"}, {"showExpression", true}, {"stepInput", true}, {"stepPosition", 10 * g_sixteenth},
			{"range", {{"start", 9 * g_sixteenth}, {"end", 11 * g_sixteenth}}}});
	f.settle();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.has(".key-editor-range", "shown") && !f.has(".key-editor-step-cursor", "off") &&
				!f.elements(noteSelector(ids[2]) + " .key-expression-step").empty();
		}));
	// The whole bar fits before the zoom: the scrollbar is off.
	CHECK(f.has(".key-editor-hscroll", "off"));
	const size_t history = f.app.call("history.get").at("steps").size();

	const auto spans = [&f]
	{
		const Json found = f.elements(".key-editor-hscroll");
		if (found.empty())
			return std::pair<int64_t, int64_t>{-1, -1};
		const Json& attributes = found.at(0).at("attributes");
		return std::pair<int64_t, int64_t>{
			std::stoll(attributes.value("start", "0")), std::stoll(attributes.value("end", "0"))};
	};
	f.tool("zoom");
	f.click(f.at(8, 60));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = spans();
			return !f.has(".key-editor-hscroll", "off") && to - from == g_bar / 2;
		}));
	CHECK(spans().first >= 3 * g_sixteenth);
	CHECK(spans().first <= 5 * g_sixteenth);
	const auto thumbFractions = [&f]
	{
		const Json track = f.box(".key-editor-hscroll-track");
		const Json thumb = f.box(".key-editor-hscroll-thumb");
		return std::make_pair(
			(thumb.at("x").get<double>() - track.at("x").get<double>()) / track.at("width").get<double>(),
			thumb.at("width").get<double>() / track.at("width").get<double>());
	};
	const auto near = [](double left, double right, double tolerance = 1.5)
	{ return std::abs(left - right) <= tolerance; };
	const auto aligned = [&]
	{
		const Json grid = f.box(".key-editor-grid");
		const double gridX = grid.at("x").get<double>();
		const double gridWidth = grid.at("width").get<double>();
		if (gridWidth <= 0.0)
			return false;
		const auto span = spans();
		const int64_t from = span.first;
		const int64_t to = span.second;
		if (to <= from)
			return false;
		const auto xAt = [&](int64_t ticks)
		{ return gridX + ((static_cast<double>(ticks - from) / static_cast<double>(to - from)) * gridWidth); };
		const Json track = f.box(".key-editor-hscroll-track");
		const Json partRow = f.box(".editor-part-row");
		const Json note = f.box(noteSelector(ids[2]));
		const Json band = f.box(".key-editor-range");
		const Json cursor = f.box(".key-editor-step-cursor");
		const Json step = f.box(noteSelector(ids[2]) + " .key-expression-step");
		const Json area = f.box(".controller-lane-area");
		const Json bar = f.box(".controller-bar[note=\"" + std::to_string(ids[2]) + "\"]");
		return near(track.at("x").get<double>(), gridX) && near(track.at("width").get<double>(), gridWidth) &&
			near(partRow.at("x").get<double>(), gridX) && near(partRow.at("width").get<double>(), gridWidth) &&
			near(note.at("x").get<double>(), xAt(8 * g_sixteenth)) &&
			near(band.at("x").get<double>(), xAt(9 * g_sixteenth)) &&
			near(band.at("width").get<double>(), xAt(11 * g_sixteenth) - xAt(9 * g_sixteenth)) &&
			near(cursor.at("x").get<double>(), xAt(10 * g_sixteenth)) &&
			near(step.at("x").get<double>(), xAt(8 * g_sixteenth)) &&
			near(step.at("width").get<double>(), xAt(9 * g_sixteenth) - xAt(8 * g_sixteenth)) &&
			near(area.at("x").get<double>(), gridX) && near(area.at("width").get<double>(), gridWidth) &&
			near(bar.at("x").get<double>(), xAt(8 * g_sixteenth));
	};
	REQUIRE(f.app.waitUntil(aligned));
	{
		const auto [left, width] = thumbFractions();
		const auto [from, to] = spans();
		CHECK(near(width, static_cast<double>(to - from) / static_cast<double>(g_bar), 0.02));
		CHECK(near(left, static_cast<double>(from) / static_cast<double>(g_bar), 0.02));
	}
	const auto gridTarget = [&](double fraction, int pitch)
	{
		const Json grid = f.box(".key-editor-grid");
		const double x = grid.at("x").get<double>() + (fraction * grid.at("width").get<double>());
		const double y = grid.at("y").get<double>() + ((127.5 - pitch) / 128.0 * grid.at("height").get<double>());
		return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
	};

	// Shift and the wheel scroll a tenth of the visible stretch per line; a horizontal wheel does too without Shift;
	// the plain vertical wheel leaves the stretch alone.
	const auto bounds = spans();
	const int64_t start = bounds.first;
	const int64_t end = bounds.second;
	const int64_t length = end - start;
	f.app.ui().wheel(f.window, gridTarget(0.5, 60), 0.0F, 2.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return spans().first == start + std::llround(0.2 * static_cast<double>(length)); }));
	CHECK(spans().second - spans().first == length);
	const auto wheeled = spans();
	f.app.ui().wheel(f.window, gridTarget(0.5, 60), 1.0F, 0.0F, {});
	REQUIRE(f.app.waitUntil(
		[&] { return spans().first == wheeled.first + std::llround(0.1 * static_cast<double>(length)); }));
	CHECK(spans().second - spans().first == length);
	const auto plain = spans();
	// So does a trackpad's swipe that goes a little across.
	f.app.ui().wheel(f.window, gridTarget(0.5, 60), 0.3F, 2.0F, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(spans() == plain);
	// That wheel scrolls the pitches, smoothly over some frames: wait for the note display to rest, so that the
	// points the test aims at below are where they will be.
	{
		double last = f.box(".key-editor-grid").at("y").get<double>();
		int resting = 0;
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const double now = f.box(".key-editor-grid").at("y").get<double>();
				resting = now == last ? resting + 1 : 0;
				last = now;
				return resting >= 5;
			}));
		// The pitch the test aims at back in view: how far the wheel took it depends on the display's height.
		REQUIRE(f.app.appUi().editorWindow()->keyEditor()->scrollToPitch(60));
		f.app.shell().step(std::chrono::milliseconds(0));
	}

	// Scrolling clamps at both ends of the parts' range.
	f.app.ui().wheel(f.window, gridTarget(0.5, 60), 0.0F, 40.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return spans().second == g_bar; }));
	CHECK(spans().first == g_bar - length);
	f.app.ui().wheel(f.window, gridTarget(0.5, 60), 0.0F, -40.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return spans().first == 0; }));
	CHECK(spans().second == length);

	// Dragging the scrollbar's thumb moves the visible stretch, reflects it in the thumb's place and width, and
	// clamps at both ends too.
	const auto point = [](double x, double y)
	{ return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}}; };
	{
		const Json track = f.box(".key-editor-hscroll-track");
		const Json thumb = f.box(".key-editor-hscroll-thumb");
		const double y = thumb.at("y").get<double>() + (thumb.at("height").get<double>() / 2.0);
		const double from = thumb.at("x").get<double>() + (thumb.at("width").get<double>() / 2.0);
		const double to = from + (track.at("width").get<double>() * 0.25);
		f.app.ui().drag(f.window, point(from, y), point(to, y));
		REQUIRE(f.app.waitUntil([&] { return spans().first != 0; }));
		const auto moved = spans();
		CHECK(moved.first > 0);
		CHECK(moved.first < g_bar - length);
		CHECK(moved.second - moved.first == length);
		CHECK(near(static_cast<double>(moved.first),
			(std::lround(to) - std::lround(from)) / track.at("width").get<double>() * g_bar, 2.0));
		const auto [left, width] = thumbFractions();
		CHECK(near(left, static_cast<double>(moved.first) / static_cast<double>(g_bar), 0.02));
		CHECK(near(width, static_cast<double>(length) / static_cast<double>(g_bar), 0.02));
		REQUIRE(f.app.waitUntil(aligned));
		// A click at the moved position draws at the time under the mouse.
		const ui::Target target = gridTarget(0.53, 60);
		const Json grid = f.box(".key-editor-grid");
		const double fraction =
			(target.point.value_or(ui::Point{}).x - grid.at("x").get<double>()) / grid.at("width").get<double>();
		const double raw =
			static_cast<double>(moved.first) + (fraction * static_cast<double>(moved.second - moved.first));
		const auto snapped = static_cast<int64_t>(std::floor(raw / g_sixteenth)) * g_sixteenth;
		f.tool("draw");
		f.click(target);
		REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 5; }));
		int64_t drawn = -1;
		for (const Json& note : f.partNotes())
			if (note.at("pitch") == 60 && note.at("id") != ids[0])
				drawn = note.at("position").get<int64_t>();
		CHECK(drawn == snapped);
		CHECK(f.app.call("history.get").at("steps").size() == history + 1);
		f.tool("objectSelection");
	}
	{
		const Json track = f.box(".key-editor-hscroll-track");
		const Json thumb = f.box(".key-editor-hscroll-thumb");
		const double y = thumb.at("y").get<double>() + (thumb.at("height").get<double>() / 2.0);
		const double from = thumb.at("x").get<double>() + (thumb.at("width").get<double>() / 2.0);
		f.app.ui().drag(f.window, point(from, y), point(from + track.at("width").get<double>(), y));
	}
	REQUIRE(f.app.waitUntil([&] { return spans().second == g_bar; }));
	CHECK(spans().first == g_bar - length);
	{
		const Json track = f.box(".key-editor-hscroll-track");
		const Json thumb = f.box(".key-editor-hscroll-thumb");
		const double y = thumb.at("y").get<double>() + (thumb.at("height").get<double>() / 2.0);
		const double from = thumb.at("x").get<double>() + (thumb.at("width").get<double>() / 2.0);
		f.app.ui().drag(f.window, point(from, y), point(from - track.at("width").get<double>(), y));
	}
	REQUIRE(f.app.waitUntil([&] { return spans().first == 0; }));
	CHECK(spans().second == length);
	// Scrolling changed none of the history: it is view state, no undo step.
	CHECK(f.app.call("history.get").at("steps").size() == history + 1);
}

TEST_CASE("the key editor's horizontal zoom and scroll are independent per editor and undo nothing", "[ui]")
{
	Fixture f({1024, 768});
	f.app.setDpRatio(1.0F);
	f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}, {2 * g_quarter, 67, g_quarter}});
	f.settle();
	const size_t history = f.app.call("history.get").at("steps").size();
	const ui::WindowId window = f.app.appUi().editorWindowId();
	f.app.appUi().showProject();
	const ui::WindowId main = f.app.main().id();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	const auto query = [&](ui::WindowId which, const std::string& selector)
	{ return f.app.ui().dom(which, selector, 0).at("elements"); };
	REQUIRE(f.app.waitUntil([&] { return query(main, ".key-editor .editor-part").size() == 1; }));
	const auto spanOf = [&](ui::WindowId which) -> std::pair<int64_t, int64_t>
	{
		const Json found = query(which, ".key-editor-hscroll");
		if (found.empty())
			return {-1, -1};
		const Json& attributes = found.at(0).at("attributes");
		return {std::stoll(attributes.value("start", "0")), std::stoll(attributes.value("end", "0"))};
	};
	const std::pair<int64_t, int64_t> whole{0, g_bar};
	REQUIRE(f.app.waitUntil([&] { return spanOf(window) == whole; }));
	REQUIRE(f.app.waitUntil([&] { return spanOf(main) == whole; }));
	const auto center = [&](ui::WindowId which, const std::string& selector)
	{
		const Json box = query(which, selector).at(0).at("box");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0))),
				static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0)))}};
	};

	// The editor window zooms and scrolls on its own.
	f.tool("zoom");
	f.click(f.at(8, 60));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = spanOf(window);
			return to - from == g_bar / 2;
		}));
	CHECK(spanOf(main) == whole);
	const auto zoomed = spanOf(window);
	f.app.ui().wheel(window, center(window, ".key-editor-body"), 0.0F, 2.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return spanOf(window).first > zoomed.first; }));
	CHECK(spanOf(window).second - spanOf(window).first == zoomed.second - zoomed.first);
	CHECK(spanOf(main) == whole);
	const auto windowView = spanOf(window);

	// The lower zone's editor zooms and scrolls on its own too.
	f.app.ui().click(main, of(".key-tool[key-tool=zoom]"), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().click(main, center(main, ".key-editor-body"), ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = spanOf(main);
			return to - from == g_bar / 2;
		}));
	CHECK(spanOf(window) == windowView);
	const auto lowerZoomed = spanOf(main);
	f.app.ui().wheel(main, center(main, ".key-editor-body"), 0.0F, 2.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return spanOf(main).first > lowerZoomed.first; }));
	CHECK(spanOf(window) == windowView);
	CHECK(f.app.call("history.get").at("steps").size() == history);
}

TEST_CASE("the in-place editor keeps the project window's timeline and does not scroll horizontally", "[ui]")
{
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}});
	f.settle();
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	ui::EventDisplay& display = f.app.appUi().showProject();
	f.window = f.app.main().id();
	f.app.call("editor.inPlace", {{"tracks", Json::array({f.track})}, {"open", true}});
	const std::string editor = ".in-place-editor[track=\"" + std::to_string(f.track) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(editor + " .key-editor-body").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(editor + " .key-note").size() == 2; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.has(editor + " .key-editor-hscroll", "off"));
	const std::string note = editor + " .key-note[note=\"" + std::to_string(ids[0]) + "\"]";
	const auto timelineX = [&](int64_t ticks)
	{
		const double seconds = display.time().tempo.toSecondsExact(static_cast<double>(ticks));
		const ui::TimelineView& shown = display.view();
		return f.box(".event-area").at("x").get<double>() + ((seconds - shown.start) / shown.scale);
	};
	const Json body = f.box(editor + " .key-editor-body");
	const Json grid = f.box(editor + " .key-editor-grid");
	const ui::Target over{"", 0,
		ui::Point{static_cast<int>(std::lround(grid.at("x").get<double>() + (grid.at("width").get<double>() / 2.0))),
			static_cast<int>(std::lround(body.at("y").get<double>() + (body.at("height").get<double>() / 2.0)))}};
	// Horizontal scrolling over the in-place editor is the project window's: the note stays at its time there.
	const double before = display.view().start;
	f.app.ui().wheel(f.window, over, 0.0F, 5.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return display.view().start != before; }));
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.box(note).at("x").get<double>() - timelineX(0)) <= 1.5; }));
	CHECK(f.has(editor + " .key-editor-hscroll", "off"));
	const double scrolled = display.view().start;
	f.app.ui().wheel(f.window, over, 5.0F, 0.0F, {});
	REQUIRE(f.app.waitUntil([&] { return display.view().start != scrolled; }));
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.box(note).at("x").get<double>() - timelineX(0)) <= 1.5; }));
	CHECK(f.has(editor + " .key-editor-hscroll", "off"));
}

TEST_CASE("the time warp tool adjusts a musical position to the time the mouse is released at", "[ui]")
{
	// Reference manual pp. 1193, 1465-1466: a drag with the time warp tool makes the musical position pressed play at
	// the time of the release (tempo.warp), in one undo step; a click warps nothing.
	Fixture f;
	f.app.call("project.set", {{"tempoTrackActive", true}});
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter}});
	const auto bpm = [&]
	{
		const Json tempo = f.app.call("project.get").at("tempoTrack");
		REQUIRE(!tempo.empty());
		return tempo.at(0).at("bpm").get<double>();
	};
	CHECK(std::abs(bpm() - 120.0) < 1e-6);
	f.tool("timeWarp");
	f.click(f.at(2, 60)); // a click warps nothing
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(bpm() - 120.0) < 1e-6);
	// A drag from 4/16 (a quarter, 24000 samples at 120 BPM) to 12/16 (three quarters, 72000 samples) makes the
	// tempo about 40 BPM: the release's time is not snapped, so the pixel under the mouse counts.
	f.drag(f.at(4, 60), f.at(12, 60));
	REQUIRE(f.app.waitUntil([&] { return std::abs(bpm() - 40.0) < 0.1; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Time Warp");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return std::abs(bpm() - 120.0) < 1e-6; }));
}

TEST_CASE("the trim tool dragged across several notes trims them along its line, with Ctrl a vertical one", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 64, g_quarter}, {0, 62, g_quarter}, {0, 60, g_quarter}});
	// A note of a second part on the line: the trims of both parts go as one undo step.
	const uint64_t track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t second = f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const uint64_t otherId =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 63}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 4; }));
	f.scroll(62);
	const auto other = [&]
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == second)
				return part.at("notes").at(0);
		return Json();
	};
	// Waits until the display shows both parts' notes at their engine lengths, as settle() does for one part.
	const auto settle = [&]
	{
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const auto width = f.box(".key-editor-grid").at("width").get<double>();
				std::vector<std::pair<uint64_t, Json>> notes;
				notes.emplace_back(otherId, other());
				for (const uint64_t id : ids)
					notes.emplace_back(id, f.note(id));
				return std::all_of(notes.begin(), notes.end(),
					[&](const auto& each)
					{
						const Json found = f.elements(noteSelector(each.first));
						return !found.empty() &&
							std::abs(found.at(0).at("box").at("width").get<double>() -
								(each.second.at("length").template get<double>() / g_bar * width)) <= 1.5;
					});
			}));
	};
	f.tool("trim");
	const auto near = [](const Json& value, double sixteenths)
	{ return std::abs(value.get<double>() - (sixteenths * g_sixteenth)) < g_sixteenth / 4.0; };

	// A drag across the chord, from above its top note to below its bottom one, shows a line while it goes on and cuts
	// off each note's end where the line crosses its row (p. 1215): from the row of 65 at the first sixteenth to the
	// row of 59 at the third, the row of 64 is a sixth of the way down, 63 a third, 62 half and 60 five sixths.
	f.app.ui().press(f.window, f.at(1, 65), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(2, 62));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, f.at(3, 59));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.has(".key-editor-trim-line", "shown"));
	f.app.ui().release(f.window, f.at(3, 59), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.has(".key-editor-trim-line", "shown"));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[2]).at("length").get<int64_t>() < g_quarter; }));
	settle();
	CHECK(near(f.note(ids[0]).at("length"), 4.0 / 3.0));
	CHECK(near(f.note(ids[1]).at("length"), 2.0));
	CHECK(near(f.note(ids[2]).at("length"), 8.0 / 3.0));
	CHECK(near(other().at("length"), 5.0 / 3.0));

	// With Alt it cuts off their starts, and with Ctrl (Cmd) along a vertical line at the press, all at one time; one
	// undo step takes back both parts' trims.
	f.app.ui().drag(f.window, f.at(1, 65), f.at(3, 59), {"alt", "ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[2]).at("position").get<int64_t>() > 0; }));
	settle();
	for (const uint64_t id : ids)
		CHECK(near(f.note(id).at("position"), 1.0));
	CHECK(near(other().at("position"), 1.0));
	CHECK(near(f.note(ids[1]).at("length"), 1.0));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[2]).at("position") == 0; }));
	CHECK(f.note(ids[0]).at("position") == 0);
	CHECK(near(f.note(ids[1]).at("length"), 2.0));
	CHECK(other().at("position") == 0);
	CHECK(near(other().at("length"), 5.0 / 3.0));
}

TEST_CASE("the split tool splits the selected notes of every part at one position, undone in one step", "[ui]")
{
	// Reference manual p. 1215: with notes selected, all of them are split at the same position (review of #1480).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {0, 62, g_quarter}});
	const uint64_t track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t second = f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const uint64_t other =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));
	f.scroll(60);
	// The notes of the parts by part, as [position, length] sorted.
	const auto pieces = [&]
	{
		std::vector<std::vector<std::pair<int64_t, int64_t>>> found(2);
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			for (const Json& note : each.at("notes"))
				found.at(each.at("id") == f.part ? 0 : 1)
					.emplace_back(note.at("position").get<int64_t>(), note.at("length").get<int64_t>());
		for (auto& part : found)
			std::sort(part.begin(), part.end());
		return found;
	};
	const auto before = pieces();
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection", Json::array({{{"part", f.part}, {"note", ids[0]}}, {{"part", second}, {"note", other}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 2; }));

	// One click on a selected note splits both selected notes at its position; the unselected one stays whole.
	f.tool("split");
	f.click(f.at(2.2, 60));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 5; }));
	using Pieces = std::vector<std::pair<int64_t, int64_t>>;
	const auto split = pieces();
	CHECK(split[0] == Pieces{{0, 2 * g_sixteenth}, {0, g_quarter}, {2 * g_sixteenth, 2 * g_sixteenth}});
	CHECK(split[1] == Pieces{{0, 2 * g_sixteenth}, {2 * g_sixteenth, 2 * g_sixteenth}});

	// One undo step takes back both parts' splits.
	f.app.call("history.undo");
	CHECK(pieces() == before);
}

TEST_CASE("a gesture's undo step has the same name over notes of one part and of two", "[ui]")
{
	// #2014: one part's edit goes as its lone note.* command, several parts' in a history.transaction, which takes the
	// name the engine gives the lone command's step.
	Fixture f({1200, 800}, "instrument");
	f.app.setDpRatio(0.8F); // the info line's last field fits CI's 1024 pixels
	const uint64_t first = f.add({{0, 60, g_quarter}}).at(0);
	const uint64_t track = f.app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part = f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	const uint64_t second =
		f.app
			.call("note.add",
				{{"part", part},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	// Both tracks have a map with an attribute, for the info line's articulations pop-up menu.
	const Json map = f.app
						 .call("articulationMap.add",
							 {{"name", "Strings"}, {"groups", {"Length"}},
								 {"articulations", {{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}}}}})
						 .at("map")
						 .at("id");
	for (const uint64_t each : {f.track, track})
		f.app.call("track.set", {{"track", each}, {"articulationMap", map}});
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, part}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	f.scroll(62);
	// The notes' boxes, rounded, to wait for the display to show the notes as they were after an undo.
	const auto boxes = [&f]
	{
		std::vector<std::pair<long, long>> found;
		for (const Json& each : f.elements(".key-note"))
			found.emplace_back(
				std::lround(each.at("box").at("x").get<double>()), std::lround(each.at("box").at("y").get<double>()));
		std::sort(found.begin(), found.end());
		return found;
	};
	const auto shown = boxes();

	// The gesture on the first note, selected alone or with the second one: a click in the empty grid gives the note
	// display the keyboard focus, then the view selects them, so that the gesture's press is no double click. Returns
	// the gesture's undo step's name, after undoing it.
	const auto name = [&](bool both, const std::function<void()>& gesture)
	{
		f.tool("objectSelection");
		f.click(f.at(12.5, 70));
		REQUIRE(f.app.waitUntil([&] { return f.selection().empty(); }));
		Json selection = {{{"part", f.part}, {"note", first}}};
		if (both)
			selection.push_back({{"part", part}, {"note", second}});
		f.app.call("editor.set", {{"editor", "window"}, {"selection", selection}});
		REQUIRE(f.app.waitUntil([&] { return f.selection().size() == (both ? 2U : 1U); }));
		REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == (both ? 2U : 1U); }));
		REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-info", "multiple") == both; }));
		const auto position = f.app.call("history.get").at("position").get<size_t>();
		gesture();
		REQUIRE(f.app.waitUntil([&] { return f.app.call("history.get").at("position") == position + 1; }));
		const Json history = f.app.call("history.get");
		const std::string action = history.at("steps").at(position).at("action").get<std::string>();
		f.app.call("history.undo");
		REQUIRE(f.app.waitUntil([&] { return boxes() == shown; }));
		return action;
	};
	const auto same = [&](const std::string& expected, const std::function<void()>& gesture)
	{
		INFO(expected);
		CHECK(name(false, gesture) == expected);
		CHECK(name(true, gesture) == expected);
	};
	// A move or resize in the editor sets the notes' values (note.set); a move onto another in-place editor moves them
	// there (note.move, "Move notes", tests/inplaceeditor_ui_tests.cpp).
	same("Change notes", [&] { f.drag(f.at(2, 60), f.at(6, 60)); });
	same("Change notes", [&] { f.drag(f.at(3.9, 60), f.at(6, 60)); });
	same("Remove notes", [&] { f.app.ui().key(f.window, "Delete"); });
	same("Change notes", [&] { f.app.ui().key(f.window, "Up"); });
	same("Split notes",
		[&]
		{
			f.tool("split");
			f.click(f.at(2, 60));
		});
	// Articulations typed on the info line and chosen from its pop-up menu.
	same("Change notes",
		[&]
		{
			f.click(of(".key-editor-info textdisplay[field=articulations]"), 2);
			f.app.ui().key(f.window, "Mod+A");
			f.app.ui().text(f.window, "Staccato");
			f.app.ui().key(f.window, "Enter");
		});
	same("Change notes",
		[&]
		{
			f.click(of(".key-editor-info button.articulation-menu"));
			const std::string staccato = "#key-articulations-menu menuitem[articulation=Staccato]";
			REQUIRE(f.app.waitUntil(
				[&]
				{
					const Json found = f.elements(staccato);
					return !found.empty() && found.at(0).at("visible") == true;
				}));
			f.click(of(staccato));
		});
	// The erase tool's click deletes the note clicked alone; its drag is the drum editor's drumstick
	// (tests/drumeditor_ui_tests.cpp).
	CHECK(name(true,
			  [&]
			  {
				  f.tool("erase");
				  f.click(of(noteSelector(first)));
			  }) == "Remove notes");
}

TEST_CASE("a right click in the note display opens the toolbox, by the setting and modifiers", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}});
	const auto rightClick = [&f](const ui::Target& target, const std::vector<std::string>& modifiers)
	{
		f.app.ui().click(f.window, target, ui::MouseButton::Right, 1, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto toolbox = [&f] { return f.elements("#key-editor-toolbox").at(0).at("visible").get<bool>(); };
	const auto tool = [&f] { return f.app.appUi().editorWindow()->keyEditor()->tool(); };
	const auto checkedTool = [&f]
	{
		const Json checked = f.elements("#key-editor-toolbox > menuitem[checked]");
		return checked.size() == 1 ? checked.at(0).at("attributes").at("key-tool").get<std::string>() : std::string();
	};

	const auto noteMenu = [&f] { return f.elements("#key-note-menu").at(0).at("visible").get<bool>(); };
	// Off, as by default: with a modifier key the toolbox, the toolbar's tools at the mouse (reference manual p. 65),
	// the tool chosen checked; without one the note context menu.
	rightClick(f.at(8, 70), {});
	CHECK(!toolbox());
	CHECK(noteMenu());
	f.app.ui().key(f.window, "Escape"); // the open menu covers the point
	f.app.shell().step(std::chrono::milliseconds(0));
	rightClick(f.at(8, 70), {"shift"});
	REQUIRE(toolbox());
	CHECK(!noteMenu());
	CHECK(f.elements("#key-editor-toolbox > menuitem").size() == 11); // with the range, zoom and time warp tools (#679)
	CHECK(checkedTool() == "objectSelection");
	// A tool in it chooses the tool, as the toolbar does, and closes it; the check moves in the toolbar and in the
	// toolbox.
	f.click(of("#key-editor-toolbox > menuitem[key-tool=draw]"));
	CHECK(tool() == ui::KeyTool::Draw);
	CHECK(f.has(".key-tool[key-tool=draw]", "checked"));
	CHECK(!f.has(".key-tool[key-tool=objectSelection]", "checked"));
	CHECK(!toolbox());
	rightClick(f.at(8, 70), {"shift"});
	REQUIRE(toolbox());
	CHECK(checkedTool() == "draw");
	f.click(of("#key-editor-toolbox > menuitem[key-tool=draw]"));
	CHECK(!toolbox());
	// A tool chosen in the toolbar moves the check in the toolbox too.
	f.click(of(".key-tool[key-tool=line]"));
	CHECK(tool() == ui::KeyTool::Line);
	CHECK(f.has(".key-tool[key-tool=line]", "checked"));
	CHECK(!f.has(".key-tool[key-tool=draw]", "checked"));
	rightClick(f.at(8, 70), {"shift"});
	REQUIRE(toolbox());
	CHECK(checkedTool() == "line");
	f.click(of("#key-editor-toolbox > menuitem[key-tool=line]"));
	CHECK(!toolbox());

	// On: a right click without a modifier opens it, also on a note, which it leaves unselected.
	f.app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", true}});
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			return f.elements(".key-editor-grid").at(0).at("attributes").value("contextmenu", "") ==
				"key-editor-toolbox";
		}));
	rightClick(of(noteSelector(ids[0])), {});
	REQUIRE(toolbox());
	CHECK(!noteMenu());
	CHECK(f.selection().empty());
	f.click(of("#key-editor-toolbox > menuitem[key-tool=erase]"));
	CHECK(tool() == ui::KeyTool::Erase);
	CHECK(f.partNotes().size() == 1);
	rightClick(f.at(8, 70), {"ctrl"});
	CHECK(!toolbox());
	CHECK(noteMenu());
	f.app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", false}});
}

TEST_CASE("the transpose palette and the info line edit the selected notes", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}});
	CHECK(f.has(".key-editor-info", "empty"));
	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	// The info line shows the first selected note, in another color with several (p. 1199). The engine's selection
	// comes before the display's: the first click's editor.changed can show one note selected again until the
	// second's arrives, so a palette click before that would transpose only the first.
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-info", "multiple"); }));
	CHECK(f.elements(".key-editor-info textdisplay[field=pitch]").at(0).at("attributes").at("value") == "C3");
	CHECK(
		f.elements(".key-editor-info textdisplay[field=start]").at(0).at("attributes").at("value") == "0001.01.01.000");
	CHECK(f.elements(".key-editor-info textdisplay[field=velocity]").at(0).at("attributes").at("value") == "64");

	// Move Up, Move Down More (p. 1195).
	f.click(of(".key-transpose[semitones=\"1\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("pitch") == 65; }));
	f.settle();
	CHECK(f.note(ids[0]).at("pitch") == 61);
	f.click(of(".key-transpose[semitones=\"-12\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 49; }));
	f.settle();
	CHECK(f.note(ids[1]).at("pitch") == 53);

	// Typing a pitch moves every selected note by as much as the first one.
	f.click(of(".key-editor-info textdisplay[field=pitch]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "C3");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 60; }));
	f.settle();
	CHECK(f.note(ids[1]).at("pitch") == 64);
}

TEST_CASE("the info line shows and changes the voice assigned to a note", "[ui]")
{
	// Reference manual p. 1342 (#3372).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}});
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", ids[1]}, {"voice", 2}}}}});
	// The info line clips what doesn't fit the window: the fields before Voice make room for it, as a user's Setup
	// would.
	for (const char* section :
		{"start", "end", "length", "pitch", "articulations", "lyric", "velocity", "releaseVelocity"})
		f.app.appUi().docking().setSectionHidden("editorWindow", "keyEditorInfoLine", section, true);
	const auto shows = [&f](const std::string& voice)
	{
		return f.app.waitUntil(
			[&]
			{
				return f.elements(".key-editor-info select[field=voice]")
						   .at(0)
						   .at("attributes")
						   .value("value", std::string()) == voice;
			});
	};
	f.click(of(noteSelector(ids[0])));
	REQUIRE(shows("-1"));
	f.click(of(noteSelector(ids[1])));
	REQUIRE(shows("2"));
	// From tenor to bass.
	const std::string voice = ".key-editor-info select[field=voice]";
	f.click(of(voice));
	f.app.ui().key(f.window, "Down");
	f.click(of(voice));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).value("voice", -1) == 3; }));
	CHECK(f.note(ids[0]).value("voice", -1) == -1);
}

TEST_CASE("a start typed on the info line before the part's start moves the selected notes as far as it", "[ui]")
{
	Fixture f;
	f.app.call("midiPart.set", {{"part", f.part}, {"position", g_bar}});
	const std::vector<uint64_t> ids = f.add({{g_quarter, 60, g_quarter}, {2 * g_quarter, 64, g_quarter}});
	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor-info", "multiple"); }));
	CHECK(
		f.elements(".key-editor-info textdisplay[field=start]").at(0).at("attributes").at("value") == "0002.02.01.000");
	f.click(of(".key-editor-info textdisplay[field=start]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "1.3.1.0");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("position") == 0; }));
	f.settle();
	CHECK(f.note(ids[1]).at("position") == g_quarter);
}

TEST_CASE("the key editor's info line shows and takes the times in the editor's ruler time format", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{g_quarter, 60, g_quarter}});
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[0]}; }));
	const auto info = [&](const char* field)
	{
		return f.elements(std::string(".key-editor-info textdisplay[field=") + field + "]")
			.at(0)
			.at("attributes")
			.at("value");
	};
	// At first the project's primary time format (pp. 69, 1132): bars and beats.
	CHECK(info("start") == "0001.02.01.000");
	CHECK(info("end") == "0001.03.01.000");
	CHECK(info("length") == "0000.01.00.000");

	// The editor's own format (editor.set timeFormat, p. 1132): seconds at 120 BPM, a quarter half a second.
	f.app.call("editor.set", {{"editor", "window"}, {"timeFormat", "seconds"}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("timeFormat") == "seconds"; }));
	REQUIRE(f.app.waitUntil([&] { return info("start") == "0:00:00.500"; }));
	CHECK(info("end") == "0:00:01.000");
	CHECK(info("length") == "0:00:00.500");

	// A start typed in the format moves the selected note (p. 1199).
	f.click(of(".key-editor-info textdisplay[field=start]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "0:00:01.500");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("position") == 3 * g_quarter; }));
	REQUIRE(f.app.waitUntil([&] { return info("start") == "0:00:01.500"; }));

	// "project" follows the project's primary time format again (p. 69): samples, 1.5 s at 48000 Hz.
	f.app.call("editor.set", {{"editor", "window"}, {"timeFormat", "project"}});
	f.app.call("project.setTimeFormat", {{"timeFormat", "samples"}});
	REQUIRE(f.app.waitUntil([&] { return info("start") == "72000"; }));
	CHECK(info("length") == "24000"); // half a second

	// User frames use the user frame rate setting: 1.5 seconds is 45 frames at 30 fps, 36 at 24.
	f.app.call("editor.set", {{"editor", "window"}, {"timeFormat", "userFrames"}});
	REQUIRE(f.app.waitUntil([&] { return info("start") == "00:00:01:15"; }));
	f.app.call("settings.set", {{"key", "transport.userFramesPerSecond"}, {"value", 24}});
	REQUIRE(f.app.waitUntil([&] { return info("start") == "00:00:01:12"; }));
}

TEST_CASE("Up and Down transpose the selected notes, Delete and Backspace delete them", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids =
		f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}, {2 * g_quarter, 67, g_quarter}});
	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	// By a semitone, with Shift by an octave (p. 1214).
	f.app.ui().key(f.window, "Up");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("pitch") == 65; }));
	f.settle();
	CHECK(f.note(ids[0]).at("pitch") == 61);
	f.app.ui().key(f.window, "Shift+Down");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 49; }));
	f.settle();
	f.app.ui().key(f.window, "Shift+Up");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 61; }));
	f.settle();
	f.app.ui().key(f.window, "Down");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 60; }));
	f.settle();
	CHECK(f.note(ids[1]).at("pitch") == 64);
	CHECK(f.note(ids[2]).at("pitch") == 67);

	// Delete removes the selected notes in one step; after its undo Backspace does too.
	f.app.ui().key(f.window, "Delete");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
	f.click(of(noteSelector(ids[2])));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[2]}; }));
	f.app.ui().key(f.window, "Backspace");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[2]).is_null(); }));
	f.settle();
	CHECK(f.partNotes().size() == 2);

	// They are key commands of the key editor's focus zone (#679), which the Key Commands dialog binds to other keys:
	// with Transpose Up on J, J transposes, and Up does nothing more.
	f.app.call("settings.set",
		{{"key", "ui.keyCommands"}, {"value", {{{"command", "keyEditor.transposeUp"}, {"keys", {"J"}}}}}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.keys().keysFor("keyEditor.transposeUp") == std::vector<std::string>{"J"}; }));
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[0]}; }));
	f.app.ui().key(f.window, "J");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 61; }));
	f.settle();
	f.app.ui().key(f.window, "Shift+Down");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 49; }));
	f.settle();
	f.app.ui().key(f.window, "Up");
	f.app.call("engine.version"); // the engine has what the UI sent before
	CHECK(f.note(ids[0]).at("pitch") == 49);
	CHECK(f.note(ids[1]).at("pitch") == 64);
}

TEST_CASE("Mute and Unmute as key commands mute and unmute the selected notes of several parts", "[ui]")
{
	// Reference manual pp. 1139, 1243: edit.mute and edit.unmute set the selected notes' mute through note.set, the
	// notes of several parts in one undo step, as key commands of the key editor's focus zone (#2342).
	Fixture f;
	const std::vector<uint64_t> ids =
		f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}, {2 * g_quarter, 67, g_quarter}});
	// A note of a second part, selected with the first part's: both parts' notes go as one undo step.
	const uint64_t track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t second = f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const uint64_t otherId =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 63}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 4; }));
	f.scroll(63);
	const std::vector<uint64_t> all = {ids[0], ids[1], ids[2], otherId};
	const auto muted = [&](uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			for (const Json& note : part.at("notes"))
				if (note.at("id").get<uint64_t>() == id)
					return note.value("mute", false);
		return false;
	};
	const auto anyMuted = [&] { return std::any_of(all.begin(), all.end(), [&](uint64_t id) { return muted(id); }); };
	const auto allMuted = [&] { return std::all_of(all.begin(), all.end(), [&](uint64_t id) { return muted(id); }); };
	// Selects the four notes: a click on the empty grid deselects, and a shift click toggles a note in the selection,
	// so the selection starts from the empty grid's click.
	const auto selectAll = [&]
	{
		f.click(f.at(2, 61));
		f.click(of(noteSelector(ids[0])));
		for (const uint64_t id : {ids[1], ids[2], otherId})
			f.click(of(noteSelector(id)), 1, {"shift"});
		REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 4; }));
	};
	// Shift+M mutes the selected notes of both parts, dimmed, in one undo step.
	selectAll();
	f.app.ui().key(f.window, "Shift+M");
	REQUIRE(f.app.waitUntil([&] { return allMuted() && f.has(noteSelector(ids[0]), "muted"); }));
	CHECK(f.has(noteSelector(otherId), "muted"));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return !anyMuted(); })); // the mute was one undo step

	// Muted again, Shift+U unmutes them, also in one undo step.
	selectAll();
	f.app.ui().key(f.window, "Shift+M");
	REQUIRE(f.app.waitUntil(allMuted));
	selectAll();
	f.app.ui().key(f.window, "Shift+U");
	REQUIRE(f.app.waitUntil([&] { return !anyMuted() && !f.has(noteSelector(ids[0]), "muted"); }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(allMuted)); // the unmute was one undo step
}

TEST_CASE("Edit > Mute and Unmute in the editor window's menu bar mute and unmute the selected notes", "[ui]")
{
	// Reference manual pp. 1139, 1243 (#2342): the editor window's menu bar's Mute and Unmute run in the focused
	// element's zone, the key editor's, so they mute and unmute the selected notes as the key commands do.
	Fixture f;
	// The editor window's menu bar is hidden where the title bar shows it (#2092), so the test shows it.
	f.app.appUi().docking().setVisible("editorWindow", "menuBar", true);
	const std::vector<uint64_t> ids =
		f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}, {2 * g_quarter, 67, g_quarter}});
	// A note of a second part, selected with the first part's: both parts' notes go as one undo step.
	const uint64_t track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t second = f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const uint64_t otherId =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 63}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 4; }));
	f.scroll(63);
	const std::vector<uint64_t> all = {ids[0], ids[1], ids[2], otherId};
	const auto muted = [&](uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			for (const Json& note : part.at("notes"))
				if (note.at("id").get<uint64_t>() == id)
					return note.value("mute", false);
		return false;
	};
	const auto anyMuted = [&] { return std::any_of(all.begin(), all.end(), [&](uint64_t id) { return muted(id); }); };
	const auto allMuted = [&] { return std::all_of(all.begin(), all.end(), [&](uint64_t id) { return muted(id); }); };
	// Selects the four notes: a click on the empty grid deselects, and a shift click toggles a note in the selection,
	// so the selection starts from the empty grid's click.
	const auto selectAll = [&]
	{
		f.click(f.at(2, 61));
		f.click(of(noteSelector(ids[0])));
		for (const uint64_t id : {ids[1], ids[2], otherId})
			f.click(of(noteSelector(id)), 1, {"shift"});
		REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 4; }));
	};
	const auto shown = [&f](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).value("visible", false);
	};
	const auto menu = [&f, &shown](const std::string& command)
	{
		const std::string button = "#menu-bar button[menu=edit-menu]";
		INFO(command);
		REQUIRE(f.app.waitUntil([&] { return shown(button); }));
		f.click(of(button));
		const std::string item = "menuitem[command=\"" + command + "\"]";
		REQUIRE(f.app.waitUntil([&] { return shown(item); }));
		f.click(of(item));
	};
	// Edit > Mute mutes the selected notes of both parts, dimmed, in one undo step.
	selectAll();
	menu("edit.mute");
	REQUIRE(f.app.waitUntil([&] { return allMuted() && f.has(noteSelector(ids[0]), "muted"); }));
	CHECK(f.has(noteSelector(otherId), "muted"));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return !anyMuted(); })); // the mute was one undo step

	// Muted again, Edit > Unmute unmutes them, also in one undo step.
	selectAll();
	menu("edit.mute");
	REQUIRE(f.app.waitUntil(allMuted));
	selectAll();
	menu("edit.unmute");
	REQUIRE(f.app.waitUntil([&] { return !anyMuted() && !f.has(noteSelector(ids[0]), "muted"); }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(allMuted)); // the unmute was one undo step
}

TEST_CASE("the lower zone's key editor takes Shift+M, and the project window's Edit > Mute mutes its notes", "[ui]")
{
	// Reference manual pp. 1139, 1243 (#2342): in the lower zone the key commands act on the key editor's selected
	// notes, and so does the project window's own Edit > Mute while that editor has the focus, not the project
	// window's selected part.
	Fixture f({1024, 768});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	ui::EventDisplay& display = f.app.appUi().showProject();
	f.window = f.app.main().id();
	const uint64_t other = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	// A second part, selected in the project window instead of the notes the lower zone's key editor shows.
	const uint64_t otherPart = f.app.call("midiPart.add", {{"track", other}, {"position", 0}, {"length", g_bar}})
								   .at("part")
								   .at("id")
								   .get<uint64_t>();
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}})}});
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	const uint64_t second = added.at("notes").at(1).at("id").get<uint64_t>();
	const uint64_t otherNote =
		f.app
			.call("note.add",
				{{"part", otherPart},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 67}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	// Keep Editor Contents (p. 1153): the editor keeps its parts when the project window's selection changes, so
	// selecting another part below leaves the notes it shows alone.
	f.app.call("editor.set", {{"editor", "lower"}, {"keepContents", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			ui::MidiEditor* editor = f.app.appUi().lowerZoneEditor();
			return editor != nullptr && editor->keyEditor() != nullptr && editor->keyEditor()->scrollToPitch(60);
		}));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto selected = [&f] { return f.app.call("editor.get", {{"editor", "lower"}}).at("selection").size(); };
	const auto muted = [&](uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			for (const Json& note : part.at("notes"))
				if (note.at("id").get<uint64_t>() == id)
					return note.value("mute", false);
		return false;
	};
	const auto allMuted = [&] { return muted(first) && muted(second); };
	const auto partMuted = [&](uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == id)
				return part.value("mute", false);
		return false;
	};
	// Selects both notes: a click on the empty grid deselects, and a shift click toggles a note in the selection, so
	// the selection starts from the empty grid's click.
	const auto selectBoth = [&]
	{
		f.click(f.at(2, 61));
		f.click(of(noteSelector(first)));
		f.click(of(noteSelector(second)), 1, {"shift"});
		REQUIRE(f.app.waitUntil([&] { return selected() == 2; }));
	};
	// Shift+M in the lower zone mutes the selected notes, in one undo step.
	selectBoth();
	f.app.ui().key(f.window, "Shift+M");
	REQUIRE(f.app.waitUntil(allMuted));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return !muted(first) && !muted(second); }));

	// The project window's own Edit > Mute, with the lower zone's key editor focused and another part selected in
	// the project window: it mutes the key editor's notes, not the project window's selected part, whose own mute
	// stays false.
	display.select({otherPart});
	f.app.shell().step(std::chrono::milliseconds(0));
	selectBoth();
	const auto shown = [&f](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).value("visible", false);
	};
	const std::string button = "#menu-bar button[menu=edit-menu]";
	INFO("Edit > Mute");
	REQUIRE(f.app.waitUntil([&] { return shown(button); }));
	f.click(of(button));
	const std::string item = "#edit-menu menuitem[command=\"edit.mute\"]";
	REQUIRE(f.app.waitUntil([&] { return shown(item); }));
	f.click(of(item));
	REQUIRE(f.app.waitUntil(allMuted));
	CHECK(!muted(otherNote));
	CHECK(!partMuted(otherPart));
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});
}

TEST_CASE("Right and Left Arrow move the step input cursor while step input is on", "[ui]")
{
	// Reference manual p. 1220: key commands of the key editor's focus zone (#679).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}});
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 1; }));
	f.app.call("editor.set", {{"editor", "window"}, {"stepInput", true}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-editor-step-cursor", "off"); }));
	const auto position = [&f] { return f.app.call("editor.get", {{"editor", "window"}}).at("stepPosition"); };
	REQUIRE(position() == 0);
	constexpr int64_t step = g_quarter / 4; // the quantize grid's 1/16
	f.app.ui().key(f.window, "Right");
	REQUIRE(f.app.waitUntil([&] { return position() == step; }));
	f.app.ui().key(f.window, "Right");
	REQUIRE(f.app.waitUntil([&] { return position() == 2 * step; }));
	f.app.ui().key(f.window, "Left");
	REQUIRE(f.app.waitUntil([&] { return position() == step; }));
	CHECK(f.app.keys().keysFor("keyEditor.stepRight") == std::vector<std::string>{"Right"});
	CHECK(f.app.keys().keysFor("keyEditor.stepLeft") == std::vector<std::string>{"Left"});
}

TEST_CASE("with the on-screen keyboard open, Delete and Backspace still delete the selected notes", "[ui]")
{
	// The on-screen keyboard takes the keys of the key commands, except the reference's exceptions, Delete among them
	// (p. 332).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}});
	f.app.ui().key(f.window, "Alt+K");
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().keyboard() != nullptr; }));
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[0]}; }));
	f.app.ui().key(f.window, "Delete");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).is_null(); }));
	f.click(of(noteSelector(ids[1])));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[1]}; }));
	f.app.ui().key(f.window, "Backspace");
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).is_null(); }));
	CHECK(f.app.appUi().keyboard() != nullptr);
}

TEST_CASE("in the lower zone Up, Down, Delete, Mod+X and Mod+C don't edit the project window's selection", "[ui]")
{
	// The keys are bound in the project window's focus zone too: Delete to edit.delete, Up and Down to
	// track.selectPrevious and track.selectNext. The note display takes them first (p. 1214). Mod+X and Mod+C, edit.cut
	// and edit.copy, take the project window's selected events only while it has the focus (#1910).
	Fixture f({1024, 768});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	ui::EventDisplay& display = f.app.appUi().showProject();
	f.window = f.app.main().id();
	const uint64_t other = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}})}});
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			ui::MidiEditor* editor = f.app.appUi().lowerZoneEditor();
			return editor != nullptr && editor->keyEditor() != nullptr && editor->keyEditor()->scrollToPitch(60);
		}));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto selected = [&f] { return f.app.call("editor.get", {{"editor", "lower"}}).at("selection").size(); };
	f.click(of(noteSelector(first)));
	REQUIRE(f.app.waitUntil([&] { return selected() == 1; }));
	// The part and the other track selected in the project window.
	display.select({f.part});
	f.app.appUi().trackList()->select({other});
	f.app.shell().step(std::chrono::milliseconds(0));

	f.app.ui().key(f.window, "Up");
	REQUIRE(f.app.waitUntil([&] { return f.note(first).at("pitch") == 61; }));
	f.settle();
	CHECK(f.app.appUi().trackList()->selection() == std::vector<uint64_t>{other});

	f.app.ui().key(f.window, "Delete");
	REQUIRE(f.app.waitUntil([&] { return f.note(first).is_null(); }));
	f.settle();
	CHECK(f.partNotes().size() == 1);
	CHECK(display.selection() == std::vector<uint64_t>{f.part});

	// The part being edited stays, and nothing is copied.
	const auto parts = [&f] { return f.app.call("project.get").at("midiParts").size(); };
	const size_t before = parts();
	f.app.ui().key(f.window, "Mod+X");
	f.app.ui().key(f.window, "Mod+C");
	f.settle();
	CHECK(parts() == before);
	CHECK(f.partNotes().size() == 1);
	CHECK(display.selection() == std::vector<uint64_t>{f.part});
	CHECK(!display.canRun("edit.paste"));
}

TEST_CASE("Mod+X and Mod+V in the editor window cut and paste the selected notes at the project cursor", "[ui]")
{
	// Reference manual pp. 1133, 1156, 1189: keyEditor.cut and keyEditor.paste in the note display's focus zone, each
	// one undo step, Paste at the project cursor.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}});
	const auto stepName = [&]
	{
		const Json history = f.app.call("history.get");
		return history.at("steps").at(history.at("steps").size() - 1).at("action").get<std::string>();
	};
	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	const size_t steps = f.app.call("history.get").at("position").get<size_t>();
	f.app.ui().key(f.window, "Mod+X");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().empty(); }));
	CHECK(stepName() == "Cut");
	CHECK(f.app.call("history.get").at("position") == steps + 1);
	CHECK(f.app.call("note.clipboard").at("notes") == 2);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));

	// Paste lands the copied notes at the project cursor, keeping their spacing, as new notes.
	f.app.call("transport.locate", {{"position", 24000}}); // a quarter at 120 BPM, 48000 samples a second
	f.click(f.at(8, 61));
	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	CHECK(stepName() == "Paste");
	std::vector<std::pair<int64_t, int>> pasted;
	for (const Json& note : f.partNotes())
		if (note.at("id") != ids[0] && note.at("id") != ids[1])
			pasted.emplace_back(note.at("position").get<int64_t>(), note.at("pitch").get<int>());
	std::sort(pasted.begin(), pasted.end());
	CHECK(pasted == std::vector<std::pair<int64_t, int>>{{g_quarter, 60}, {2 * g_quarter, 64}});
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));

	// The editor window's Edit menu acts on the notes too.
	f.app.appUi().docking().setVisible("editorWindow", "menuBar", true);
	const auto shown = [&f](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).value("visible", false);
	};
	const auto menu = [&](const std::string& command)
	{
		const std::string button = "#menu-bar button[menu=edit-menu]";
		REQUIRE(f.app.waitUntil([&] { return shown(button); }));
		f.click(of(button));
		const std::string item = "#edit-menu menuitem[command=\"" + command + "\"]";
		REQUIRE(f.app.waitUntil([&] { return shown(item); }));
		f.click(of(item));
	};
	f.click(f.at(8, 61));
	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	menu("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("note.clipboard").at("notes") == 2; }));
	f.click(f.at(8, 61));
	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	menu("edit.cut");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().empty(); }));
	CHECK(stepName() == "Cut");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
}

TEST_CASE(
	"Mod+X and Mod+V in the lower zone cut and paste the key editor's notes, not the project window's events", "[ui]")
{
	// Reference manual pp. 1133, 1156, 1189: the key editor zone takes Mod+X and Mod+V from the project window's
	// edit.cut and edit.paste, which would edit the selected events there.
	Fixture f({1024, 768});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	ui::EventDisplay& display = f.app.appUi().showProject();
	f.window = f.app.main().id();
	const uint64_t otherTrack = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherPart = f.app.call("midiPart.add", {{"track", otherTrack}, {"position", 0}, {"length", g_bar}})
								   .at("part")
								   .at("id")
								   .get<uint64_t>();
	f.app.call("note.add",
		{{"part", otherPart}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 67}, {"velocity", 0.5}}}}});
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}})}});
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	const uint64_t second = added.at("notes").at(1).at("id").get<uint64_t>();
	const auto notesIn = [&](uint64_t part)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				return each.at("notes").size();
		return size_t{0};
	};
	const size_t parts = f.app.call("project.get").at("midiParts").size();
	const auto stepName = [&]
	{
		const Json history = f.app.call("history.get");
		return history.at("steps").at(history.at("steps").size() - 1).at("action").get<std::string>();
	};
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	f.app.call("editor.set", {{"editor", "lower"}, {"keepContents", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			ui::MidiEditor* editor = f.app.appUi().lowerZoneEditor();
			return editor != nullptr && editor->keyEditor() != nullptr && editor->keyEditor()->scrollToPitch(60);
		}));
	f.app.shell().step(std::chrono::milliseconds(0));

	// Copy another part to the project window's clipboard: Mod+V in the project window would paste it onto the tracks.
	display.select({otherPart});
	Rml::Element* zone = f.app.main().context().GetDocument(0)->GetElementById("main-zone");
	REQUIRE(zone != nullptr);
	REQUIRE(zone->Focus());
	f.app.ui().key(f.window, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return display.canRun("edit.paste"); }));

	// A click on the empty grid deselects, so that the selection is the two notes clicked next.
	const auto selected = [&f] { return f.app.call("editor.get", {{"editor", "lower"}}).at("selection").size(); };
	f.click(f.at(8, 61));
	f.click(of(noteSelector(first)));
	f.click(of(noteSelector(second)), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return selected() == 2; }));
	const size_t cutting = f.app.call("history.get").at("position").get<size_t>();
	f.app.ui().key(f.window, "Mod+X");
	REQUIRE(f.app.waitUntil([&] { return notesIn(f.part) == 0; }));
	CHECK(stepName() == "Cut");
	CHECK(f.app.call("history.get").at("position") == cutting + 1);
	CHECK(notesIn(otherPart) == 1);
	CHECK(f.app.call("project.get").at("midiParts").size() == parts);
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});
	CHECK(display.canRun("edit.paste"));

	// Paste inserts the notes at the project cursor into the edited part, not the copied part of the project window.
	f.app.call("transport.locate", {{"position", 24000}});
	f.click(f.at(8, 60));
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return notesIn(f.part) == 2; }));
	CHECK(stepName() == "Paste");
	CHECK(f.app.call("history.get").at("position") == cutting + 2);
	CHECK(notesIn(otherPart) == 1);
	CHECK(f.app.call("project.get").at("midiParts").size() == parts);
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});
	CHECK(display.canRun("edit.paste"));
	std::vector<std::pair<int64_t, int>> pasted;
	for (const Json& note : f.partNotes())
		pasted.emplace_back(note.at("position").get<int64_t>(), note.at("pitch").get<int>());
	std::sort(pasted.begin(), pasted.end());
	CHECK(pasted == std::vector<std::pair<int64_t, int>>{{g_quarter, 60}, {2 * g_quarter, 64}});
	// Each is one undo step.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return notesIn(f.part) == 0; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return notesIn(f.part) == 2; }));
}

TEST_CASE("Edit > Cut, Copy and Paste act on the selected notes of the focused key editor", "[ui]")
{
	// Reference manual pp. 1133, 1156, 1189, 1139: the project window's Edit menu takes the lower zone's selected
	// notes while its key editor has the focus, as Mute and Unmute do, not the project window's selected part.
	Fixture f({1024, 768});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	ui::EventDisplay& display = f.app.appUi().showProject();
	f.window = f.app.main().id();
	const uint64_t otherTrack = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherPart = f.app.call("midiPart.add", {{"track", otherTrack}, {"position", 0}, {"length", g_bar}})
								   .at("part")
								   .at("id")
								   .get<uint64_t>();
	f.app.call("note.add",
		{{"part", otherPart}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 67}, {"velocity", 0.5}}}}});
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}})}});
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	const uint64_t second = added.at("notes").at(1).at("id").get<uint64_t>();
	const auto notesIn = [&](uint64_t part)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				return each.at("notes").size();
		return size_t{0};
	};
	const size_t parts = f.app.call("project.get").at("midiParts").size();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	f.app.call("editor.set", {{"editor", "lower"}, {"keepContents", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			ui::MidiEditor* editor = f.app.appUi().lowerZoneEditor();
			return editor != nullptr && editor->keyEditor() != nullptr && editor->keyEditor()->scrollToPitch(60);
		}));
	f.app.shell().step(std::chrono::milliseconds(0));
	display.select({otherPart});
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto selected = [&f] { return f.app.call("editor.get", {{"editor", "lower"}}).at("selection").size(); };
	const auto selectBoth = [&]
	{
		f.click(f.at(8, 61));
		f.click(of(noteSelector(first)));
		f.click(of(noteSelector(second)), 1, {"shift"});
		REQUIRE(f.app.waitUntil([&] { return selected() == 2; }));
	};
	const auto shown = [&f](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).value("visible", false);
	};
	const auto menu = [&](const std::string& command)
	{
		const std::string button = "#menu-bar button[menu=edit-menu]";
		INFO(command);
		REQUIRE(f.app.waitUntil([&] { return shown(button); }));
		f.click(of(button));
		const std::string item = "#edit-menu menuitem[command=\"" + command + "\"]";
		REQUIRE(f.app.waitUntil([&] { return shown(item); }));
		f.click(of(item));
	};
	const auto stepName = [&]
	{
		const Json history = f.app.call("history.get");
		return history.at("steps").at(history.at("steps").size() - 1).at("action").get<std::string>();
	};
	// Copy puts the selected notes on the lane clipboard and changes nothing.
	selectBoth();
	const size_t copying = f.app.call("history.get").at("position").get<size_t>();
	menu("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("note.clipboard").at("notes") == 2; }));
	CHECK(f.app.call("history.get").at("position") == copying);
	CHECK(f.app.call("project.get").at("midiParts").size() == parts);
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});

	// Paste inserts the notes at the project cursor into the edited part; Cut removes them.
	f.app.call("transport.locate", {{"position", 24000}});
	f.click(f.at(8, 61)); // the key editor has the focus again, and the cursor has reached it
	menu("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return notesIn(f.part) == 4; }));
	CHECK(stepName() == "Paste");
	CHECK(notesIn(otherPart) == 1);
	CHECK(f.app.call("project.get").at("midiParts").size() == parts);
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return notesIn(f.part) == 2; }));

	selectBoth();
	const size_t cutting = f.app.call("history.get").at("position").get<size_t>();
	menu("edit.cut");
	REQUIRE(f.app.waitUntil([&] { return notesIn(f.part) == 0; }));
	CHECK(stepName() == "Cut");
	CHECK(f.app.call("history.get").at("position") == cutting + 1);
	CHECK(notesIn(otherPart) == 1);
	CHECK(f.app.call("project.get").at("midiParts").size() == parts);
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return notesIn(f.part) == 2; }));
}

TEST_CASE("the Edit menu's Cut, Copy and Paste are disabled in a focused key editor without notes to act on", "[ui]")
{
	// While the key editor has the focus, Edit > Cut and Copy need selected notes and Edit > Paste needs notes on the
	// lane clipboard and an editable part at the project cursor, even while the project window has selected events
	// and its own clipboard.
	Fixture f({1024, 768});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	ui::EventDisplay& display = f.app.appUi().showProject();
	f.window = f.app.main().id();
	const uint64_t otherTrack = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherPart = f.app.call("midiPart.add", {{"track", otherTrack}, {"position", 0}, {"length", g_bar}})
								   .at("part")
								   .at("id")
								   .get<uint64_t>();
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}})}});
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	f.app.call("editor.set", {{"editor", "lower"}, {"keepContents", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			ui::MidiEditor* editor = f.app.appUi().lowerZoneEditor();
			return editor != nullptr && editor->keyEditor() != nullptr && editor->keyEditor()->scrollToPitch(60);
		}));
	f.app.shell().step(std::chrono::milliseconds(0));

	// The project window has a selected event and something on its clipboard, so its own Edit > Paste can run.
	display.select({otherPart});
	Rml::Element* zone = f.app.main().context().GetDocument(0)->GetElementById("main-zone");
	REQUIRE(zone != nullptr);
	REQUIRE(zone->Focus());
	f.app.ui().key(f.window, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return display.canRun("edit.paste"); }));
	REQUIRE(f.app.call("note.clipboard").at("notes") == 0);
	const auto disabled = [&](const std::string& command)
	{
		const Json found = f.elements("#edit-menu menuitem[command=\"" + command + "\"]");
		return !found.empty() && found.at(0).at("attributes").contains("disabled");
	};
	const auto selected = [&] { return f.app.call("editor.get", {{"editor", "lower"}}).at("selection").size(); };

	// The key editor has the focus and no notes selected, and the lane clipboard is empty.
	f.click(f.at(8, 61));
	REQUIRE(f.app.waitUntil([&] { return selected() == 0; }));
	CHECK(disabled("edit.cut"));
	CHECK(disabled("edit.copy"));
	CHECK(disabled("edit.paste"));
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});
	CHECK(display.canRun("edit.paste"));

	// A selected note enables Cut and Copy; copying it puts it on the lane clipboard, enabling Paste at the part.
	f.click(of(noteSelector(first)));
	REQUIRE(f.app.waitUntil([&] { return selected() == 1; }));
	CHECK(!disabled("edit.cut"));
	CHECK(!disabled("edit.copy"));
	f.app.ui().key(f.window, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("note.clipboard").at("notes") == 1; }));
	REQUIRE(f.app.waitUntil([&] { return !disabled("edit.paste"); }));

	// With the cursor past the parts Paste has no editable part to land in, and with no note selected Cut and Copy
	// have nothing to act on.
	f.app.call("transport.locate", {{"position", 2 * g_bar}});
	REQUIRE(f.app.waitUntil([&] { return disabled("edit.paste"); }));
	f.click(f.at(8, 61));
	REQUIRE(f.app.waitUntil([&] { return selected() == 0; }));
	CHECK(disabled("edit.cut"));
	CHECK(disabled("edit.copy"));
	CHECK(disabled("edit.paste"));
}

TEST_CASE("the note context menu shows the keys of its commands", "[ui]")
{
	// Each item that a key command runs shows its keys in a .menu-keys element, as the main menu's items do.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}});
	const auto key = [](const char* name) { return ui::keyName(ui::parseKeys(name)); };
	const auto keysOf = [&](const std::string& item)
	{
		const Json found = f.elements("#key-note-menu " + item + " .menu-keys");
		return found.empty() ? std::string() : found.at(0).value("text", std::string());
	};
	f.app.ui().click(f.window, of(noteSelector(ids[0])), ui::MouseButton::Right, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements("#key-note-menu");
			return !found.empty() && found.at(0).value("visible", false);
		}));
	CHECK(keysOf("menuitem[note-action=cut]") == key("Mod+X"));
	CHECK(keysOf("menuitem[note-action=copy]") == key("Mod+C"));
	CHECK(keysOf("menuitem[note-action=paste]") == key("Mod+V"));
	CHECK(keysOf("menuitem[note-action=delete]") == key("Delete") + ", " + key("Backspace"));
	CHECK(keysOf("menuitem[note-action=mute]") == key("Shift+M"));
	CHECK(keysOf("menuitem[note-action=unmute]") == key("Shift+U"));
	CHECK(keysOf("menuitem[note-action=quantize]") == key("Q"));
	CHECK(keysOf("menuitem[note-action=transpose][semitones=\"1\"]") == key("Up"));
	CHECK(keysOf("menuitem[note-action=transpose][semitones=\"-1\"]") == key("Down"));
	CHECK(keysOf("menuitem[note-action=transpose][semitones=\"12\"]") == key("Shift+Up"));
	CHECK(keysOf("menuitem[note-action=transpose][semitones=\"-12\"]") == key("Shift+Down"));
	// Items without a key command show no keys.
	CHECK(f.elements("#key-note-menu menuitem[note-action=editExpression] .menu-keys").empty());
	CHECK(f.elements("#key-note-menu menuitem[note-action=convertToNoteExpression] .menu-keys").empty());
}

TEST_CASE("step input and MIDI input in the key editor", "[ui]")
{
	Fixture f;
	// Step input (p. 1219): the cursor shows at the part's start, notes played go in there and it moves on.
	CHECK(f.has(".key-editor-step-cursor", "off"));
	f.click(of(".key-input[setting=stepInput]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("stepInput") == true; }));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-editor-step-cursor", "off"); }));
	CHECK(f.has(".key-input[setting=stepInput]", "checked"));
	const double x0 = f.box(".key-editor-step-cursor").at("x").get<double>();
	f.app.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 60}}, {{"pitch", 64}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.box(".key-editor-step-cursor").at("x").get<double>() > x0; }));
	// A click in the grid moves the cursor (p. 1220).
	f.scroll(60);
	f.click(f.at(8.25, 66));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("stepPosition") == 2 * g_quarter; }));

	// MIDI input (p. 1219): the selected note takes the played pitch, and the next note is selected.
	f.click(of(".key-input[setting=stepInput]"));
	f.click(of(".key-input[setting=midiInput]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("midiInput") == true && f.view().at("stepInput") == false; }));
	const Json notes = f.partNotes();
	f.click(of(noteSelector(notes[0].at("id").get<uint64_t>())));
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 1; }));
	f.app.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 50}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.note(notes[0].at("id").get<uint64_t>()).at("pitch") == 50; }));
	f.settle();
	REQUIRE(f.app.waitUntil([&] { return f.has(noteSelector(notes[1].at("id").get<uint64_t>()), "selected"); }));
}

TEST_CASE("the inspector's Chord Editing section shows and changes the chord of the selected notes", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {0, 64, g_quarter}, {0, 67, g_quarter}});
	f.app.appUi().docking().open("editorInspector");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-chord-type").size() == 1; }));
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection",
				Json::array({{{"part", f.part}, {"note", ids[0]}}, {{"part", f.part}, {"note", ids[1]}},
					{{"part", f.part}, {"note", ids[2]}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-chord-type").at(0).value("text", "") == "C"; }));
	f.click(of(".editor-chord[chord=minor]"));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("pitch") == 63; }));
	f.settle();
	REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-chord-type").at(0).value("text", "") == "Cm"; }));
	f.click(of(".editor-voicing[voicing=invertUp]"));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("pitch") == 72; }));
	f.settle();
	CHECK(f.elements(".editor-chord-type").at(0).value("text", "") == "Cm");
}

TEST_CASE("the lower zone editor's Chord Editing section is in the project window's left zone", "[ui]")
{
	// The editor in the lower zone has its inspector sections in the project window's left zone, its Editor tab
	// (pp. 77, 1200): the Chord Editing section, and no Global Tracks, which the lower zone editor doesn't have
	// (p. 1144). The section shows the lower zone editor's selection and changes it.
	Fixture f({1024, 768});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	f.window = f.app.main().id();
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", 0}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}},
					{{"position", 0}, {"length", g_quarter}, {"pitch", 67}, {"velocity", 0.5}}})}});
	const std::vector<uint64_t> ids = {added.at("notes").at(0).at("id").get<uint64_t>(),
		added.at("notes").at(1).at("id").get<uint64_t>(), added.at("notes").at(2).at("id").get<uint64_t>()};
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));
	f.app.appUi().docking().open("lowerEditorInspector");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-chord-editing").size() == 1; }));
	CHECK(!f.has(".editor-chord-editing", "empty"));
	f.app.call("editor.set",
		{{"editor", "lower"},
			{"selection",
				Json::array({{{"part", f.part}, {"note", ids[0]}}, {{"part", f.part}, {"note", ids[1]}},
					{{"part", f.part}, {"note", ids[2]}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-chord-type").at(0).value("text", "") == "C"; }));
	f.click(of(".editor-chord[chord=minor]"));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("pitch") == 63; }));
	f.settle();
	CHECK(f.elements(".editor-chord-type").at(0).value("text", "") == "Cm");
	// The section is empty while the lower zone shows no key editor (p. 77): the drum editor's inspector has no
	// Chord Editing (p. 1232), nor does the list editor's.
	f.app.call("editor.set", {{"editor", "lower"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".editor-chord-editing", "empty"); }));
	f.app.call("editor.set", {{"editor", "lower"}, {"content", "list"}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".editor-chord-editing", "empty"); }));
	f.app.call("editor.set", {{"editor", "lower"}, {"content", "key"}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".editor-chord-editing", "empty"); }));
	f.app.call("editor.close", {{"editor", "lower"}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".editor-chord-editing", "empty"); }));
}

TEST_CASE("Show Note Expression Data shows the notes' expression over them", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}, {2 * g_quarter, 62, g_quarter}});
	const auto point = [](const char* type, int64_t position, double value)
	{ return Json{{"type", type}, {"position", position}, {"value", value}}; };
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				Json::array({{{"id", ids[0]},
								 {"expressions",
									 Json::array({point("tuning", 0, 0.0), point("tuning", g_quarter, 24.0),
										 point("pressure", g_quarter, 1.0)})}},
					{{"id", ids[1]},
						{"expressions", Json::array({point("volume", 0, 3.0), point("tuning", 0, 60.0)})}}})}});
	f.settle();
	const std::string steps = noteSelector(ids[0]) + " .key-expression-step";
	CHECK(f.elements(steps).empty()); // off by default (reference manual p. 1303)
	f.click(of(".key-input[setting=showExpression]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).size() == 3; }));
	CHECK(f.view().at("showExpression") == true);
	CHECK(f.has(".key-input[setting=showExpression]", "checked"));
	// Each point is a line from it to the next one at its value: tuning in MPE's range of 48 semitones each way, the
	// others 0 to 1, from the note's bottom to its top.
	const Json note = f.box(noteSelector(ids[0]));
	const auto near = [](const Json& value, double expected)
	{ return std::abs(value.get<double>() - expected) <= 2.0; };
	const double x = note.at("x").get<double>();
	const double y = note.at("y").get<double>();
	const double width = note.at("width").get<double>();
	const double height = note.at("height").get<double>();
	const Json shown = f.elements(steps);
	CHECK(near(shown.at(0).at("box").at("x"), x));
	CHECK(near(shown.at(0).at("box").at("width"), width / 2));
	CHECK(near(shown.at(0).at("box").at("y"), y + (height / 2)));
	CHECK(near(shown.at(1).at("box").at("x"), x + (width / 2)));
	CHECK(near(shown.at(1).at("box").at("y"), y + (height / 4)));
	CHECK(near(shown.at(2).at("box").at("x"), x + (width / 2))); // pressure
	CHECK(near(shown.at(2).at("box").at("y"), y));
	// Volume goes from 0 to 4, and tuning beyond 48 semitones shows at the edge.
	const Json second = f.box(noteSelector(ids[1]));
	const Json other = f.elements(noteSelector(ids[1]) + " .key-expression-step");
	REQUIRE(other.size() == 2);
	CHECK(near(other.at(0).at("box").at("y"),
		second.at("y").get<double>() + (second.at("height").get<double>() / 4))); // volume 3
	CHECK(near(other.at(1).at("box").at("y"), second.at("y").get<double>()));     // tuning 60
	f.click(of(".key-input[setting=showExpression]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).empty(); }));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("the expression editor lists a plugin instrument's own expressions with their names and ranges", "[ui]")
{
	Fixture f({1200, 800}, "instrument");
	f.app.engine().setRenderPluginFactory(
		[](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:synth";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.synth";
	descriptor.name = "GNUbase Test Synth";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"instrument"};
	f.app.engine().pluginManager().noteLoaded({descriptor.id, "", "GNUbase"}, descriptor);
	f.app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json project = f.app.call("project.get");
	const Json& tracks = project.at("tracks");
	const auto track =
		std::find_if(tracks.begin(), tracks.end(), [&](const Json& each) { return each.at("id") == f.track; });
	REQUIRE(track != tracks.end());
	const uint64_t channel = track->at("channel").get<uint64_t>();
	f.app.call("channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
	// The instrument lists its own expression with its name and range.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json view = f.view();
			const Json& expressions = view.value("noteExpressions", Json::array());
			return !expressions.empty() && expressions.at(0).at("type") == "plugin65536" &&
				expressions.at(0).at("name") == "Own" && expressions.at(0).at("minimum") == -2.0 &&
				expressions.at(0).at("maximum") == 2.0;
		},
		std::chrono::seconds(30)));

	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	const auto point = [](const char* type, int64_t position, double value)
	{ return Json{{"type", type}, {"position", position}, {"value", value}}; };
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				Json::array({{{"id", ids[0]},
					{"expressions",
						Json::array({point("plugin65536", 0, 1.0), point("plugin65536", g_quarter, -1.0)})}}})}});
	f.settle();

	// Show Note Expression Data draws its lines over the note in the plugin's range: -2 to 2.
	f.click(of(".key-input[setting=showExpression]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=showExpression]", "checked"); }));
	const std::string steps = noteSelector(ids[0]) + " .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).size() == 2; }));
	const Json noteBox = f.box(noteSelector(ids[0]));
	const auto near = [](const Json& value, double expected)
	{ return std::abs(value.get<double>() - expected) <= 2.0; };
	const Json shown = f.elements(steps);
	CHECK(
		near(shown.at(0).at("box").at("y"), noteBox.at("y").get<double>() + (noteBox.at("height").get<double>() / 4)));
	CHECK(near(
		shown.at(1).at("box").at("y"), noteBox.at("y").get<double>() + (3 * noteBox.at("height").get<double>() / 4)));
	f.click(of(".key-input[setting=showExpression]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).empty(); }));

	// Parameter Selection lists it with the plugin's name and edits it.
	f.click(of(".key-input[setting=expressionDoubleClick]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.click(of(".key-expression-type"));
	const std::string item = "#key-expression-menu > menuitem[expression-type=plugin65536]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(item).size() == 1; }));
	CHECK(f.elements(item).at(0).at("text") == "Own");
	CHECK(f.elements(item).at(0).at("attributes").contains("data-i18n-user"));
	f.click(of(item));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionType") == "plugin65536"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == "Own"; }));
	CHECK(f.elements(".key-expression-type").at(0).at("attributes").contains("data-i18n-user"));

	// An edited plugin expression that the instrument doesn't list and no selected note has is listed and checked.
	f.app.call("editor.set", {{"editor", "window"}, {"expressionType", "plugin65537"}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionType") == "plugin65537"; }));
	const std::string unlisted = "#key-expression-menu > menuitem[expression-type=plugin65537]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(unlisted).size() == 1; }));
	CHECK(f.elements(unlisted).at(0).at("text") == "plugin65537");
	CHECK(f.elements(unlisted).at(0).at("attributes").contains("data-i18n-user"));
	REQUIRE(f.app.waitUntil([&] { return f.has(unlisted, "checked"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == "plugin65537"; }));
	f.app.call("editor.set", {{"editor", "window"}, {"expressionType", "plugin65536"}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionType") == "plugin65536"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == "Own"; }));

	// The draw tool maps the area's height onto the plugin's range: a quarter from the top is 1.
	const auto area = [&f](double x, double y)
	{
		const Json box = f.box(".key-expression-area");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (x * box.at("width").get<double>()))),
				static_cast<int>(std::lround(box.at("y").get<double>() + (y * box.at("height").get<double>())))}};
	};
	f.tool("draw");
	f.click(area(0.75, 0.25));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() == 3; }));
	const Json points = f.note(ids[0]).at("expressions");
	REQUIRE(points.size() == 3);
	CHECK(points.at(2).at("type") == "plugin65536");
	CHECK(std::abs(points.at(2).at("position").get<double>() - (3 * g_quarter / 2.0)) <= g_sixteenth / 2.0);
	CHECK(std::abs(points.at(2).at("value").get<double>() - 1.0) <= 0.05);
}
#endif

TEST_CASE(
	"a double click opens the note expression editor, where the draw tool draws points and the erase tool deletes "
	"them",
	"[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}, {3 * g_quarter, 64, g_quarter}});
	f.settle();
	f.click(of(".key-input[setting=expressionDoubleClick]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	CHECK(f.has(".key-expression-editor", "off"));
	// With Double-Click Opens Note Expression Editor a double click opens it on the note instead of deleting it
	// (reference manual p. 1308), over the note's time, with tuning chosen.
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	CHECK(f.partNotes().size() == 2);
	CHECK(f.selection() == std::vector<uint64_t>{ids[0]});
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json editor = f.box(".key-expression-editor");
	const Json note = f.box(noteSelector(ids[0]));
	CHECK(std::abs(editor.at("x").get<double>() - note.at("x").get<double>()) <= 1.5);
	CHECK(std::abs(editor.at("width").get<double>() - note.at("width").get<double>()) <= 1.5);
	CHECK(f.elements(".key-expression-type").at(0).at("text") == "Tuning");

	// Parameter Selection chooses the expression (p. 1309).
	f.click(of(".key-expression-type"));
	f.click(of("#key-expression-menu > menuitem[expression-type=pressure]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionType") == "pressure"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == "Pressure"; }));

	// A point in the editor's area: x and y in parts of its width and height from the top left.
	const auto area = [&f](double x, double y)
	{
		const Json box = f.box(".key-expression-area");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (x * box.at("width").get<double>()))),
				static_cast<int>(std::lround(box.at("y").get<double>() + (y * box.at("height").get<double>())))}};
	};
	const auto points = [&f, &ids]
	{
		const Json found = f.note(ids[0]);
		return found.is_null() ? Json::array() : found.value("expressions", Json::array());
	};
	// The draw tool draws a point where it clicks (p. 1311), its value from the area's height.
	f.tool("draw");
	f.click(area(0.25, 0.25));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 1; }));
	CHECK(points().at(0).at("type") == "pressure");
	CHECK(std::abs(points().at(0).at("position").get<double>() - (g_quarter / 2.0)) <= g_sixteenth / 4.0);
	CHECK(std::abs(points().at(0).at("value").get<double>() - 0.75) <= 0.05);
	// The editor shows it once the note has it.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() == 1; }));
	// A click a few pixels to the right, on the line drawn from that point, draws one there too.
	// After the frame a line that took mouse events would be the next press's target; the lines take none.
	f.app.shell().step(std::chrono::milliseconds(0));
	const ui::Point first = area(0.25, 0.25).point.value_or(ui::Point{});
	f.click(ui::Target{"", 0, ui::Point{first.x + 6, first.y}});
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() == 2; }));
	// A drag draws the points along the way, replacing those there, and stays with the expression editor.
	f.drag(area(0.5, 0.9), area(0.75, 0.1));
	REQUIRE(f.app.waitUntil([&] { return points().size() >= 4; }));
	CHECK(std::abs(points().at(2).at("value").get<double>() - 0.1) <= 0.05);
	CHECK(std::abs(points().back().at("value").get<double>() - 0.9) <= 0.05);
	CHECK(!f.has(".key-expression-editor", "off"));
	// Once the editor shows the drag, and then the undo: it reads the project one read at a time, so that the step
	// counts below can't be met by an older read, and the erase below goes to the points the note has (#1784).
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() >= 4; }));
	// One undo step brings back the points before the drag.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() == 2; }));
	f.app.call("history.redo");
	REQUIRE(f.app.waitUntil([&] { return points().size() >= 4; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() >= 4; }));
	// The erase tool deletes the points it is dragged over, of the chosen expression only.
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				Json::array({{{"id", ids[0]},
					{"expressions",
						Json::array({{{"type", "tuning"}, {"position", 0}, {"value", 2.0}},
							{{"type", "pressure"}, {"position", g_quarter / 2}, {"value", 0.5}},
							{{"type", "pressure"}, {"position", g_quarter}, {"value", 0.5}}})}}})}});
	REQUIRE(f.app.waitUntil([&] { return points().size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() == 2; }));
	f.tool("erase");
	f.drag(area(0.2, 0.5), area(0.95, 0.5));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 1; }));
	CHECK(points().at(0).at("type") == "tuning");

	// A click in the note display outside it closes it and changes nothing else.
	f.click(f.at(12.5, 70));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-expression-editor", "off"); }));
	CHECK(f.selection() == std::vector<uint64_t>{ids[0]});
	CHECK(f.partNotes().size() == 2);
	// Without the setting a double click deletes the note as before.
	f.click(of(".key-input[setting=expressionDoubleClick]"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.tool("objectSelection");
	f.click(of(noteSelector(ids[1])), 2);
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).is_null(); }));
	CHECK(f.has(".key-expression-editor", "off"));
}

TEST_CASE("the expression editor opens on the double-clicked note and edits the selected notes of two parts at their "
		  "times, in one undo step",
	"[ui]")
{
	Fixture f;
	// A second track's part over the same bar, open in the editor with the first one.
	const uint64_t other = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherPart =
		f.app.call("midiPart.add", {{"track", other}, {"position", 0}, {"length", g_bar}, {"name", "Other"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const auto add = [&f](uint64_t part, int64_t position, int pitch)
	{
		return f.app
			.call("note.add",
				{{"part", part},
					{"notes",
						Json::array(
							{{{"position", position}, {"length", g_quarter}, {"pitch", pitch}, {"velocity", 0.5}}})}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = add(f.part, 0, 60);
	const uint64_t middle = add(otherPart, g_quarter, 56);
	const uint64_t last = add(f.part, 2 * g_quarter, 64);
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part, otherPart})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));
	f.scroll(60);
	const auto selector = [](uint64_t part, uint64_t id)
	{ return ".key-note[part=\"" + std::to_string(part) + "\"][note=\"" + std::to_string(id) + "\"]"; };
	// Laid out: each note a quarter of the bar wide.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = f.elements(".key-note");
			const double quarter = f.box(".key-editor-grid").at("width").get<double>() / 4;
			return std::all_of(shown.begin(), shown.end(),
				[&](const Json& note) { return std::abs(note.at("box").at("width").get<double>() - quarter) <= 1.5; });
		}));
	const auto points = [&f](uint64_t part, uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				for (const Json& note : each.at("notes"))
					if (note.at("id") == id)
						return note.value("expressions", Json::array());
		return Json::array();
	};
	f.app.call("editor.set",
		{{"editor", "window"}, {"expressionDoubleClick", true},
			{"selection",
				Json::array({{{"part", f.part}, {"note", first}}, {{"part", otherPart}, {"note", middle}},
					{{"part", f.part}, {"note", last}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 3; }));
	// Once the editor has the view too: before, the double click would select or delete the note it is on.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.elements(".key-note.selected").size() == 3 &&
				f.has(".key-input[setting=expressionDoubleClick]", "checked");
		}));
	f.app.shell().step(std::chrono::milliseconds(0));

	// A double click on a selected note opens the editor on all of them (reference manual p. 1308): from the first
	// one's start to the last one's end, centered on the note clicked.
	f.click(of(selector(f.part, last)), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	CHECK(f.selection().size() == 3);
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json editor = f.box(".key-expression-editor");
	const Json grid = f.box(".key-editor-grid");
	const Json clicked = f.box(selector(f.part, last));
	CHECK(std::abs(editor.at("x").get<double>() - grid.at("x").get<double>()) <= 1.5);
	CHECK(std::abs(editor.at("width").get<double>() - (grid.at("width").get<double>() * 3 / 4)) <= 1.5);
	CHECK(std::abs(editor.at("y").get<double>() + (editor.at("height").get<double>() / 2) -
			  (clicked.at("y").get<double>() + (clicked.at("height").get<double>() / 2))) <= 1.5);

	const auto area = [&f](double x, double y)
	{
		const Json box = f.box(".key-expression-area");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (x * box.at("width").get<double>()))),
				static_cast<int>(std::lround(box.at("y").get<double>() + (y * box.at("height").get<double>())))}};
	};
	const auto near = [](const Json& value, double expected, double tolerance)
	{ return std::abs(value.get<double>() - expected) <= tolerance; };
	// A click reaches the note at its time only, at its position from that note's start.
	f.tool("draw");
	f.click(area(0.5, 0.25));
	REQUIRE(f.app.waitUntil([&] { return points(otherPart, middle).size() == 1; }));
	CHECK(near(points(otherPart, middle).at(0).at("position"), g_quarter / 2.0, g_sixteenth / 4.0));
	CHECK(near(points(otherPart, middle).at(0).at("value"), 24.0, 2.0));
	CHECK(points(f.part, first).empty());
	CHECK(points(f.part, last).empty());
	// A drag over all three at one height gives each note one point: the mouse's other positions change no value.
	f.drag(area(0.02, 0.75), area(0.98, 0.75));
	REQUIRE(f.app.waitUntil([&] { return points(f.part, last).size() == 1; }));
	for (const auto& [part, id] : {std::pair{f.part, first}, std::pair{otherPart, middle}, std::pair{f.part, last}})
	{
		REQUIRE(points(part, id).size() == 1);
		CHECK(near(points(part, id).at(0).at("value"), -24.0, 2.0));
	}
	// The editor reads the project after each change, one read at a time. Until it shows the drag, it may still show
	// the read from before it, whose one point looks like the one the undo leaves; the drag's read could then come
	// right before the erase below, which would find no point at the mouse and delete none (#1784).
	const std::string steps = ".key-expression-area .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).size() == 3; }));
	// The notes of both parts change in one undo step.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return points(f.part, last).empty(); }));
	CHECK(points(f.part, first).empty());
	REQUIRE(points(otherPart, middle).size() == 1);
	CHECK(near(points(otherPart, middle).at(0).at("value"), 24.0, 2.0));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).size() == 1; }));

	// The erase tool's click deletes the point within a few dp of it.
	f.tool("erase");
	f.click(area(0.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return points(otherPart, middle).empty(); }));
	// Once the editor shows it: until then its copy of the note has the point, which the draw below would send back.
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).empty(); }));
	// Volume goes from 0 to 4.
	f.app.call("editor.set", {{"editor", "window"}, {"expressionType", "volume"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == "Volume"; }));
	f.tool("draw");
	f.click(area(0.5, 0.25));
	REQUIRE(f.app.waitUntil([&] { return points(otherPart, middle).size() == 1; }));
	CHECK(points(otherPart, middle).at(0).at("type") == "volume");
	CHECK(near(points(otherPart, middle).at(0).at("value"), 3.0, 0.1));
	// With Shift tuning goes in semitone steps (Vertical Snap, p. 1309).
	f.app.call("editor.set", {{"editor", "window"}, {"expressionType", "tuning"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == "Tuning"; }));
	f.click(area(0.75, 0.3), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return points(f.part, last).size() == 1; }));
	const double snapped = points(f.part, last).at(0).at("value").get<double>();
	CHECK(snapped == std::round(snapped));
	CHECK(std::abs(snapped - 19.0) <= 2.0);

	// A selection without notes closes it.
	f.app.call("editor.set", {{"editor", "window"}, {"selection", Json::array()}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-expression-editor", "off"); }));
}

TEST_CASE("the expression editor stays in the note display, is never narrower than its button, and its draw ends "
		  "where the button goes up outside the window",
	"[ui]")
{
	Fixture f;
	// A short note on the top row.
	const std::vector<uint64_t> ids = f.add({{0, 127, g_sixteenth / 2}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json editor = f.box(".key-expression-editor");
	const Json grid = f.box(".key-editor-grid");
	CHECK(editor.at("y").get<double>() >= grid.at("y").get<double>() - 0.5);
	CHECK(editor.at("y").get<double>() + editor.at("height").get<double>() <=
		grid.at("y").get<double>() + grid.at("height").get<double>() + 0.5);
	CHECK(editor.at("width").get<double>() >= f.box(".key-expression-type").at("width").get<double>());
	CHECK(editor.at("width").get<double>() > f.box(noteSelector(ids[0])).at("width").get<double>());

	// A draw released outside the window, where no mouseup arrives, ends at the drag's end, with what it drew.
	const auto points = [&f, &ids]
	{
		const Json found = f.note(ids[0]);
		return found.is_null() ? Json::array() : found.value("expressions", Json::array());
	};
	f.tool("draw");
	const Json area = f.box(".key-expression-area");
	f.app.ui().press(f.window,
		ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(area.at("x").get<double>() + (area.at("width").get<double>() / 2))),
				static_cast<int>(std::lround(area.at("y").get<double>() + (area.at("height").get<double>() / 2)))}},
		ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	context.ProcessMouseMove(-50, -50, 0);
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !points().empty(); }));
	const Json drawn = points();
	// The mouse back over the editor with the button up draws nothing, and a click outside it only closes it.
	f.app.ui().move(f.window, f.at(1, 127), {});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(f.at(12.5, 127));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-expression-editor", "off"); }));
	f.settle();
	CHECK(points() == drawn);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return points().empty(); }));
}

TEST_CASE("the expression editor on a short note at the end of the bottom row stays in the note display and draws at "
		  "the note's last tick at its right edge",
	"[ui]")
{
	Fixture f;
	const int64_t length = g_sixteenth; // on the quantize grid, which a click on a note snaps it to
	const std::vector<uint64_t> ids = f.add({{g_bar - length, 0, length}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	// As wide as its button, which is wider than the note: it ends at the note display's right edge, not past it, and
	// stays above its bottom row.
	const Json editor = f.box(".key-expression-editor");
	const Json grid = f.box(".key-editor-grid");
	CHECK(editor.at("width").get<double>() > f.box(noteSelector(ids[0])).at("width").get<double>());
	CHECK(editor.at("x").get<double>() + editor.at("width").get<double>() <=
		grid.at("x").get<double>() + grid.at("width").get<double>() + 0.5);
	CHECK(editor.at("y").get<double>() + editor.at("height").get<double>() <=
		grid.at("y").get<double>() + grid.at("height").get<double>() + 0.5);

	// A draw that ends at the right edge leaves its last point at the note's last tick, where it still plays.
	f.tool("draw");
	const Json area = f.box(".key-expression-area");
	const auto point = [&area](double x, double y)
	{
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::ceil(area.at("x").get<double>() + (x * area.at("width").get<double>()))),
				static_cast<int>(std::lround(area.at("y").get<double>() + (y * area.at("height").get<double>())))}};
	};
	f.drag(point(0.5, 0.75), point(1.0, 0.25));
	REQUIRE(f.app.waitUntil([&] { return !f.note(ids[0]).value("expressions", Json::array()).empty(); }));
	const Json points = f.note(ids[0]).at("expressions");
	CHECK(points.back().at("position") == length - 1);
	CHECK(std::abs(points.back().at("value").get<double>() - 24.0) <= 2.0);
}

TEST_CASE("the expression editor on a short note right of the note display's middle starts at the note", "[ui]")
{
	// Wider than the note, it grows to the left from the note's end only where it would end past the note display's
	// right edge: anchored at the middle, an in-place editor's would jump by its overhang as the project window scrolls
	// the note across it (#1746).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{9 * g_sixteenth, 60, g_sixteenth / 2}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json editor = f.box(".key-expression-editor");
	const Json note = f.box(noteSelector(ids[0]));
	CHECK(editor.at("width").get<double>() > note.at("width").get<double>() + 10);
	CHECK(std::abs(editor.at("x").get<double>() - note.at("x").get<double>()) <= 1.0);
}

TEST_CASE("the expression editor on a short note just inside the note display's right edge stays in it as the window "
		  "narrows",
	"[ui]")
{
	// Its button's width is in dp and the note's place in percent: a seventh narrower, the note starts nearer the right
	// edge than the editor is wide, and the window's update places it again, although a pixel with a sixth more ticks
	// renders nothing again (#1746).
	Fixture f;
	const ui::WindowId window = f.app.appUi().editorWindowId();
	const ui::Window* shown = f.app.shell().find(window);
	REQUIRE(shown != nullptr);
	f.app.call("quantize.set", {{"settings", {{"grid", "1/128"}}}}); // which the click on the note snaps it to
	f.settle();
	const double grid = f.box(".key-editor-grid").at("width").get<double>();
	// The first 128th at least 185dp from the right edge, less than 214: the editor's 184dp fit there, a seventh
	// narrower they don't.
	constexpr double minWidth = 184.0; // keyeditor.rcss
	const double fromRight = (minWidth + 1.0) * shown->context().GetDensityIndependentPixelRatio();
	const auto steps = static_cast<int64_t>(std::ceil(fromRight / grid * 128));
	REQUIRE(static_cast<double>(steps) * grid / 128 <
		minWidth * 7.0 / 6.0 * shown->context().GetDensityIndependentPixelRatio());
	const std::vector<uint64_t> ids = f.add({{g_bar - (steps * g_bar / 128), 60, g_sixteenth / 2}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(std::abs(f.box(".key-expression-editor").at("x").get<double>() -
				f.box(noteSelector(ids[0])).at("x").get<double>()) <= 1.0);

	const ui::Rect bounds = f.app.shell().bounds(window);
	const uint64_t frames = shown->frames();
	f.app.shell().setBounds(window, {bounds.x, bounds.y, bounds.width - f.desktop(grid / 7), bounds.height});
	REQUIRE(f.app.waitUntil(
		[&] { return shown->frames() > frames && f.box(".key-editor-grid").at("width").get<double>() < grid * 0.9; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json editor = f.box(".key-expression-editor");
	const Json narrowed = f.box(".key-editor-grid");
	CHECK(editor.at("x").get<double>() + editor.at("width").get<double>() <=
		narrowed.at("x").get<double>() + narrowed.at("width").get<double>() + 0.5);
}

TEST_CASE("the note expression lines join the steps narrower than a pixel", "[ui]")
{
	// A recorded MPE note has a point every few milliseconds (#1671): the overlay and the expression editor draw a
	// line per pixel at most, not one per point.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	constexpr int count = 2000;
	f.app.call("note.set",
		{{"part", f.part},
			{"notes", Json::array({{{"id", ids[0]}, {"expressions", densePoints(count, 2 * g_quarter)}}})}});
	f.app.call("editor.set", {{"editor", "window"}, {"showExpression", true}, {"expressionDoubleClick", true}});
	const std::string steps = noteSelector(ids[0]) + " .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(steps).empty(); }));
	f.settle();
	const double width = f.box(noteSelector(ids[0])).at("width").get<double>();
	REQUIRE(width < count / 2.0);
	// The lines for that width, once the window has laid them out.
	const auto lines = [&f, &steps] { return static_cast<double>(f.elements(steps).size()); };
	CHECK(f.app.waitUntil([&] { return lines() <= width + 2; }));
	CHECK(lines() >= width / 2);
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	const std::string editorSteps = ".key-expression-area .key-expression-step";
	double area = 0.0;
	CHECK(f.app.waitUntil(
		[&]
		{
			area = f.box(".key-expression-area").at("width").get<double>();
			const Json shown = f.elements(editorSteps);
			return !shown.empty() && static_cast<double>(shown.size()) <= area + 2;
		}));
	INFO("area " << area << ", lines " << f.elements(editorSteps).size());
	CHECK(static_cast<double>(f.elements(editorSteps).size()) <= area + 2);
}

TEST_CASE(
	"the key editor window joins a dense note's expression steps by its pixels after its layout and a resize", "[ui]")
{
	// The window renders its notes before its first layout, when a pixel has no ticks yet: opened on a recorded MPE
	// note with Show Note Expression Data already on, and resized, it builds the lines again for its width (#1671).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	constexpr int count = 2000;
	f.app.call("note.set",
		{{"part", f.part},
			{"notes", Json::array({{{"id", ids[0]}, {"expressions", densePoints(count, 2 * g_quarter)}}})}});
	f.app.call("editor.set", {{"editor", "window"}, {"showExpression", true}});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	f.window = f.app.appUi().editorWindowId();
	const std::string steps = noteSelector(ids[0]) + " .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(steps).empty(); }));
	const auto noteWidth = [&f, &ids] { return f.box(noteSelector(ids[0])).at("width").get<double>(); };
	const double before = f.linesFit(ids[0]);
	CHECK(before < count / 4.0);
	const ui::WindowId window = f.app.appUi().editorWindowId();
	const ui::Rect bounds = f.app.shell().bounds(window);
	// A pixel with a fifth more ticks keeps the lines the window has laid out: they are built again only when it has
	// a quarter more or fewer (#1716), not on every frame of a scroll across a tempo change in the project window's
	// in-place editor. The note is half the note display wide.
	const size_t lines = f.elements(steps).size();
	const int narrower = bounds.width - f.desktop(before * 2 / 6);
	const ui::Window* shown = f.app.shell().find(window);
	REQUIRE(shown != nullptr);
	const uint64_t frames = shown->frames();
	f.app.shell().setBounds(window, {bounds.x, bounds.y, narrower, bounds.height});
	// Drawn narrower: the window's update has fitted the lines to that layout.
	REQUIRE(f.app.waitUntil([&] { return shown->frames() > frames && noteWidth() < before * 0.88; }));
	REQUIRE(noteWidth() > before * 0.8);
	CHECK(f.elements(steps).size() == lines);
	f.app.shell().setBounds(window, {bounds.x, bounds.y, bounds.width / 2, bounds.height});
	REQUIRE(f.app.waitUntil([&] { return noteWidth() < before * 0.8; }));
	f.linesFit(ids[0]);
}

TEST_CASE("the key editor window builds a dense note's expression lines that show for the width of its next layout, "
		  "also when it is less than a quarter narrower than the one before",
	"[ui]")
{
	// The editor window is laid out first by Docking::attach, before the left zone has its size: the notes are about
	// a tenth wider then. Lines built for that box stayed, more lines than pixels, as the window's own layout gives a
	// pixel less than a quarter more ticks (#1768). Lines the window has not laid out yet are built again for any
	// other width.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	f.app.call("note.set",
		{{"part", f.part},
			{"notes", Json::array({{{"id", ids[0]}, {"expressions", densePoints(2000, 2 * g_quarter)}}})}});
	f.settle();
	const auto noteWidth = [&f, &ids] { return f.box(noteSelector(ids[0])).at("width").get<double>(); };
	const double before = noteWidth();
	// A sixth narrower, a fifth more ticks per pixel. The note is half the note display wide.
	const ui::WindowId window = f.app.appUi().editorWindowId();
	const ui::Rect bounds = f.app.shell().bounds(window);
	f.app.shell().setBounds(window, {bounds.x, bounds.y, bounds.width - f.desktop(before * 2 / 6), bounds.height});
	SECTION("Show Note Expression Data once the window is laid out")
	{
		REQUIRE(f.app.waitUntil([&] { return noteWidth() < before * 0.88; }));
		f.app.call("editor.set", {{"editor", "window"}, {"showExpression", true}});
	}
	SECTION("Show Note Expression Data before, on the box of the layout before")
	{
		f.app.call("editor.set", {{"editor", "window"}, {"showExpression", true}});
		ui::MidiEditor* editor = f.app.appUi().editorWindow();
		REQUIRE(editor != nullptr);
		ui::KeyEditor* keys = editor->keyEditor();
		REQUIRE(keys != nullptr);
		// As the engine's answers right after Docking::attach: no layout since the window narrowed.
		keys->show(f.app.call("project.get"), f.view());
	}
	const double width = f.linesFit(ids[0]);
	CHECK(width < before * 0.88);
	CHECK(width > before * 0.8);
}

TEST_CASE("the lower zone's key editor joins a dense note's expression steps by its pixels after its layout and as the "
		  "main window narrows",
	"[ui]")
{
	// The app's update task fits the lines of the lower zone's key editor too, which renders before its layout (#1724).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	constexpr int count = 4000;
	f.app.call("note.set",
		{{"part", f.part},
			{"notes", Json::array({{{"id", ids[0]}, {"expressions", densePoints(count, 2 * g_quarter)}}})}});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	f.app.appUi().docking().setSize("project", "lower", 400.0);
	f.window = f.app.main().id();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	f.app.call("editor.set", {{"editor", "lower"}, {"showExpression", true}});
	const std::string steps = noteSelector(ids[0]) + " .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(steps).empty(); }));
	const double before = f.linesFit(ids[0]);
	CHECK(before < count / 4.0);
	const ui::Rect bounds = f.app.shell().bounds(f.app.main().id());
	f.app.shell().setBounds(f.app.main().id(), {bounds.x, bounds.y, bounds.width / 2, bounds.height});
	REQUIRE(f.app.waitUntil([&] { return f.box(noteSelector(ids[0])).at("width").get<double>() < before * 0.8; }));
	f.linesFit(ids[0]);
}

TEST_CASE("the expression editor stays centered on its note as the pitches zoom", "[ui]")
{
	Fixture f({1024, 600});
	f.app.setDpRatio(1.0F);
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}});
	f.scroll(60);
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto centered = [&f, &ids]
	{
		const Json editor = f.box(".key-expression-editor");
		const Json note = f.box(noteSelector(ids[0]));
		return std::abs(editor.at("y").get<double>() + (editor.at("height").get<double>() / 2) -
				   (note.at("y").get<double>() + (note.at("height").get<double>() / 2))) <= 1.5;
	};
	CHECK(centered());
	const Json keyboard = f.box(".key-editor-keys");
	const int left = keyboard.at("x").get<int>() + 4; // the keyboard's left 12 dp, where a drag zooms (p. 1261)
	const int row = f.box(".key-editor-body").at("y").get<int>() + 150;
	const auto at = [](int x, int y) { return ui::Target{"", 0, ui::Point{x, y}}; };
	// From 1 to 2, to 4 and back to 1: the editor keeps its height and stays on the note's row.
	for (const auto& [dx, height] : {std::pair{100, 20.0}, std::pair{100, 40.0}, std::pair{-200, 10.0}})
	{
		f.drag(at(left, row), at(left + dx, row));
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(std::abs(f.box(".key-editor-row").at("height").get<double>() - height) <= 0.5);
		CHECK(!f.has(".key-expression-editor", "off"));
		CHECK(centered());
	}
}

TEST_CASE("the lower zone's key editor at its default size gives the note display more room than the controller lanes, "
		  "at dp ratios 1, 1.5 and 2",
	"[ui]")
{
	// The lower zone at its default 240 dp, with the Velocity lane and the footer below the note display: the lanes
	// give way first, down to their footer, and their list scrolls (#1775). The window is 1024 x 720 pixels, as high
	// as CI's Windows screen lets it be: at a dp ratio of 1 the toolbar is two rows, the note display, under the
	// ruler's 20 dp (#2883), is higher than the lanes, and in a lower zone of 400 dp the lanes keep their whole height;
	// at 1.5, 683 x 480 dp, the toolbar has three rows and leaves less than the note display's 40% and the lanes, so
	// the lanes are down to their footer. There it would wrap to a fourth row, and at 2, 512 x 360 dp, to five, but it
	// stays at three, hiding the items that don't fit (#2169), so the editor keeps the lanes' footer and part of the
	// note display.
	for (const float ratio : {1.0F, 1.5F, 2.0F})
	{
		INFO("dp ratio " << ratio);
		const auto px = [ratio](double dp) { return dp * ratio; };
		Fixture f({1024, 720});
		f.app.call("editor.close", {{"editor", "window"}});
		REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
		f.app.setDpRatio(ratio);
		f.app.appUi().showProject();
		f.app.appUi().docking().setVisible("project", "transportBar", false); // the zones have the window's height
		f.window = f.app.main().id();
		f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
		REQUIRE(f.app.waitUntil([&] { return f.elements("#lower-zone .controller-lane").size() == 1; }));
		const auto box = [&f](const std::string& selector) { return f.box("#lower-zone " + selector); };
		const auto height = [&box](const std::string& selector) { return box(selector).at("height").get<double>(); };
		const auto bottom = [&box](const std::string& selector)
		{
			const Json found = box(selector);
			return found.at("y").get<double>() + found.at("height").get<double>();
		};
		const auto settle = [&f]
		{
			f.app.shell().step(std::chrono::milliseconds(0));
			f.app.shell().step(std::chrono::milliseconds(0));
		};
		settle();
		const double editor = height(".key-editor");
		const double body = height(".key-editor-body");
		const double lanes = height(".controller-lanes");
		// The ruler hides where the editor is too low for it, at 2 on a monitor lower than the window.
		const double ruler = f.has("#lower-zone .key-editor-ruler", "off") ? 0.0 : height(".key-editor-ruler");
		const double room =
			editor - height(".key-editor-toolbar") - height(".key-editor-info") - height(".editor-parts") - ruler;
		INFO("editor " << editor << ", note display " << body << ", controller lanes " << lanes << ", room " << room);
		// Three rows of buttons at most, below the toolbar's 4 dp padding; at 1.5 and 2 Indicate Transpositions, the
		// last item, is below them, the tools in them.
		CHECK(height(".key-editor-toolbar") <= px(76) + 0.5);
		const auto inRows = [&box, &bottom](const std::string& item)
		{ return bottom(item) <= bottom(".key-editor-toolbar") + 0.5 && box(item).at("height").get<double>() > 0; };
		CHECK(inRows(".key-tool[key-tool=objectSelection]"));
		CHECK(inRows(".key-input[setting=indicateTranspositions]") == (ratio < 1.5F));
		// The note display has its 40%, or the lanes are down to their footer and it has the rest.
		CHECK(std::abs(body + lanes - room) <= 1.0);
		CHECK(((body >= (0.4 * editor) - 1.0) || (lanes <= px(22) + 0.5)));
		// And keeps part of its own at every ratio, a row of notes or more.
		CHECK(body >= px(12) - 0.5);
		// The footer stays whole inside the editor.
		CHECK(height(".controller-lanes-footer") >= px(22) - 0.5);
		CHECK(bottom(".controller-lanes-footer") <= bottom(".key-editor") + 0.5);
		if (ratio > 1.0F)
		{
			CHECK(lanes <= px(22) + 0.5);
			continue;
		}
		CHECK(body >= editor / 5);
		CHECK(body > lanes);

		f.app.appUi().docking().setSize("project", "lower", 400.0);
		REQUIRE(f.app.waitUntil([&] { return height(".key-editor") > editor + px(100); }));
		settle();
		CHECK(height(".controller-lane") >= px(64) - 0.5);
		CHECK(height(".controller-lane-list") >= px(64) - 0.5);
		CHECK(bottom(".controller-lanes-footer") <= bottom(".key-editor") + 0.5);

		// 36 dp from the ruler's top down, less than its 20 dp and the footer's 22: the ruler hides, and a row of
		// notes and the footer have the room. With more of it the ruler shows again.
		const auto rulerHidden = [&f] { return f.has("#lower-zone .key-editor-ruler", "off"); };
		CHECK_FALSE(rulerHidden());
		const double below = bottom(".key-editor") - box(".key-editor-ruler").at("y").get<double>();
		f.app.appUi().docking().setSize("project", "lower", 400.0 - (below - 36.0));
		REQUIRE(f.app.waitUntil(rulerHidden));
		settle();
		CHECK(height(".key-editor-body") >= px(12) - 0.5);
		CHECK(height(".controller-lanes-footer") >= px(22) - 0.5);
		CHECK(bottom(".controller-lanes-footer") <= bottom(".key-editor") + 0.5);
		f.app.appUi().docking().setSize("project", "lower", 400.0);
		REQUIRE(f.app.waitUntil([&] { return !rulerHidden(); }));
	}
}

TEST_CASE("a drag of the divider in a low lower-zone key editor keeps the controller lanes' footer inside it", "[ui]")
{
	// The lower zone at its default 240 dp and a dp ratio of 2 has no room for the note display's minimum and the
	// footer (#2169): a drag of the divider sizes the lanes, and the note display gives way (#2459).
	Fixture f({1024, 768});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.setDpRatio(2.0F);
	f.app.appUi().showProject();
	f.app.appUi().docking().setVisible("project", "transportBar", false); // the zones have the window's height
	f.window = f.app.main().id();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#lower-zone .controller-lane").size() == 1; }));
	const auto box = [&f](const std::string& selector) { return f.box("#lower-zone " + selector); };
	const auto bottom = [&box](const std::string& selector)
	{
		const Json found = box(selector);
		return found.at("y").get<double>() + found.at("height").get<double>();
	};
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(bottom(".controller-lanes-footer") <= bottom(".key-editor") + 0.5);
	const Json divider = box(".controller-lanes-divider");
	const int x = divider.at("x").get<int>() + (divider.at("width").get<int>() / 2);
	const int y = divider.at("y").get<int>() + (divider.at("height").get<int>() / 2);
	f.drag({"", 0, ui::Point{x, y}}, {"", 0, ui::Point{x, y - 100}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("editor.get", {{"editor", "lower"}}).at("lanesHeight").get<int>() > 0; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(box(".controller-lanes-footer").at("height").get<double>() >= 44 - 0.5);
	CHECK(bottom(".controller-lanes-footer") <= bottom(".key-editor") + 0.5);
}

TEST_CASE("a lower zone made lower after a drag of the divider keeps the note display's minimum, then gives way "
		  "with the footer inside",
	"[ui]")
{
	// The divider's minimum for the note display (80 dp) holds after the drag too, while the editor has room for it
	// and the lanes' footer; the view's lanesHeight stays, and the lanes get their height back with the room (#2749).
	Fixture f({1024, 768});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.setDpRatio(1.0F);
	f.app.appUi().showProject();
	f.app.appUi().docking().setVisible("project", "transportBar", false); // the zones have the window's height
	f.app.appUi().docking().setSize("project", "lower", 560.0);
	f.window = f.app.main().id();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#lower-zone .controller-lane").size() == 1; }));
	const auto box = [&f](const std::string& selector) { return f.box("#lower-zone " + selector); };
	const auto height = [&box](const std::string& selector) { return box(selector).at("height").get<double>(); };
	const auto bottom = [&box](const std::string& selector)
	{
		const Json found = box(selector);
		return found.at("y").get<double>() + found.at("height").get<double>();
	};
	const auto lanesHeight = [&f]
	{ return f.app.call("editor.get", {{"editor", "lower"}}).at("lanesHeight").get<int>(); };
	const auto footerInside = [&] { return bottom(".controller-lanes-footer") <= bottom(".key-editor") + 0.5; };
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json divider = box(".controller-lanes-divider");
	const int x = divider.at("x").get<int>() + (divider.at("width").get<int>() / 2);
	const int y = divider.at("y").get<int>() + (divider.at("height").get<int>() / 2);
	f.drag({"", 0, ui::Point{x, y}}, {"", 0, ui::Point{x, 2}});
	REQUIRE(f.app.waitUntil([&] { return lanesHeight() > 0; }));
	REQUIRE(f.app.waitUntil([&] { return std::abs(height(".controller-lane-list") - lanesHeight()) <= 1; }));
	const int asked = lanesHeight();
	const double editor = height(".key-editor");
	CHECK(height(".key-editor-body") >= 79.5);
	CHECK(footerInside());

	// 80 dp lower: the note display keeps its minimum and the lanes give way, the view's height unchanged.
	f.app.appUi().docking().setSize("project", "lower", 480.0);
	REQUIRE(f.app.waitUntil([&] { return height(".key-editor") < editor - 70; }));
	REQUIRE(f.app.waitUntil([&] { return height(".key-editor-body") >= 79.5 && footerInside(); }));
	CHECK(height(".controller-lane-list") < asked - 40);
	CHECK(lanesHeight() == asked);

	// Lower than the editor holds the minimum and the footer: the note display gives way, the footer stays inside.
	f.app.appUi().docking().setSize("project", "lower", 200.0);
	REQUIRE(f.app.waitUntil([&] { return height(".key-editor") < editor - 250; }));
	REQUIRE(f.app.waitUntil([&] { return height(".key-editor-body") < 79.5 && footerInside(); }));
	CHECK(height(".controller-lanes-footer") >= 22 - 0.5);
	CHECK(height(".controller-lane-list") <= 22 + 0.5); // 1 dp asked, the list's scrollbar keeps 22

	// Higher again: the lanes have the height they were dragged to.
	f.app.appUi().docking().setSize("project", "lower", 560.0);
	REQUIRE(f.app.waitUntil([&] { return std::abs(height(".controller-lane-list") - asked) <= 1; }));
	CHECK(height(".key-editor-body") >= 79.5);
	CHECK(footerInside());
}

TEST_CASE("the editor window's key editor and the in-place editor keep their controller lanes' height", "[ui]")
{
	// The lanes give way only in a low editor (#1775): in the editor window of 1200 x 800 dp the note display has its
	// 40% and more, and the lane its 64 dp. The in-place editor keeps the lane's height also with its toolbar and info
	// line shown, where the note display gets what is left.
	Fixture f;
	f.app.setDpRatio(1.0F);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane").size() == 1; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto height = [&f](const std::string& selector) { return f.box(selector).at("height").get<double>(); };
	CHECK(height(".key-editor-body") >= (0.4 * height(".key-editor")) - 0.5);
	CHECK(height(".controller-lane") >= 63.5);

	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	f.window = f.app.main().id();
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	const std::string editor = ".in-place-editor[track=\"" + std::to_string(f.track) + "\"]";
	f.app.call("editor.set", {{"editor", "inPlace:" + std::to_string(f.track)}, {"lanes", {{{"type", "velocity"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(editor + " .controller-lane").size() == 1; }));
	const std::string triangle =
		".track-list listitem[value=\"" + std::to_string(f.track) + "\"] .in-place-toolbar-toggle";
	REQUIRE(f.app.waitUntil([&] { return f.elements(triangle).at(0).at("visible") == true; }));
	f.click(of(triangle));
	REQUIRE(f.app.waitUntil([&] { return f.has(editor, "toolbar-shown"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(height(editor + " .controller-lane") >= 63.5);
	CHECK(height(editor + " .controller-lane-list") >= 63.5);
}

TEST_CASE("the event colors menu colors the notes by their part's color, its own or else its track's", "[ui]")
{
	// The Event Colors menu's Part (reference manual pp. 1133-1134): notes in the color of their part, which is its
	// own or its track's; selected notes keep the style sheets' look, and Velocity gives them their velocities' again.
	Fixture f;
	const std::vector<uint64_t> first = f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter}});
	f.app.call("track.set", {{"track", f.track}, {"color", "#2040e0"}});
	const auto other = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
						   .at("part")
						   .at("id")
						   .get<uint64_t>();
	const uint64_t own =
		f.app
			.call("note.add",
				{{"part", other},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("event.set", {{"events", {other}}, {"color", "#c04020"}});
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, other}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));
	const auto color = [&](uint64_t note)
	{
		const Json found = f.elements(noteSelector(note));
		return found.empty() ? std::string("none") : found.at(0).at("attributes").value("color", std::string());
	};
	CHECK(f.view().at("eventColors") == "velocity");

	f.click(of("#key-event-colors"));
	f.click(of("#key-event-colors-menu menuitem[event-colors=part]"));
	REQUIRE(f.app.waitUntil([&] { return color(own) == "#c04020"; }));
	CHECK(f.view().at("eventColors") == "part");
	CHECK(color(first[0]) == "#2040e0");
	CHECK(color(first[1]) == "#2040e0");
	CHECK(f.elements("#key-event-colors-menu menuitem[event-colors=part][checked]").size() == 1);
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Element* shown = nullptr;
	for (int i = 0; i < window->context().GetNumDocuments() && shown == nullptr; ++i)
		shown = window->context().GetDocument(i)->QuerySelector(noteSelector(own));
	REQUIRE(shown != nullptr);
	REQUIRE(shown->GetLocalProperty("background-color") != nullptr);
	CHECK(shown->GetLocalProperty("background-color")->Get<Rml::Colourb>() == Rml::Colourb(0xc0, 0x40, 0x20, 255));

	// A selected note shows as selected, without the color; the others keep theirs.
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", first[0]}}}}});
	REQUIRE(f.app.waitUntil([&] { return color(first[0]).empty(); }));
	CHECK(color(first[1]) == "#2040e0");

	f.click(of("#key-event-colors"));
	f.click(of("#key-event-colors-menu menuitem[event-colors=velocity]"));
	const Json velocity = f.app.call("settings.get", {{"key", "ui.eventColors"}}).at("value").at("velocity");
	REQUIRE(f.app.waitUntil([&] { return color(own) == velocity.at(4); })); // velocity 64
	CHECK(f.view().at("eventColors") == "velocity");
}

TEST_CASE("the drum editor and the in-place editor color notes through their event colors menu", "[ui]")
{
	// The drum editor and the in-place editor have the Event Colors menu too (reference manual pp. 1133-1134), the
	// in-place editor's with its suffix. Notes of a part that isn't editable, as with Active Part, keep the style
	// sheets' look.
	Fixture f;
	const std::vector<uint64_t> first = f.add({{0, 60, g_quarter}});
	f.app.call("track.set", {{"track", f.track}, {"color", "#2040e0"}});
	const auto other = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
						   .at("part")
						   .at("id")
						   .get<uint64_t>();
	const uint64_t own =
		f.app
			.call("note.add",
				{{"part", other},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("event.set", {{"events", {other}}, {"color", "#c04020"}});
	const auto color = [&](const std::string& scope, uint64_t note)
	{
		const Json found = f.elements(scope + noteSelector(note));
		return found.empty() ? std::string("none") : found.at(0).at("attributes").value("color", std::string());
	};

	// The drum editor.
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, other}}});
	f.app.call("editor.set", {{"editor", "window"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 2; }));
	f.click(of("#key-event-colors"));
	f.click(of("#key-event-colors-menu menuitem[event-colors=part]"));
	REQUIRE(f.app.waitUntil([&] { return color("", own) == "#c04020"; }));
	CHECK(f.view().at("eventColors") == "part");
	CHECK(color("", first[0]) == "#2040e0");

	// The in-place editor, showing the active part only: the other part's notes keep the style sheets' look.
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	f.window = f.app.main().id();
	const std::string view = "inPlace:" + std::to_string(f.track);
	const std::string editor = ".in-place-editor[track=\"" + std::to_string(f.track) + "\"] ";
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	f.app.call("editor.set", {{"editor", view}, {"editingMode", "activePart"}, {"activePart", other}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(editor + ".key-note").size() == 2; }));
	const std::string triangle =
		".track-list listitem[value=\"" + std::to_string(f.track) + "\"] .in-place-toolbar-toggle";
	REQUIRE(f.app.waitUntil([&] { return f.elements(triangle).at(0).at("visible") == true; }));
	f.click(of(triangle));
	REQUIRE(f.app.waitUntil([&] { return f.elements(editor + "#key-event-colors").at(0).at("visible") == true; }));
	f.click(of(editor + "#key-event-colors"));
	f.click(of("#key-event-colors-menu-inPlace-" + std::to_string(f.track) + " menuitem[event-colors=part]"));
	REQUIRE(f.app.waitUntil([&] { return color(editor, own) == "#c04020"; }));
	CHECK(f.app.call("editor.get", {{"editor", view}}).at("eventColors") == "part");
	CHECK(color(editor, first[0]).empty());

	// Activating the first part gives its notes their track's color and takes the other part's away.
	f.app.call("editor.set", {{"editor", view}, {"activePart", f.part}});
	REQUIRE(f.app.waitUntil([&] { return color(editor, first[0]) == "#2040e0"; }));
	CHECK(color(editor, own).empty());
}

TEST_CASE("the event colors menu colors notes by velocity, pitch, channel or grid position", "[ui]")
{
	// Velocity, the scheme at first, Pitch, Channel and Grid Match (reference manual pp. 1133-1136): each note in the
	// color of its velocity's range, its pitch class, its channel or its grid position, the cell within its bar when
	// it starts on the quantize grid, the palette's last color when it starts off it, its assigned voice, or whether
	// it matches the chord event playing at its start, its scale, both or neither (ui.eventColors). Setup opens the
	// scheme's dialog of colors, whose OK keeps the picker's changes and Cancel drops them; Part and Sound Slot have
	// no Setup. There is no Default.
	Fixture f;
	const std::vector<uint64_t> ids = f.add(
		{{0, 60, g_quarter}, {g_quarter, 61, g_quarter}, {g_quarter + 1, 62, g_quarter / 2}, // a tick after the beat
			{g_quarter - 1, 63, g_quarter / 2},                                              // a tick before it
			{7 * g_quarter / 2, 64, g_quarter / 2},         // the downbeat after a 7/8 bar
			{(7 * g_quarter / 2) + 1, 65, g_quarter / 2}}); // a tick after it
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", ids[1]}, {"velocity", 1.0}, {"channel", 2}}}}});
	f.app.call("quantize.set", {{"settings", {{"grid", "1/4"}}}});                   // a quarter per grid cell
	f.app.call("signature.add", {{"bar", 0}, {"numerator", 7}, {"denominator", 8}}); // the first bar is 7/8 long
	const Json colors = f.app.call("settings.get", {{"key", "ui.eventColors"}}).at("value");
	const auto color = [&](uint64_t note)
	{
		const Json found = f.elements(noteSelector(note));
		return found.empty() ? std::string("none") : found.at(0).at("attributes").value("color", std::string());
	};
	const auto choose = [&](const std::string& item)
	{
		f.click(of("#key-event-colors"));
		f.click(of("#key-event-colors-menu menuitem" + item));
	};
	REQUIRE(f.app.waitUntil([&] { return color(ids[1]) == colors.at("velocity").at(7); }));
	CHECK(color(ids[0]) == colors.at("velocity").at(4));
	CHECK(f.elements("#key-event-colors-menu menuitem[event-colors=default]").empty());
	choose("[event-colors=pitch]");
	REQUIRE(f.app.waitUntil([&] { return color(ids[1]) == colors.at("pitch").at(1); }));
	CHECK(color(ids[0]) == colors.at("pitch").at(0));
	choose("[event-colors=channel]");
	REQUIRE(f.app.waitUntil([&] { return color(ids[1]) == colors.at("channel").at(2); }));
	CHECK(color(ids[0]) == colors.at("channel").at(0));

	// Channel's setup: a color per channel; the picker recolors the selected one, and OK keeps it.
	const auto open = [&f] { return !f.elements("#event-colors-dialog").empty(); };
	const auto recolor = [&f](const std::string& value)
	{
		Rml::Element* picker = nullptr;
		const ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
		for (int i = 0; window != nullptr && i < window->context().GetNumDocuments() && picker == nullptr; ++i)
			picker = window->context().GetDocument(i)->QuerySelector("#event-colors-picker");
		REQUIRE(picker != nullptr);
		picker->SetAttribute("value", value);
		Rml::Dictionary parameters;
		parameters["value"] = Rml::String(value);
		picker->DispatchEvent(Rml::EventId::Change, parameters);
	};
	choose("[event-colors-setup]");
	REQUIRE(f.app.waitUntil(open));
	CHECK(f.elements("#event-colors-dialog .dialog-titlebar").at(0).value("text", "") == "Channel Colors Setup");
	REQUIRE(f.elements("#event-colors-list > listitem").size() == 16);
	f.click(of("#event-colors-list > listitem[value=\"3\"]"));
	recolor("#123456");
	f.click(of("#event-colors-ok"));
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	REQUIRE(f.app.waitUntil([&] { return color(ids[1]) == "#123456"; }));
	Json changed = colors;
	changed["channel"][2] = "#123456";
	CHECK(f.app.call("settings.get", {{"key", "ui.eventColors"}}).at("value") == changed);

	// Pitch's setup lists the 12 pitch classes; Cancel drops the change.
	choose("[event-colors=pitch]");
	choose("[event-colors-setup]");
	REQUIRE(f.app.waitUntil(open));
	REQUIRE(f.elements("#event-colors-list > listitem").size() == 12);
	recolor("#654321");
	f.click(of("#event-colors-cancel"));
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	CHECK(f.app.call("settings.get", {{"key", "ui.eventColors"}}).at("value") == changed);
	CHECK(color(ids[0]) == colors.at("pitch").at(0));

	// Grid Match (p. 1133): a note starting on a grid line in the color of its position in the bar, one starting off
	// the grid in the palette's last color, so that a chord's notes that don't start at the same grid position —
	// here one tick apart — get different colors.
	choose("[event-colors=gridMatch]");
	REQUIRE(f.app.waitUntil([&] { return color(ids[0]) == colors.at("gridMatch").at(0); })); // at the project start
	CHECK(color(ids[1]) == colors.at("gridMatch").at(1));  // a quarter on, the bar's second position
	CHECK(color(ids[2]) == colors.at("gridMatch").at(16)); // a tick after the beat: off the grid
	CHECK(color(ids[3]) == colors.at("gridMatch").at(16)); // a tick before it: off the grid
	CHECK(color(ids[2]) != color(ids[1]));
	// The grid counts from each bar's start, as quantize's does: the downbeat after the 7/8 bar (at 3.5 quarters,
	// not a multiple of the grid from the project's start) is on the grid in the bar's first position, and a tick
	// after it is off the grid.
	CHECK(color(ids[4]) == colors.at("gridMatch").at(0));
	CHECK(color(ids[5]) == colors.at("gridMatch").at(16));
	CHECK(color(ids[4]) != color(ids[5]));
	CHECK(f.view().at("eventColors") == "gridMatch");
	choose("[event-colors-setup]");
	REQUIRE(f.app.waitUntil(open));
	CHECK(f.elements("#event-colors-dialog .dialog-titlebar").at(0).value("text", "") == "Grid Colors Setup");
	REQUIRE(f.elements("#event-colors-list > listitem").size() == 17);
	f.click(of("#event-colors-list > listitem[value=\"2\"]"));
	recolor("#101010");
	f.click(of("#event-colors-ok"));
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	REQUIRE(f.app.waitUntil([&] { return color(ids[1]) == "#101010"; }));
	changed["gridMatch"][1] = "#101010";
	CHECK(f.app.call("settings.get", {{"key", "ui.eventColors"}}).at("value") == changed);
	CHECK(color(ids[0]) == colors.at("gridMatch").at(0));

	// Voice (p. 1133): a note in the color of its assigned voice (soprano 0 to bass 3), one without a voice in the
	// style sheets'. Voice's setup: a color per voice; the picker recolors the selected one, and OK keeps it.
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				{{{"id", ids[0]}, {"voice", 0}}, {{"id", ids[1]}, {"voice", 3}}, {{"id", ids[2]}, {"voice", 1}}}}});
	choose("[event-colors=voice]");
	REQUIRE(f.app.waitUntil([&] { return color(ids[0]) == colors.at("voice").at(0); }));
	CHECK(color(ids[1]) == colors.at("voice").at(3));
	CHECK(color(ids[2]) == colors.at("voice").at(1));
	CHECK(color(ids[3]).empty()); // no voice assigned
	CHECK(f.view().at("eventColors") == "voice");
	choose("[event-colors-setup]");
	REQUIRE(f.app.waitUntil(open));
	CHECK(f.elements("#event-colors-dialog .dialog-titlebar").at(0).value("text", "") == "Voice Colors Setup");
	REQUIRE(f.elements("#event-colors-list > listitem").size() == 4);
	f.click(of("#event-colors-list > listitem[value=\"2\"]"));
	recolor("#0a0b0c");
	f.click(of("#event-colors-ok"));
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	REQUIRE(f.app.waitUntil([&] { return color(ids[2]) == "#0a0b0c"; }));
	changed["voice"][1] = "#0a0b0c";
	CHECK(f.app.call("settings.get", {{"key", "ui.eventColors"}}).at("value") == changed);

	// Scale/Chords (pp. 1133, 1205-1207): a note in the color of whether it matches the chord event playing at its
	// start, its scale, both or neither, as the Scale Assistant's Use Chord Track takes the current chord and scale.
	// Here a C major chord over a C minor scale: C in both, C# in neither, D in the scale only, E in the chord only.
	f.app.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.app.call("chord.add", {{"position", 0}, {"scale", "C minor"}});
	f.app.call("chord.setTrack", {{"automaticScales", false}});
	choose("[event-colors=scaleChords]");
	REQUIRE(f.app.waitUntil([&] { return color(ids[0]) == colors.at("scaleChords").at(0); })); // C
	CHECK(color(ids[1]) == colors.at("scaleChords").at(3));                                    // C#: in neither
	CHECK(color(ids[2]) == colors.at("scaleChords").at(2));                                    // D: in the scale only
	CHECK(color(ids[3]) == colors.at("scaleChords").at(2)); // D#: in the scale only, C minor's third
	CHECK(color(ids[4]) == colors.at("scaleChords").at(1)); // E: in the chord only
	CHECK(color(ids[5]) == colors.at("scaleChords").at(2)); // F: in the scale only
	CHECK(f.view().at("eventColors") == "scaleChords");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements("#key-event-colors-menu menuitem[event-colors-setup][disabled]").empty()); // it has a setup
	// Its setup: four colors; Cancel drops the picker's change.
	choose("[event-colors-setup]");
	REQUIRE(f.app.waitUntil(open));
	CHECK(
		f.elements("#event-colors-dialog .dialog-titlebar").at(0).value("text", "") == "Chord and Scale Colors Setup");
	REQUIRE(f.elements("#event-colors-list > listitem").size() == 4);
	f.click(of("#event-colors-list > listitem[value=\"4\"]"));
	recolor("#0d0e0f");
	f.click(of("#event-colors-cancel"));
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	CHECK(f.app.call("settings.get", {{"key", "ui.eventColors"}}).at("value") == changed);
	CHECK(color(ids[1]) == colors.at("scaleChords").at(3));

	// Part has no setup.
	choose("[event-colors=part]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("eventColors") == "part"; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements("#key-event-colors-menu menuitem[event-colors-setup][disabled]").size() == 1);
	// Nor has Sound Slot; back on Velocity, Setup is enabled again.
	choose("[event-colors=soundSlot]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("eventColors") == "soundSlot"; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements("#key-event-colors-menu menuitem[event-colors-setup][disabled]").size() == 1);
	choose("[event-colors=velocity]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("eventColors") == "velocity"; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements("#key-event-colors-menu menuitem[event-colors-setup][disabled]").empty());
	CHECK(f.elements("#key-event-colors-menu menuitem[event-colors-setup]").size() == 1);
}

TEST_CASE("Indicate Transpositions shows the notes at the pitches they play", "[ui]")
{
	// Indicate Transpositions in the toolbar (#1766, reference manual pp. 419, 1260): a note after a transpose event
	// of 3 semitones shows 3 rows up; a drawn note gets the pitch that plays at the row under the mouse, and a move
	// changes the pitch by the rows dragged.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {2 * g_quarter, 60, g_quarter}});
	f.app.call("transpose.add", {{"position", 2 * g_quarter}, {"value", 3}});
	f.settle(); // off, the notes stay on their own rows
	f.scroll(63);
	CHECK(f.on(ids[0], 0.5, 60));
	CHECK(f.on(ids[1], 8.5, 60));
	const auto on = [&f](uint64_t id, double sixteenths, int pitch) { return f.on(id, sixteenths, pitch); };
	f.click(of(".key-input[setting=indicateTranspositions]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("indicateTranspositions") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=indicateTranspositions]", "checked"); }));
	f.scroll(63);
	CHECK(f.app.waitUntil([&] { return on(ids[0], 0.5, 60) && on(ids[1], 8.5, 63); }));

	f.tool("draw");
	f.click(f.at(12.5, 66));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
	CHECK(f.partNotes()[2].at("pitch") == 63);
	const auto drawn = f.partNotes()[2].at("id").get<uint64_t>();
	CHECK(f.app.waitUntil([&] { return on(drawn, 12.5, 66); }));

	f.tool("objectSelection");
	f.drag(f.at(8.5, 63), f.at(8.5, 64));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("pitch") == 61; }));
	CHECK(f.app.waitUntil([&] { return on(ids[1], 8.5, 64); }));

	// Off, every note is on its own row again.
	f.click(of(".key-input[setting=indicateTranspositions]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("indicateTranspositions") == false; }));
	f.settle();
	CHECK(on(ids[0], 0.5, 60));
	CHECK(on(ids[1], 8.5, 61));
	CHECK(on(drawn, 12.5, 63));
}

TEST_CASE("with Indicate Transpositions a note moved across a transpose event shows and plays where it lands", "[ui]")
{
	// A note dragged to a time after a transpose event of 3 semitones plays 3 semitones up there: the preview shows it
	// on that row and Acoustic Feedback plays that pitch, as after the release, while its pitch stays (#1766).
	Fixture f({1200, 800}, "instrument");
	f.probe();
	const std::vector<uint64_t> ids = f.add({{0, 60, g_sixteenth}});
	f.app.call("transpose.add", {{"position", 2 * g_quarter}, {"value", 3}});
	f.app.call("editor.set", {{"editor", "window"}, {"indicateTranspositions", true}, {"acousticFeedback", true}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("indicateTranspositions") == true; }));
	f.scroll(63);
	REQUIRE(f.app.waitUntil([&] { return f.on(ids[0], 0.5, 60); }));

	const double before = f.box(noteSelector(ids[0])).at("x").get<double>();
	f.app.ui().press(f.window, f.at(0.5, 60), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.plays({{0x90, 60, 100}}));
	f.app.ui().move(f.window, f.at(4.5, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.box(noteSelector(ids[0])).at("x").get<double>() > before + 1.5; }));
	CHECK(f.on(ids[0], 4.5, 60));
	f.app.ui().move(f.window, f.at(8.5, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.waitUntil([&] { return f.on(ids[0], 8.5, 63); }));
	CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}, {0x90, 63, 100}}));

	f.app.ui().release(f.window, f.at(8.5, 60), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("position") == 2 * g_quarter; }));
	CHECK(f.note(ids[0]).at("pitch") == 60);
	CHECK(f.app.waitUntil([&] { return f.on(ids[0], 8.5, 63); }));
	CHECK(f.plays({{0x90, 60, 100}, {0x80, 60, 0}, {0x90, 63, 100}, {0x80, 63, 0}}));
}

TEST_CASE("the drum editor shows the notes on their own rows with Indicate Transpositions on", "[ui]")
{
	// The view keeps Indicate Transpositions when the content changes to the drum editor, which has no toggle for it
	// and shows every note on its sound's row (#1766).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 38, g_sixteenth}, {2 * g_quarter, 38, g_sixteenth}});
	f.app.call("transpose.add", {{"position", 2 * g_quarter}, {"value", 3}});
	f.click(of(".key-input[setting=indicateTranspositions]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("indicateTranspositions") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.on(ids[1], 8.5, 41); }));

	f.app.call("editor.set", {{"editor", "window"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 2; }));
	CHECK(f.view().at("indicateTranspositions") == true);
	CHECK_FALSE(f.view().at("transpositions").empty());
	CHECK(f.elements(".key-input[setting=indicateTranspositions]").empty());
	f.scroll(38);
	const auto onSound = [&](uint64_t id, int pitch)
	{
		const Json note = f.box(noteSelector(id));
		const Json row = f.box(".drum-sound[pitch=\"" + std::to_string(pitch) + "\"]");
		const double center = note.at("y").get<double>() + (note.at("height").get<double>() / 2.0);
		return row.at("y").get<double>() <= center &&
			center <= row.at("y").get<double>() + row.at("height").get<double>();
	};
	CHECK(f.app.waitUntil([&] { return onSound(ids[0], 38) && onSound(ids[1], 38); }));
}

TEST_CASE("the key editor's and the drum editor's toolbars have sections of their own sets", "[ui]")
{
	// Their setup panes show, hide and order them (#1766, reference manual p. 1575); the in-place editors' are in
	// inplaceeditor_ui_tests.cpp.
	Fixture f;
	const ui::Docking& docking = f.app.appUi().docking();
	REQUIRE(f.app.waitUntil([&] { return !docking.sections("editorWindow", "keyEditorToolbar").empty(); }));
	CHECK(docking.sections("editorWindow", "keyEditorToolbar") ==
		std::vector<std::string>{"tools", "transpose", "stepInput", "autoSelect", "acousticFeedback", "snap",
			"soloEditor", "recordInEditor", "insertRetrospective", "trackLoop", "lengthQuantize", "insertVelocity",
			"autoScroll", "eventColors", "expression", "transpositions"});
	CHECK(docking.sections("editorWindow", "keyEditorInfoLine") ==
		std::vector<std::string>{"start", "end", "length", "pitch", "articulations", "lyric", "velocity",
			"releaseVelocity", "channel", "voice", "controllerType", "controllerStart", "controllerValue",
			"controllerChannel", "curveType"});
	CHECK(f.elements("#key-toolbar-setup [setup-section]").size() == 16);
	// Each setup row has the name of its section, in English: Step Input and Auto Select Controllers each once.
	f.app.ui().click(f.window, of(".key-editor-toolbar .key-tool[key-tool=draw]"), ui::MouseButton::Right, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.has("#key-toolbar-setup", "open"); }));
	std::vector<std::string> labels;
	for (const Json& item : f.elements("#key-toolbar-setup [setup-section]"))
		labels.push_back(item.at("text").get<std::string>());
	CHECK(std::count(labels.begin(), labels.end(), "Step Input") == 1);
	CHECK(std::count(labels.begin(), labels.end(), "Auto Select Controllers") == 1);
	// Independent Track Loop shows once the user adds it (p. 1142).
	CHECK(f.elements(".key-editor-toolbar [section=trackLoop].hidden").size() == 1);
	f.app.call("editor.set", {{"editor", "window"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil([&] { return !docking.sections("editorWindow", "drumEditorToolbar").empty(); }));
	CHECK(docking.sections("editorWindow", "drumEditorToolbar") ==
		std::vector<std::string>{"tools", "transpose", "stepInput", "autoSelect", "acousticFeedback", "snap",
			"soloEditor", "recordInEditor", "insertRetrospective", "trackLoop", "lengthQuantize", "insertVelocity",
			"autoScroll", "eventColors", "drumMap", "pitchVisibility", "solo", "names", "noteLength", "gridType"});
}

TEST_CASE("lyrics typed on the info line go over the notes from the selected one on", "[ui]")
{
	// #1860, docs/features/lyrics.md: the notes show their syllables, the Lyric field sets those of several notes, and
	// the selection moves on to the note after the last, where typing goes on.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}, {g_quarter, 62, g_quarter},
		{2 * g_quarter, 64, g_quarter}, {3 * g_quarter, 65, g_quarter}});
	// The info line clips what doesn't fit the editor window, and Lyric comes after the fields of the notes' time and
	// pitch: Start and End, which this test doesn't use, make room for it, as a user's Setup would.
	for (const char* section : {"start", "end"})
		f.app.appUi().docking().setSectionHidden("editorWindow", "keyEditorInfoLine", section, true);
	REQUIRE(f.app.waitUntil([&f] { return !f.elements(".key-editor-info textdisplay[field=lyric]").empty(); }));
	const auto type = [&f](const std::string& text)
	{
		f.click(of(".key-editor-info textdisplay[field=lyric]"), 2);
		f.app.ui().key(f.window, "Mod+A");
		f.app.ui().text(f.window, text);
		f.app.ui().key(f.window, "Enter");
	};
	const auto typed = [&f](size_t index)
	{
		const Json lyric = f.partNotes().at(index).value("lyric", Json::object());
		return lyric.value("text", std::string()) + (lyric.value("hyphen", false) ? "-" : "");
	};

	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[0]}; }));
	type("hel-lo wor");
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[3]}; }));
	CHECK(typed(0) == "hel-");
	CHECK(typed(1) == "lo");
	CHECK(typed(2) == "wor");
	CHECK(typed(3).empty());
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note-lyric").size() == 3; }));
	CHECK(f.elements(noteSelector(ids[2]) + " .key-note-lyric").at(0).at("text") == "wor");

	// The last note takes a syllable of its own; the selection stays on it. An empty text takes it away.
	type("ld");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note-lyric").size() == 4; }));
	CHECK(typed(3) == "ld");
	CHECK(f.selection() == std::vector<uint64_t>{ids[3]});
	type(" ");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note-lyric").size() == 3; }));
	CHECK(typed(3).empty());
}

TEST_CASE(
	"the note display's context menu edits the clicked note or the selection without changing the selection", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids =
		f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}, {2 * g_quarter, 67, g_quarter}});
	const auto rightClick = [&](const ui::Target& target, const std::vector<std::string>& modifiers = {})
	{
		f.app.ui().click(f.window, target, ui::MouseButton::Right, 1, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto visible = [&](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).at("visible").get<bool>();
	};
	const auto disabled = [&](const std::string& selector)
	{
		const Json found = f.elements("#key-note-menu " + selector);
		return found.empty() || found.at(0).at("attributes").contains("disabled");
	};
	const auto select = [&](uint64_t id, bool add = false)
	{
		f.click(of(noteSelector(id)), 1, add ? std::vector<std::string>{"shift"} : std::vector<std::string>{});
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const std::vector<uint64_t> chosen = f.selection();
				return std::find(chosen.begin(), chosen.end(), id) != chosen.end();
			}));
	};
	const auto stepName = [&]
	{
		const Json history = f.app.call("history.get");
		return history.at("steps").at(history.at("steps").size() - 1).at("action").get<std::string>();
	};

	// Off, as by default: a plain right click on an unselected note opens the note menu without selecting it.
	rightClick(of(noteSelector(ids[0])));
	REQUIRE(visible("#key-note-menu"));
	CHECK(!visible("#key-editor-toolbox"));
	CHECK(f.selection().empty());
	CHECK(!disabled("menuitem[note-action=cut]"));
	CHECK(!disabled("menuitem[note-action=copy]"));
	CHECK(disabled("menuitem[note-action=paste]"));
	CHECK(!disabled("menuitem[note-action=quantize]"));
	CHECK(!disabled("menuitem[note-action=mute]"));
	CHECK(disabled("menuitem[note-action=unmute]"));
	CHECK(!disabled("menuitem[note-action=editExpression]"));
	CHECK(!disabled("menuitem[note-action=convertToNoteExpression]"));
	CHECK(!disabled("menuitem[note-action=transpose][semitones=\"1\"]"));
	CHECK(!disabled("menuitem[note-action=transpose][semitones=\"-12\"]"));
	// Delete acts on the note clicked, leaves the selection alone and is one undo step.
	f.click(of("#key-note-menu menuitem[note-action=delete]"));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	CHECK(f.note(ids[0]).is_null());
	CHECK(f.selection().empty());
	CHECK(stepName() == "Remove notes");
	// The display loses the note and gets it back later than the engine: wait for both before clicking it.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));

	// With two notes selected, a right click on one of them acts on the selection.
	select(ids[0]);
	select(ids[1], true);
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
	rightClick(of(noteSelector(ids[0])));
	REQUIRE(visible("#key-note-menu"));
	f.click(of("#key-note-menu menuitem[note-action=mute]"));
	REQUIRE(
		f.app.waitUntil([&] { return f.note(ids[0]).value("mute", false) && f.note(ids[1]).value("mute", false); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.muted").size() == 2; }));
	CHECK(f.selection().size() == 2);
	CHECK(stepName() == "Change notes");
	f.app.call("history.undo");
	REQUIRE(
		f.app.waitUntil([&] { return !f.note(ids[0]).value("mute", false) && !f.note(ids[1]).value("mute", false); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.muted").empty(); }));

	// A right click on an unselected note acts on that note alone, without changing the selection.
	rightClick(of(noteSelector(ids[2])));
	REQUIRE(visible("#key-note-menu"));
	f.click(of("#key-note-menu menuitem[note-action=mute]"));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[2]).value("mute", false); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.muted").size() == 1; }));
	CHECK(!f.note(ids[0]).value("mute", false));
	CHECK(!f.note(ids[1]).value("mute", false));
	CHECK(f.selection().size() == 2);
	// The muted clicked note can be unmuted, not muted again.
	rightClick(of(noteSelector(ids[2])));
	REQUIRE(visible("#key-note-menu"));
	CHECK(disabled("menuitem[note-action=mute]"));
	CHECK(!disabled("menuitem[note-action=unmute]"));
	f.click(of("#key-note-menu menuitem[note-action=unmute]"));
	REQUIRE(f.app.waitUntil([&] { return !f.note(ids[2]).value("mute", false); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.muted").empty(); }));
	CHECK(f.selection().size() == 2);
}

TEST_CASE("the note context menu cuts, copies and pastes notes", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids =
		f.add({{0, 60, g_quarter}, {g_quarter, 64, g_quarter}, {2 * g_quarter, 67, g_quarter}});
	const auto rightClick = [&](const ui::Target& target, const std::vector<std::string>& modifiers = {})
	{
		f.app.ui().click(f.window, target, ui::MouseButton::Right, 1, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto visible = [&](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).at("visible").get<bool>();
	};
	const auto disabled = [&](const std::string& selector)
	{
		const Json found = f.elements("#key-note-menu " + selector);
		return found.empty() || found.at(0).at("attributes").contains("disabled");
	};
	const auto stepName = [&]
	{
		const Json history = f.app.call("history.get");
		return history.at("steps").at(history.at("steps").size() - 1).at("action").get<std::string>();
	};

	f.click(of(noteSelector(ids[0])));
	f.click(of(noteSelector(ids[1])), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));

	// Copy leaves the notes and the selection as they are.
	rightClick(of(noteSelector(ids[0])));
	REQUIRE(visible("#key-note-menu"));
	f.click(of("#key-note-menu menuitem[note-action=copy]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("note.clipboard").at("notes") == 2; }));
	CHECK(f.partNotes().size() == 3);
	CHECK(f.selection().size() == 2);

	// A cursor outside the editable parts disables Paste.
	f.app.call("transport.locate", {{"position", 4 * 24000}}); // past the one-bar part at 120 BPM, 48000 Hz
	rightClick(f.at(8, 60));
	REQUIRE(visible("#key-note-menu"));
	REQUIRE(f.app.waitUntil([&] { return disabled("menuitem[note-action=paste]"); }));
	f.app.ui().key(f.window, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));

	// Paste lands the copies at the project cursor, away from the click, keeping their spacing, as new notes.
	f.app.call("transport.locate", {{"position", 24000}}); // a quarter at 120 BPM, 48000 samples a second
	rightClick(f.at(8, 60));
	REQUIRE(visible("#key-note-menu"));
	REQUIRE(f.app.waitUntil([&] { return !disabled("menuitem[note-action=paste]"); }));
	f.click(of("#key-note-menu menuitem[note-action=paste]"));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 5; }));
	CHECK(f.selection().size() == 2);
	CHECK(stepName() == "Paste");
	std::vector<std::pair<int64_t, int>> pasted;
	for (const Json& note : f.partNotes())
		if (note.at("id") != ids[0] && note.at("id") != ids[1] && note.at("id") != ids[2])
			pasted.emplace_back(note.at("position").get<int64_t>(), note.at("pitch").get<int>());
	std::sort(pasted.begin(), pasted.end());
	CHECK(pasted == std::vector<std::pair<int64_t, int>>{{g_quarter, 60}, {2 * g_quarter, 64}});
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));

	// Cut takes the selected notes, records the step Cut, and undo puts them back.
	rightClick(of(noteSelector(ids[0])));
	REQUIRE(visible("#key-note-menu"));
	f.click(of("#key-note-menu menuitem[note-action=cut]"));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	CHECK(f.note(ids[0]).is_null());
	CHECK(f.note(ids[1]).is_null());
	CHECK(stepName() == "Cut");
	CHECK(f.app.call("note.clipboard").at("notes") == 2);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));
	f.app.call("editor.set", {{"editor", "window"}, {"selection", Json::array()}});
	REQUIRE(f.app.waitUntil([&] { return f.selection().empty(); }));

	// Cut on an unselected note cuts only that note and leaves the selection empty.
	rightClick(of(noteSelector(ids[2])));
	REQUIRE(visible("#key-note-menu"));
	f.click(of("#key-note-menu menuitem[note-action=cut]"));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	CHECK(f.note(ids[2]).is_null());
	CHECK(f.selection().empty());
	CHECK(f.app.call("note.clipboard").at("notes") == 1);
	CHECK(stepName() == "Cut");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 3; }));

	// A new project empties the lane clipboard without laneClipboard.changed: an editor that outlives it, such as the
	// lower zone's, has Paste disabled then, also with an editable part at the cursor.
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.appUi().showProject();
	f.window = f.app.main().id();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#lower-zone .key-note").size() == 3; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			ui::MidiEditor* editor = f.app.appUi().lowerZoneEditor();
			return editor != nullptr && editor->keyEditor() != nullptr &&
				f.elements("#lower-zone .key-editor").size() == 1;
		}));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().lowerZoneEditor()->keyEditor()->scrollToPitch(60); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	rightClick(f.at(4, 60));
	REQUIRE(visible("#key-note-menu"));
	REQUIRE(f.app.waitUntil([&] { return !disabled("menuitem[note-action=paste]"); }));
	f.app.ui().key(f.window, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-part").empty(); }));
	const uint64_t track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part =
		f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "New"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	f.app.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	f.app.call("transport.locate", {{"position", 24000}});
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({part})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#lower-zone .key-note").size() == 1; }));
	rightClick(f.at(8, 60));
	REQUIRE(visible("#key-note-menu"));
	REQUIRE(f.app.waitUntil([&] { return disabled("menuitem[note-action=paste]"); }));
}

TEST_CASE("the note context menu quantizes, transposes, sets articulations and opens note expression", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{60, 70, g_sixteenth}, {2 * g_quarter, 127, g_sixteenth}});
	const uint64_t off = ids[0];
	const uint64_t high = ids[1];
	const auto rightClick = [&](const ui::Target& target, const std::vector<std::string>& modifiers = {})
	{
		f.app.ui().click(f.window, target, ui::MouseButton::Right, 1, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto visible = [&](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).at("visible").get<bool>();
	};
	const auto disabled = [&](const std::string& selector)
	{
		const Json found = f.elements("#key-note-menu " + selector);
		return found.empty() || found.at(0).at("attributes").contains("disabled");
	};
	const auto stepName = [&]
	{
		const Json history = f.app.call("history.get");
		return history.at("steps").at(history.at("steps").size() - 1).at("action").get<std::string>();
	};
	const auto choose = [&](const std::string& submenu, const std::string& item)
	{
		f.app.ui().move(f.window, of(submenu));
		f.app.shell().step(std::chrono::milliseconds(0));
		const std::string selector = "#key-note-menu " + item;
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const Json found = f.elements(selector);
				return !found.empty() && found.at(0).at("visible").get<bool>();
			}));
		f.click(of(selector));
	};

	// Quantize moves the clicked note to the grid without selecting it, and undoes as Quantize.
	rightClick(of(noteSelector(off)));
	REQUIRE(visible("#key-note-menu"));
	f.click(of("#key-note-menu menuitem[note-action=quantize]"));
	REQUIRE(f.app.waitUntil([&] { return f.note(off).at("position") == 0; }));
	CHECK(f.selection().empty());
	CHECK(stepName() == "Quantize");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.note(off).at("position") == 60; }));

	// Transpose moves the selected notes up by a semitone.
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", off}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{off}; }));
	rightClick(of(noteSelector(off)));
	REQUIRE(visible("#key-note-menu"));
	choose("#key-note-transpose-submenu", "menuitem[note-action=transpose][semitones=\"1\"]");
	REQUIRE(f.app.waitUntil([&] { return f.note(off).at("pitch") == 71; }));
	CHECK(f.selection() == std::vector<uint64_t>{off});
	CHECK(stepName() == "Change notes");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.note(off).at("pitch") == 70; }));

	// A note at the top pitch disables transposing up, but not down.
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", high}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{high}; }));
	rightClick(of(noteSelector(high)));
	REQUIRE(visible("#key-note-menu"));
	CHECK(disabled("menuitem[note-action=transpose][semitones=\"1\"]"));
	CHECK(disabled("menuitem[note-action=transpose][semitones=\"12\"]"));
	CHECK(!disabled("menuitem[note-action=transpose][semitones=\"-1\"]"));
	f.app.ui().key(f.window, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));

	// Articulations: the track's attribute is toggled on the clicked/selected notes.
	const Json map = f.app
						 .call("articulationMap.add",
							 {{"name", "Strings"}, {"groups", {"Length"}},
								 {"articulations", {{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}}}}})
						 .at("map")
						 .at("id");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map}});
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", off}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{off}; }));
	REQUIRE(f.app.waitUntil(
		[&] { return !f.elements("#key-articulations-menu menuitem[articulation=Staccato]").empty(); }));
	rightClick(of(noteSelector(off)));
	REQUIRE(visible("#key-note-menu"));
	CHECK(!disabled("menuitem[note-action=articulation][articulation=Staccato]"));
	choose("#key-note-articulations-submenu", "menuitem[note-action=articulation][articulation=Staccato]");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json note = f.note(off);
			const Json names = note.value("articulations", Json::array());
			return std::find(names.begin(), names.end(), "Staccato") != names.end();
		}));
	CHECK(f.selection() == std::vector<uint64_t>{off});
	CHECK(stepName() == "Change notes");
	f.app.call("history.undo");

	// Edit Note Expression opens the expression editor on the clicked note without selecting it.
	f.app.call("note.set",
		{{"part", f.part},
			{"notes", {{{"id", off}, {"expressions", {{{"type", "tuning"}, {"position", 0}, {"value", 5.0}}}}}}}});
	f.click(of(".key-input[setting=showExpression]"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(noteSelector(off) + " .key-expression-step").empty(); }));
	f.app.call("editor.set", {{"editor", "window"}, {"selection", Json::array()}});
	REQUIRE(f.app.waitUntil([&] { return f.selection().empty(); }));
	rightClick(of(noteSelector(off)));
	REQUIRE(visible("#key-note-menu"));
	CHECK(!disabled("menuitem[note-action=editExpression]"));
	choose("#key-note-expression-submenu", "menuitem[note-action=editExpression]");
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".key-expression-editor .key-expression-step").empty(); }));
	CHECK(f.selection().empty());

	// Convert to Note Expression turns the track's controller event under the clicked note into its expression point.
	const Json inputs = Json::array({{{"type", "cc74"}, {"input", "cc1"}, {"min", 0.0}, {"max", 1.0}}});
	f.app.call("noteExpression.set", {{"track", f.track}, {"inputs", inputs}});
	f.app.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 90}, {"number", 1}, {"value", 1.0}, {"channel", 0}}}}});
	const auto controllers = [&]
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == f.part)
				return part.value("controllers", Json::array());
		return Json::array();
	};
	const auto hasPoint = [&](const std::string& type)
	{
		const Json note = f.note(off);
		if (note.is_null())
			return false;
		for (const Json& point : note.value("expressions", Json::array()))
			if (point.at("type") == type)
				return std::abs(point.at("value").get<double>() - 1.0) < 0.01 && point.at("position") == 30;
		return false;
	};
	REQUIRE(controllers().size() == 1);
	rightClick(of(noteSelector(off)));
	REQUIRE(visible("#key-note-menu"));
	CHECK(!disabled("menuitem[note-action=convertToNoteExpression]"));
	choose("#key-note-expression-submenu", "menuitem[note-action=convertToNoteExpression]");
	REQUIRE(f.app.waitUntil([&] { return hasPoint("cc74") && controllers().empty(); }));
	CHECK(stepName() == "Convert to note expression");
	CHECK(f.selection().empty());
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return controllers().size() == 1 && !hasPoint("cc74"); }));
	const Json restored = f.note(off);
	REQUIRE(!restored.is_null());
	const Json expressions = restored.value("expressions", Json::array());
	CHECK(expressions.size() == 1);
	CHECK(expressions.at(0).at("type") == "tuning");
}

TEST_CASE("the expression editor selects points with a rectangle, deletes, copies and pastes them", "[ui]")
{
	// Edit > Delete, Copy and Paste on selected note expression events (reference manual pp. 1311-1312).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}, {2 * g_quarter, 64, 2 * g_quarter}});
	const auto tuning = [](int64_t position, double value)
	{ return Json{{"type", "tuning"}, {"position", position}, {"value", value}}; };
	const Json expressions = Json::array({tuning(0, 0.0), tuning(g_quarter / 2, -24.0), tuning(g_quarter, 24.0),
		tuning(3 * g_quarter / 2, 0.0), {{"type", "pressure"}, {"position", g_quarter}, {"value", 0.5}}});
	f.app.call(
		"note.set", {{"part", f.part}, {"notes", Json::array({{{"id", ids[0]}, {"expressions", expressions}}})}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	const std::string steps = ".key-expression-area .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).size() == 4; }));
	f.app.shell().step(std::chrono::milliseconds(0));

	// A rectangle around the two middle tuning points selects them.
	f.drag(f.expressionArea(0.06, 0.8), f.expressionArea(0.6, 0.2));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps + ".selected").size() == 2; }));
	// Copy leaves the selection; Delete removes the selected points, keeping the others.
	f.app.ui().key(f.window, "Mod+C");
	f.app.ui().key(f.window, "Delete");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json note = f.note(ids[0]);
			const Json points = note.value("expressions", Json::array());
			return points.size() == 3;
		}));
	CHECK(f.elements(steps + ".selected").empty());
	{
		const Json points = f.note(ids[0]).at("expressions");
		CHECK(points.at(0).at("type") == "tuning");
		CHECK(points.at(0).at("position") == 0);
		CHECK(points.at(1).at("type") == "pressure");
		CHECK(points.at(2).at("position") == 3 * g_quarter / 2);
	}

	// Paste puts the copied tuning points on the other note, at their positions from its start, and replaces only
	// the stretch between the first and the last of them: the note's points before and after it stay.
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				Json::array({{{"id", ids[1]},
					{"expressions",
						Json::array(
							{tuning(0, 5.0), tuning(3 * g_quarter / 4, 7.0), tuning(3 * g_quarter / 2, 15.0)})}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).value("expressions", Json::array()).size() == 3; }));
	f.app.call(
		"editor.set", {{"editor", "window"}, {"selection", Json::array({{{"part", f.part}, {"note", ids[1]}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[1]}; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.note(ids[1]).value("expressions", Json::array());
			return points.size() == 4 && points.at(0).at("position") == 0 &&
				points.at(1).at("position") == g_quarter / 2 && points.at(2).at("position") == g_quarter &&
				points.at(3).at("position") == 3 * g_quarter / 2;
		}));
	CHECK(f.note(ids[1]).at("expressions").at(0).at("value") == 5.0);
	CHECK(f.note(ids[1]).at("expressions").at(1).at("value") == -24.0);
	CHECK(f.note(ids[1]).at("expressions").at(2).at("value") == 24.0);
	CHECK(f.note(ids[1]).at("expressions").at(3).at("value") == 15.0);
	// Pasting to another expression takes its range: pressure is 0 to 1.
	f.app.call("editor.set", {{"editor", "window"}, {"expressionType", "pressure"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == "Pressure"; }));
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.note(ids[1]).value("expressions", Json::array());
			return std::any_of(
				points.begin(), points.end(), [](const Json& point) { return point.at("type") == "pressure"; });
		}));
	int pressure = 0;
	const Json pasted = f.note(ids[1]);
	for (const Json& point : pasted.at("expressions"))
		if (point.at("type") == "pressure")
		{
			++pressure;
			CHECK(point.at("value").get<double>() >= 0.0);
			CHECK(point.at("value").get<double>() <= 1.0);
		}
	CHECK(pressure == 2);
}

TEST_CASE("the expression editor moves selected points, with Horizontal Snap and Ctrl to constrain them", "[ui]")
{
	// Moving selected note expression events (p. 1313), Horizontal Snap (p. 1309) and Ctrl/Cmd to restrict the
	// direction.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	const auto tuning = [](int64_t position, double value)
	{ return Json{{"type", "tuning"}, {"position", position}, {"value", value}}; };
	const Json points = Json::array(
		{tuning(0, 0.0), tuning(g_quarter / 2, -24.0), tuning(g_quarter, 24.0), tuning(7 * g_quarter / 4, 0.0)});
	f.app.call("note.set", {{"part", f.part}, {"notes", Json::array({{{"id", ids[0]}, {"expressions", points}}})}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() == 4; }));
	f.app.shell().step(std::chrono::milliseconds(0));

	const auto pointAt = [&](int64_t position, double value)
	{
		const double span = 2 * g_quarter;
		return f.expressionArea(static_cast<double>(position) / span, 1.0 - ((value + 48.0) / 96.0));
	};
	const auto findPoint = [&](int64_t position)
	{
		for (const Json& point : f.note(ids[0]).value("expressions", Json::array()))
			if (point.at("type") == "tuning" && point.at("position") == position)
				return point;
		return Json();
	};
	// Click the point at a quarter note to select it, then drag it a quarter of a quarter note right and down to 0.
	f.click(pointAt(g_quarter, 24.0));
	const std::string steps = ".key-expression-area .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps + ".selected").size() == 1; }));
	// A selected point is a 3 dp line instead of the hairline (keyeditor.rcss).
	CHECK(std::abs(f.elements(steps + ".selected").at(0).at("box").at("height").get<double>() - (3.0 * f.dpRatio())) <=
		0.75);
	f.drag(pointAt(g_quarter, 24.0), f.expressionArea(0.625, 0.5));
	const auto moved = [&]
	{
		const Json note = f.note(ids[0]);
		if (note.is_null())
			return Json();
		for (const Json& point : note.at("expressions"))
			if (point.at("type") == "tuning" &&
				std::abs(point.at("position").get<int64_t>() - (5 * g_quarter / 4)) <= g_quarter / 32)
				return point;
		return Json();
	};
	REQUIRE(f.app.waitUntil([&] { return !moved().is_null(); }));
	// The editor draws from its own copy of the project, which comes after the engine has the moved point: it is lit
	// again once that copy is there, and only then does the next press find it.
	const auto shown = [&] { return f.elements(steps + ".selected").size() == 1; };
	REQUIRE(f.app.waitUntil(shown));
	CHECK(findPoint(g_quarter).is_null());
	CHECK(std::abs(moved().at("value").get<double>()) <= 1.0);

	// Horizontal Snap makes the drag stick to the grid: 0.7 of the editor is 1.4 quarter notes, which snaps from
	// there to the next 16th note, 1.5 quarter notes.
	f.click(of(".key-input[setting=expressionHorizontalSnap]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionHorizontalSnap") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionHorizontalSnap]", "checked"); }));
	f.drag(f.expressionArea(0.625, 0.5), f.expressionArea(0.7, 0.5));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.note(ids[0]).value("expressions", Json::array());
			return std::any_of(points.begin(), points.end(), [](const Json& point)
				{ return point.at("type") == "tuning" && point.at("position") == 3 * g_quarter / 2; });
		}));
	REQUIRE(f.app.waitUntil(shown));
	CHECK(moved().is_null());

	// With Horizontal Snap off, Ctrl restricts the drag to the horizontal: the value stays.
	f.click(of(".key-input[setting=expressionHorizontalSnap]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionHorizontalSnap") == false; }));
	const double before = findPoint(3 * g_quarter / 2).at("value").get<double>();
	const ui::Target from = f.expressionArea(0.75, 0.5);
	const ui::Target to = f.expressionArea(0.97, 0.55);
	f.app.ui().drag(f.window, from, to, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.note(ids[0]).value("expressions", Json::array());
			return std::none_of(points.begin(), points.end(), [](const Json& point)
				{ return point.at("type") == "tuning" && point.at("position") == 3 * g_quarter / 2; });
		}));
	bool movedRight = false;
	const Json after = f.note(ids[0]);
	for (const Json& point : after.at("expressions"))
		if (point.at("type") == "tuning" && point.at("position").get<int64_t>() > 7 * g_quarter / 4)
		{
			movedRight = true;
			CHECK(std::abs(point.at("value").get<double>() - before) <= 0.01);
		}
	CHECK(movedRight);
}

TEST_CASE("the expression editor's One-Shot Mode and Horizontal Snap change what the draw tool does", "[ui]")
{
	// One-Shot Mode and Horizontal Snap (reference manual p. 1309).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	const Json points = Json::array({{{"type", "tuning"}, {"position", 0}, {"value", -10.0}},
		{{"type", "tuning"}, {"position", g_quarter}, {"value", 10.0}},
		{{"type", "pressure"}, {"position", 0}, {"value", 0.5}}});
	f.app.call("note.set", {{"part", f.part}, {"notes", Json::array({{{"id", ids[0]}, {"expressions", points}}})}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-area .key-expression-step").size() == 2; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string oneShot = ".key-input[setting=expressionOneShot]";
	const std::string snap = ".key-input[setting=expressionHorizontalSnap]";
	CHECK(f.elements(oneShot).size() == 1);
	CHECK(f.elements(snap).size() == 1);
	CHECK(!f.has(oneShot, "checked"));
	CHECK(!f.has(snap, "checked"));

	// One-Shot Mode: a click with the draw tool sets one fixed value at the note's start, replacing the expression's
	// points, while the other expressions stay.
	f.click(of(oneShot));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionOneShot") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(oneShot, "checked"); }));
	f.tool("draw");
	f.click(f.expressionArea(0.75, 0.25));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.note(ids[0]).value("expressions", Json::array());
			const auto tuning = std::count_if(
				points.begin(), points.end(), [](const Json& point) { return point.at("type") == "tuning"; });
			return tuning == 1 && points.size() == 2 &&
				std::any_of(points.begin(), points.end(),
					[](const Json& point)
					{
						return point.at("type") == "tuning" && point.at("position") == 0 &&
							std::abs(point.at("value").get<double>() - 24.0) <= 1.0;
					});
		}));
	// A drag to the left follows the mouse's last value, not the painted value furthest to the right.
	f.drag(f.expressionArea(0.75, 0.25), f.expressionArea(0.25, 0.75));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.note(ids[0]).value("expressions", Json::array());
			return std::any_of(points.begin(), points.end(),
				[](const Json& point)
				{
					return point.at("type") == "tuning" && point.at("position") == 0 &&
						std::abs(point.at("value").get<double>() - (-24.0)) <= 1.0;
				});
		}));
	// Off again: a normal draw adds a point where it clicks.
	f.click(of(oneShot));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionOneShot") == false; }));
	REQUIRE(f.app.waitUntil([&] { return !f.has(oneShot, "checked"); }));
	f.click(f.expressionArea(0.5, 0.5));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.note(ids[0]).value("expressions", Json::array());
			return std::count_if(points.begin(), points.end(),
					   [](const Json& point) { return point.at("type") == "tuning"; }) == 2;
		}));
	// Horizontal Snap: the click at 0.61 of the note's time lands on the 16th-note grid at 600 ticks.
	f.click(of(snap));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("expressionHorizontalSnap") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(snap, "checked"); }));
	f.click(f.expressionArea(0.61, 0.5));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.note(ids[0]).value("expressions", Json::array());
			return std::any_of(points.begin(), points.end(), [](const Json& point)
				{ return point.at("type") == "tuning" && point.at("position") == 5 * g_quarter / 4; });
		}));

	// An expression the plugin marks one-shot only always has One-Shot Mode on, and its range maps the height.
	Json view = f.view();
	view["expressionType"] = "plugin65536";
	view["noteExpressions"] = Json::array({{{"type", "plugin65536"}, {"name", "Own"}, {"shortName", "Own"},
		{"minimum", -2.0}, {"maximum", 2.0}, {"oneShot", true}}});
	ui::KeyEditor* keys = f.app.appUi().editorWindow()->keyEditor();
	REQUIRE(keys != nullptr);
	keys->show(f.app.call("project.get"), view);
	REQUIRE(f.app.waitUntil([&] { return f.has(oneShot, "checked"); }));
	CHECK(f.elements(".key-expression-type").at(0).at("text") == "Own");
	f.click(f.expressionArea(0.5, 0.25));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json note = f.note(ids[0]);
			if (note.is_null())
				return false;
			const Json points = note.value("expressions", Json::array());
			return std::any_of(points.begin(), points.end(),
				[](const Json& point)
				{
					return point.at("type") == "plugin65536" && point.at("position") == 0 &&
						std::abs(point.at("value").get<double>() - 1.0) <= 0.05;
				});
		}));
}

TEST_CASE("the expression editor's border smart controls transform the curve", "[ui]")
{
	// Tilt, compress, scale, move and stretch on the editor's borders (reference manual p. 1310).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	const auto tuning = [](int64_t position, double value)
	{ return Json{{"type", "tuning"}, {"position", position}, {"value", value}}; };
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto setPoints = [&](Json points)
	{
		const Json set = points;
		f.app.call("note.set",
			{{"part", f.part}, {"notes", Json::array({{{"id", ids[0]}, {"expressions", std::move(points)}}})}});
		REQUIRE(f.app.waitUntil([&] { return f.showsExpression(set, 2 * g_quarter); }));
	};
	const auto points = [&] { return f.note(ids[0]).value("expressions", Json::array()); };
	const auto close = [](double value, double expected, double tolerance = 2.0)
	{ return std::abs(value - expected) <= tolerance; };
	const auto valueAt = [&](size_t i) { return points().at(i).at("value").get<double>(); };
	const auto positionAt = [&](size_t i) { return points().at(i).at("position").get<int64_t>(); };
	const auto drag = [&](const ui::Target& from, const ui::Target& to, const std::vector<std::string>& modifiers = {})
	{
		f.app.ui().drag(f.window, from, to, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// Move Vertically: the upper border away from the middle moves all values.
	setPoints(Json::array({tuning(0, -20.0), tuning(g_quarter, 0.0), tuning(3 * g_quarter / 2, 20.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 3 && valueAt(0) == -20.0; }));
	drag(f.expressionTop(0.3), f.expressionArea(0.3, 0.2));
	REQUIRE(f.app.waitUntil([&] { return valueAt(0) < -20.0; }));
	CHECK(close(valueAt(1) - valueAt(0), 20.0, 0.5));
	CHECK(close(valueAt(2) - valueAt(0), 40.0, 0.5));

	// Scale Vertically: the middle of the upper border scales around the curve's lowest point, which stays.
	setPoints(Json::array({tuning(0, -20.0), tuning(g_quarter, 0.0), tuning(3 * g_quarter / 2, 20.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 3 && valueAt(0) == -20.0; }));
	drag(f.expressionTop(0.5), f.expressionArea(0.5, 0.2));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 3 && valueAt(1) < 0.0; }));
	CHECK(close(valueAt(0), -20.0, 0.75));
	CHECK(valueAt(1) < 0.0);
	CHECK(valueAt(1) > valueAt(0));
	CHECK(valueAt(2) < 20.0);
	CHECK(valueAt(2) > valueAt(1));
	CHECK(std::abs(((valueAt(1) - valueAt(0)) / (valueAt(2) - valueAt(0))) - 0.5) <= 0.05);

	// Tilt Left and Tilt Right: the corners tilt their half of the curve.
	setPoints(Json::array({tuning(0, -20.0), tuning(g_quarter, 0.0), tuning(3 * g_quarter / 2, 20.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 3 && valueAt(0) == -20.0; }));
	drag(f.expressionBorder(3, 3), f.expressionArea(0.1, 0.2));
	REQUIRE(f.app.waitUntil([&] { return valueAt(0) < -20.0; }));
	CHECK(valueAt(1) == 0.0);
	CHECK(valueAt(2) == 20.0);
	setPoints(Json::array({tuning(0, -20.0), tuning(g_quarter, 0.0), tuning((2 * g_quarter) - 1, 20.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 3 && valueAt(0) == -20.0; }));
	drag(f.expressionBorder(3, 3, true), f.expressionArea(0.9, 0.2));
	REQUIRE(f.app.waitUntil([&] { return valueAt(2) < 20.0; }));
	CHECK(valueAt(0) == -20.0);
	CHECK(valueAt(1) == 0.0);

	// Compress Left and Compress Right: Alt and a corner compresses the half's time toward the center.
	setPoints(Json::array({tuning(g_quarter / 2, 0.0), tuning(3 * g_quarter / 2, 0.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2 && positionAt(0) == g_quarter / 2; }));
	drag(f.expressionBorder(3, 3), f.expressionArea(0.3, 0.25), {"alt"});
	REQUIRE(f.app.waitUntil([&] { return positionAt(0) > g_quarter / 2; }));
	CHECK(positionAt(0) < g_quarter);
	CHECK(positionAt(1) == 3 * g_quarter / 2);
	setPoints(Json::array({tuning(g_quarter / 2, 0.0), tuning(3 * g_quarter / 2, 0.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2 && positionAt(0) == g_quarter / 2; }));
	drag(f.expressionBorder(3, 3, true), f.expressionArea(0.7, 0.25), {"alt"});
	REQUIRE(f.app.waitUntil([&] { return positionAt(1) < 3 * g_quarter / 2; }));
	CHECK(positionAt(1) > g_quarter);
	CHECK(positionAt(0) == g_quarter / 2);

	// Scale Around Absolute Center: the right border scales around the middle of the range.
	setPoints(Json::array({tuning(g_quarter / 2, 10.0), tuning(3 * g_quarter / 2, 30.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2 && valueAt(0) == 10.0; }));
	drag(f.expressionRight(0.5), f.expressionRight(0.4));
	REQUIRE(f.app.waitUntil([&] { return valueAt(0) > 10.0; }));
	CHECK(close(valueAt(0), 14.8, 2.0));
	CHECK(close(valueAt(1), 44.4, 2.0));
	// Scale Around Relative Center: Alt scales around the curve's own center.
	setPoints(Json::array({tuning(g_quarter / 2, 10.0), tuning(3 * g_quarter / 2, 30.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2 && valueAt(0) == 10.0; }));
	drag(f.expressionRight(0.5), f.expressionRight(0.4), {"alt"});
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2 && valueAt(0) < 10.0; }));
	CHECK(close(valueAt(0), 5.2, 2.0));
	CHECK(close(valueAt(1), 34.8, 2.0));

	// Stretch: the lower border stretches time from the curve's left edge, which stays.
	setPoints(Json::array({tuning(g_quarter / 2, 0.0), tuning(3 * g_quarter / 2, 0.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2 && positionAt(0) == g_quarter / 2; }));
	drag(f.expressionBottom(0.5), f.expressionBottom(0.7));
	REQUIRE(f.app.waitUntil([&] { return positionAt(1) > 3 * g_quarter / 2; }));
	CHECK(positionAt(0) == g_quarter / 2);
	CHECK(std::abs(positionAt(1) - static_cast<int64_t>(std::llround(1.9 * g_quarter))) <= g_quarter / 16);
}

TEST_CASE("the expression editor takes a point at the border before the smart control there", "[ui]")
{
	// A press asks for a point first, even at the top or the bottom of the range where the smart controls lie
	// (p. 1310).
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	const auto tuning = [](int64_t position, double value)
	{ return Json{{"type", "tuning"}, {"position", position}, {"value", value}}; };
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto setPoints = [&](Json points)
	{
		const Json set = points;
		f.app.call("note.set",
			{{"part", f.part}, {"notes", Json::array({{{"id", ids[0]}, {"expressions", std::move(points)}}})}});
		REQUIRE(f.app.waitUntil([&] { return f.showsExpression(set, 2 * g_quarter); }));
	};
	const auto points = [&] { return f.note(ids[0]).value("expressions", Json::array()); };
	const auto valueAt = [&](size_t i) { return points().at(i).at("value").get<double>(); };
	const auto positionAt = [&](size_t i) { return points().at(i).at("position").get<int64_t>(); };

	// The point at the top of the range, 48 at the top edge: pressing and dragging moves it in time and value.
	setPoints(Json::array({tuning(g_quarter / 2, 48.0), tuning(3 * g_quarter / 2, -48.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2 && valueAt(0) == 48.0; }));
	f.app.ui().drag(f.window, f.expressionTop(0.25), f.expressionArea(0.4, 0.4));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return positionAt(0) != g_quarter / 2; }));
	CHECK(valueAt(0) < 48.0);
	CHECK(valueAt(1) == -48.0);

	// The point at the bottom of the range: a press near the lower border moves it, not Stretch.
	setPoints(Json::array({tuning(g_quarter / 2, 48.0), tuning(3 * g_quarter / 2, -48.0)}));
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2 && valueAt(0) == 48.0; }));
	f.app.ui().drag(f.window, f.expressionBottom(0.75), f.expressionArea(0.6, 0.4));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return valueAt(1) > -48.0; }));
	CHECK(positionAt(1) != 3 * g_quarter / 2);
	CHECK(positionAt(0) == g_quarter / 2);
	CHECK(valueAt(0) == 48.0);
}

TEST_CASE("copying notes empties the expression editor's clipboard", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}, {2 * g_quarter, 64, 2 * g_quarter}});
	const auto tuning = [](int64_t position, double value)
	{ return Json{{"type", "tuning"}, {"position", position}, {"value", value}}; };
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				Json::array({{{"id", ids[0]},
					{"expressions", Json::array({tuning(g_quarter / 2, -24.0), tuning(g_quarter, 24.0)})}}})}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	const std::string steps = ".key-expression-area .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).size() == 2; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	// Copy the points, then clear the point selection and copy the note: the expression clipboard empties.
	f.drag(f.expressionArea(0.0, 0.9), f.expressionArea(0.6, 0.1));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps + ".selected").size() == 2; }));
	f.app.ui().key(f.window, "Mod+C");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(f.expressionArea(0.9, 0.9));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps + ".selected").empty(); }));
	f.app.ui().key(f.window, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("note.clipboard").at("notes") > 0; }));
	f.app.shell().step(std::chrono::milliseconds(0));

	// Paste puts the copied notes in the part rather than the old points on the other note.
	f.app.call(
		"editor.set", {{"editor", "window"}, {"selection", Json::array({{{"part", f.part}, {"note", ids[1]}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{ids[1]}; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const size_t before = f.partNotes().size();
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() > before; }));
	CHECK(f.note(ids[1]).value("expressions", Json::array()).empty());
}

TEST_CASE("the expression editor drops selected points the project no longer has", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, 2 * g_quarter}});
	const auto tuning = [](int64_t position, double value)
	{ return Json{{"type", "tuning"}, {"position", position}, {"value", value}}; };
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				Json::array({{{"id", ids[0]},
					{"expressions", Json::array({tuning(g_quarter / 2, -24.0), tuning(g_quarter, 24.0)})}}})}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	const std::string steps = ".key-expression-area .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps).size() == 2; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(f.expressionArea(0.25, 0.75));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps + ".selected").size() == 1; }));
	// Another client removes the points: the selection goes with them, so Delete removes the note.
	f.app.call(
		"note.set", {{"part", f.part}, {"notes", Json::array({{{"id", ids[0]}, {"expressions", Json::array()}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).value("expressions", Json::array()).empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(steps + ".selected").empty(); }));
	f.app.ui().key(f.window, "Delete");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().empty(); }));
}

TEST_CASE("the expression editor fits its controls on a short note", "[ui]")
{
	// One-Shot Mode and Horizontal Snap stand beside Parameter Selection (p. 1309).
	Fixture f;
	const int64_t length = g_sixteenth;
	const std::vector<uint64_t> ids = f.add({{g_bar - length, 60, length}});
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-input[setting=expressionDoubleClick]", "checked"); }));
	f.click(of(noteSelector(ids[0])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-expression-editor", "off"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto fits = [&](const std::string& type, const std::string& label)
	{
		f.app.call("editor.set", {{"editor", "window"}, {"expressionType", type}});
		REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == label; }));
		f.app.shell().step(std::chrono::milliseconds(0));
		const Json editor = f.box(".key-expression-editor");
		const std::vector<std::string> controls = {".key-expression-type", ".key-input[setting=expressionOneShot]",
			".key-input[setting=expressionHorizontalSnap]"};
		double row = 0.0;
		for (const std::string& control : controls)
		{
			const Json box = f.box(control);
			row += box.at("width").get<double>();
			CHECK(box.at("x").get<double>() + box.at("width").get<double>() <=
				editor.at("x").get<double>() + editor.at("width").get<double>() + 0.5);
		}
		INFO("type " << type << ", editor " << editor.at("width").get<double>() << ", controls row " << row);
		CHECK(editor.at("width").get<double>() >= row - 0.5);
	};
	fits("tuning", "Tuning");
	fits("polyPressure", "Poly Pressure");
}

TEST_CASE("MIDI > Note Expression > Trim Note Expression to Note Length and Remove Note Expression work in the "
		  "editor",
	"[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}});
	const Json initial = Json::array({{{"type", "tuning"}, {"position", 0}, {"value", 1.0}},
		{{"type", "tuning"}, {"position", g_quarter - 1}, {"value", 2.0}},
		{{"type", "tuning"}, {"position", g_quarter + 50}, {"value", 3.0}},
		{{"type", "tuning"}, {"position", g_quarter + 100}, {"value", 4.0}}});
	f.app.call("note.set",
		{{"part", f.part},
			{"notes", Json::array({{{"id", ids[0]}, {"releaseLength", 100}, {"expressions", initial}}})}});
	f.settle();
	f.app.appUi().showProject();
	for (const char* command : {"midi.trimNoteExpression", "midi.removeNoteExpression"})
		CHECK(f.app.ui()
				  .dom(std::nullopt,
					  std::string("#midi-menu #midi-note-expression-submenu menuitem[command=") + command + "]", 0)
				  .at("elements")
				  .size() == 1);
	const ui::WindowId windowId = f.window.value_or(0);
	ui::Window* window = f.app.shell().find(windowId);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("main-zone");
	REQUIRE(zone != nullptr);
	const auto points = [&] { return f.note(ids[0]).value("expressions", Json::array()); };
	// Trim: points at the note's end and after its release phase go, the one in the release phase stays.
	f.app.keys().run("midi.trimNoteExpression", Json::object(), *window, zone);
	f.app.call("engine.version");
	REQUIRE(points().size() == 3);
	CHECK(points().at(0).at("position") == 0);
	CHECK(points().at(1).at("position") == g_quarter - 1);
	CHECK(points().at(2).at("position") == g_quarter + 50);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Trim note expression");
	// Remove: all note expression data goes.
	f.app.keys().run("midi.removeNoteExpression", Json::object(), *window, zone);
	f.app.call("engine.version");
	REQUIRE(points().empty());
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Remove note expression");
}

TEST_CASE("the key editor's toolbar, info line and menus have no untranslated text in pseudo mode", "[ui]")
{
	Fixture f({1200, 800}, "midi", true);
	const std::vector<uint64_t> ids = f.add({{0, 60, g_quarter}});
	f.click(of(noteSelector(ids[0])));
	REQUIRE(f.app.waitUntil([&] { return f.has(noteSelector(ids[0]), "selected"); }));
	// Hidden elements still have their text and tooltips audited.
	const auto reveal = [](Json& node, auto&& self) -> void
	{
		if (!node.is_object())
			return;
		if (node.contains("visible"))
			node["visible"] = true;
		const Json classes = node.value("classes", Json::array());
		if (std::find(classes.begin(), classes.end(), "menu-keys") != classes.end())
			node["attributes"]["data-i18n-user"] = "";
		if (const auto children = node.find("children"); children != node.end())
			for (Json& child : *children)
				self(child, self);
	};
	const auto audit = [&](const std::string& selector)
	{
		const Json found = f.app.ui().dom(f.window, selector, 16).at("elements");
		REQUIRE(found.size() == 1);
		Json shown = found.at(0);
		reveal(shown, reveal);
		INFO(selector << ": " << shown.dump());
		CHECK(test::translatedTree(shown));
	};
	audit(".key-editor-toolbar");
	audit(".key-editor-info");
	audit(".key-expression-editor");
	audit(".key-editor-ruler");
	for (const char* menu : {"#key-length-menu", "#key-line-menu", "#key-editor-toolbox", "#key-expression-menu",
			 "#key-event-colors-menu", "#key-toolbar-setup", "#key-info-setup", "#key-select-menu", "#key-solo-menu",
			 "#key-note-menu", "#key-auto-scroll-menu", "#key-ruler-format-menu", "#key-articulations-menu"})
	{
		INFO(menu);
		audit(menu);
	}
}
