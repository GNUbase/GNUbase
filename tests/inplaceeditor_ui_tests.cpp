// SPDX-License-Identifier: GPL-3.0-or-later
// The in-place editor in the app (#131, docs/features/in-place-editor.md), driven with ui::Automation as MCP's UI
// tools drive it: opened from the MIDI menu, Edit In-Place and the inspector, a key editor over its track's lane with
// the notes on the project window's timeline, editing notes there without the event display taking the presses, and
// closing. tests/inplaceeditor_tests.cpp checks the engine's side.
#include "engine/time/tempomap.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/inplaceeditor.h"
#include "ui/keyeditor.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;
	// The quantize grid, a sixteenth: a click in the middle of one stays in it whichever pixel the click rounds to.
	constexpr int64_t g_sixteenth = g_quarter / 4;

	// A MIDI track, selected, with a one-bar part "Keys" in the second bar and two notes, C3 on its first beat and
	// E3 on its second, each a quarter long, and an audio track below it, in the project window at a dp ratio of 1.
	struct Fixture
	{
		// pseudoLocalized: the app startup pseudo-language option, for the audit of the text (#52).
		explicit Fixture(bool pseudoLocalized = false)
			: app(ui::Size{1200, 800}, pseudoLocalized), display(app.appUi().showProject())
		{
			app.setDpRatio(1.0F);
			app.call("snap.set", {{"on", true}}); // the in-place editors' Snap (p. 1261)
			track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			audio = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
			part =
				app.call("midiPart.add", {{"track", track}, {"position", g_bar}, {"length", g_bar}, {"name", "Keys"}})
					.at("part")
					.at("id")
					.get<uint64_t>();
			const Json added = app.call("note.add",
				{{"part", part},
					{"notes",
						{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
							{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}});
			for (const Json& note : added.at("notes"))
				notes.push_back(note.at("id").get<uint64_t>());
			REQUIRE(app.waitUntil(
				[this]
				{
					const Json& project = display.project();
					return project.is_object() && project.at("midiParts").size() == 1 &&
						project.at("midiParts").at(0).at("notes").size() == 2;
				}));
			app.appUi().trackList()->select({track});
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		std::string editor() const { return ".in-place-editor[track=\"" + std::to_string(track) + "\"]"; }

		// A track's row in the track list, and in it the strip at its right edge that hosts the in-place editor's
		// keyboard and, under it, its controller lane headers (reference manual p. 1259).
		static std::string rowOf(uint64_t of) { return ".track-list listitem[value=\"" + std::to_string(of) + "\"]"; }
		std::string row() const { return rowOf(track); }
		static std::string keysOf(uint64_t of) { return rowOf(of) + " .key-editor-keys"; }
		std::string keys() const { return keysOf(track); }
		static std::string laneHeadersOf(uint64_t of) { return rowOf(of) + " .track-lane-headers"; }
		std::string laneHeaders() const { return laneHeadersOf(track); }

		// The toolbar's triangle at the upper right of the track's row in the track list (reference manual p. 1259).
		std::string triangle() const
		{
			return ".track-list listitem[value=\"" + std::to_string(track) + "\"] .in-place-toolbar-toggle";
		}

		std::string note(uint64_t id) const { return editor() + " .key-note[note=\"" + std::to_string(id) + "\"]"; }

		Json view() { return app.call("editor.get", {{"editor", "inPlace:" + std::to_string(track)}}); }

		void click(const ui::Target& target, int count = 1)
		{
			app.ui().click(std::nullopt, target, ui::MouseButton::Left, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void click(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json found = elements(selector);
					return !found.empty() && found[0].at("visible").get<bool>();
				}));
			click(ui::Target{selector, 0, std::nullopt});
		}

		// The x of a time on the event display's timeline, in the window's pixels: project ticks, on its tempo map.
		double timelineX(int64_t ticks)
		{
			const double seconds = display.time().tempo.toSecondsExact(static_cast<double>(ticks));
			const ui::TimelineView& shown = display.view();
			return box(".event-area").at("x").get<double>() + ((seconds - shown.start) / shown.scale);
		}

		// A point of the in-place editor's grid at project ticks, on the pitch's row.
		ui::Target at(int64_t ticks, int pitch)
		{
			const Json grid = box(editor() + " .key-editor-grid");
			const double y = grid.at("y").get<double>() + ((127.5 - pitch) / 128.0 * grid.at("height").get<double>());
			return {
				"", 0, ui::Point{static_cast<int>(std::lround(timelineX(ticks))), static_cast<int>(std::lround(y))}};
		}

		// Waits until the editor shows the notes at their times on the timeline.
		void settle(size_t count)
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json shown = elements(editor() + " .key-note");
					if (shown.size() != count)
						return false;
					const Json notes = app.call("project.get").at("midiParts").at(0).at("notes");
					return std::all_of(notes.begin(), notes.end(),
						[&](const Json& each)
						{
							const Json found = elements(note(each.at("id").get<uint64_t>()));
							if (found.empty())
								return false;
							const int64_t start = g_bar + each.at("position").get<int64_t>();
							const double x = found.at(0).at("box").at("x").get<double>();
							const double width = found.at(0).at("box").at("width").get<double>();
							return std::abs(x - timelineX(start)) <= 1.5 &&
								std::abs(x + width - timelineX(start + each.at("length").get<int64_t>())) <= 1.5;
						});
				}));
		}

		// Waits until the display's project, which an in-place editor opens with, has that many notes, as the
		// constructor does. An editor opened before shows notes added since only after the display's read and two more
		// round trips, each with a draw, which a loaded runner drawing in software may not finish in a wait (#2037).
		void waitForNotes(size_t count)
		{
			REQUIRE(app.waitUntil(
				[this, count]
				{
					size_t read = 0;
					for (const Json& part : display.project().at("midiParts"))
						read += part.at("notes").size();
					return read == count;
				}));
		}

		void scroll(int pitch)
		{
			REQUIRE(
				app.waitUntil([&] { return app.appUi().inPlaceEditors()->keyEditor(track)->scrollToPitch(pitch); }));
			app.shell().step(std::chrono::milliseconds(0));
		}

		test::UiApp app;
		ui::EventDisplay& display;
		uint64_t track = 0;
		uint64_t audio = 0;
		uint64_t part = 0;
		std::vector<uint64_t> notes;
	};
}

TEST_CASE("the in-place editor lights the row keyboard's key at the mouse's pitch in its note display", "[ui]")
{
	// Reference manual p. 1204: the keyboard beside the grid in the track's row.
	Fixture f;
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.scroll(64);
	f.app.ui().move(std::nullopt, f.at(g_bar + g_quarter, 64));
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string first = f.keys() + " .key-editor-key[pitch=\"64\"]";
	REQUIRE(f.app.waitUntil([&] { return f.has(first, "mouse-pitch"); }));
	f.app.ui().move(std::nullopt, f.at(g_bar + g_quarter, 65));
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string second = f.keys() + " .key-editor-key[pitch=\"65\"]";
	REQUIRE(f.app.waitUntil([&] { return f.has(second, "mouse-pitch"); }));
	CHECK_FALSE(f.has(first, "mouse-pitch"));
	// Off the note display, over the track list's Add Track button, the highlight goes.
	f.app.ui().move(std::nullopt, ui::Target{"#add-track", 0, std::nullopt});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.has(second, "mouse-pitch"); }));
}

TEST_CASE("the in-place editor opens over its track's lane with the notes on the timeline", "[ui]")
{
	Fixture f;
	CHECK(f.elements(f.editor()).empty());
	// MIDI > Open In-Place Editor, for the selected track; an audio track selected too has none.
	f.app.appUi().trackList()->select({f.track, f.audio});
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"editor.openInPlace\"]");
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	CHECK(f.app.call("editor.inPlace").at("tracks") == Json::array({f.track}));
	CHECK(f.view().at("parts") == Json::array({f.part}));

	// The track's lane grows to hold it, and the editor lies over the lane.
	REQUIRE(f.app.waitUntil([&] { return f.display.trackHeight(f.track) == ui::g_inPlaceHeight; }));
	CHECK(f.display.trackHeight(f.audio) == ui::g_trackHeight);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = f.box(f.editor());
			const Json area = f.box(".event-area");
			const std::vector<double>& tops = f.display.laneTops();
			return std::abs(shown.at("y").get<double>() - area.at("y").get<double>() - tops[0]) <= 1 &&
				std::abs(shown.at("height").get<double>() - (tops[1] - tops[0])) <= 1 &&
				std::abs(shown.at("width").get<double>() - area.at("width").get<double>()) <= 1;
		}));
	// Its notes are where the ruler has their times, and its part's box spans the part's bar.
	f.settle(2);
	const Json partBox = f.box(f.editor() + " .editor-part[part=\"" + std::to_string(f.part) + "\"]");
	CHECK(std::abs(partBox.at("x").get<double>() - f.timelineX(g_bar)) <= 1.5);
	CHECK(std::abs(partBox.at("x").get<double>() + partBox.at("width").get<double>() - f.timelineX(2 * g_bar)) <= 1.5);
	// Zooming and scrolling the project window keep them there.
	f.display.zoomIn();
	f.settle(2);
	f.display.scrollTo(1.0);
	f.settle(2);

	// The toolbar and the info line show with the toggle.
	CHECK_FALSE(f.elements(f.editor() + " .key-editor-toolbar").at(0).at("visible").get<bool>());
	f.click(f.triangle());
	CHECK(f.has(f.editor(), "toolbar-shown"));
	CHECK(f.elements(f.editor() + " .key-editor-toolbar").at(0).at("visible").get<bool>());
	f.settle(2); // the grid's height changed, not its time axis

	// Edit In-Place closes it again: the lane is as high as before.
	f.app.keys().run("editor.editInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor()).empty(); }));
	CHECK(f.display.trackHeight(f.track) == ui::g_trackHeight);
	CHECK_FALSE(f.view().at("open").get<bool>());
	// An engine client opens it too, and a new project closes it.
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".in-place-editor").empty(); }));
}

TEST_CASE("the in-place editor edits notes as the key editor does, and the event display leaves them", "[ui]")
{
	Fixture f;
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.settle(2);
	f.scroll(62);

	// A click selects a note in the in-place editor's view; the project window's selection stays empty.
	f.click(f.note(f.notes[1]));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 1; }));
	CHECK(f.view().at("selection").at(0).at("note") == f.notes[1]);
	CHECK(f.has(f.note(f.notes[1]), "selected"));
	CHECK(f.display.selection().empty());

	// A double click on the empty grid inserts a note there, not a part on the lane.
	f.click(f.at(g_bar + (2 * g_quarter) + (g_sixteenth / 2), 62), 2);
	f.settle(3);
	const Json project = f.app.call("project.get");
	CHECK(project.at("midiParts").size() == 1);
	const Json added = project.at("midiParts").at(0).at("notes");
	CHECK(std::any_of(added.begin(), added.end(),
		[](const Json& each) { return each.at("pitch") == 62 && each.at("position") == 2 * g_quarter; }));

	// With the toolbar shown, the draw tool draws a note at the snapped time.
	// The toolbar wraps to three rows in Linux CI's 1024 pixels wide window: a taller lane keeps rows for the notes.
	f.display.setTrackHeight(f.track, 300);
	f.click(f.triangle());
	f.click(f.editor() + " .key-tool[key-tool=draw]");
	REQUIRE(f.has(f.editor() + " .key-tool[key-tool=draw]", "checked"));
	f.scroll(62);
	f.click(f.at(g_bar + (3 * g_quarter) + (g_sixteenth / 2), 62));
	f.settle(4);
	// While a note is being drawn, zooming the project window moves the notes and the drawn one with the timeline.
	f.app.ui().press(std::nullopt, f.at(g_bar + (g_sixteenth / 2), 63), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string drawn = f.editor() + " .key-note.drawing";
	REQUIRE(f.elements(drawn).size() == 1);
	f.display.zoomIn();
	f.settle(5); // the four notes and the one being drawn
	CHECK(std::abs(f.box(drawn).at("x").get<double>() - f.timelineX(g_bar)) <= 1.5);
	f.app.ui().release(std::nullopt, f.at(g_bar + (g_sixteenth / 2), 63), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(drawn).empty());
	f.display.zoomOut(); // the part added next in view again
	f.settle(5);
	// A part added to the track shows in the row of parts; a click on it activates it.
	const uint64_t later =
		f.app.call("midiPart.add", {{"track", f.track}, {"position", 3 * g_bar}, {"length", g_bar}, {"name", "More"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const std::string laterBox = f.editor() + " .editor-part[part=\"" + std::to_string(later) + "\"]";
	f.click(laterBox);
	REQUIRE(f.app.waitUntil([&] { return f.view().at("activePart") == later; }));
	CHECK(f.app.waitUntil([&] { return f.has(laterBox, "active"); }));
	CHECK(f.display.selection().empty());
}

TEST_CASE("the inspector's Edit In-Place opens and closes the selected track's in-place editor", "[ui]")
{
	Fixture f;
	f.app.appUi().docking().open("inspector");
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string button = "button[control=editInPlace]";
	REQUIRE(f.app.waitUntil([&] { return !f.has(button, "unavailable") && !f.elements(button).empty(); }));
	f.click(button);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(button);
			return found.at(0).value("attributes", Json::object()).contains("checked");
		}));
	f.click(button);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor()).empty(); }));
	// An audio track has none.
	f.app.appUi().trackList()->select({f.audio});
	REQUIRE(f.app.waitUntil([&] { return f.has(button, "unavailable"); }));
}

TEST_CASE("the in-place editor of a removed track shows again when an undo brings the track back", "[ui]")
{
	Fixture f;
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.app.call("track.remove", {{"track", f.track}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor()).empty(); }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.display.trackHeight(f.track) == ui::g_inPlaceHeight; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = f.box(f.editor());
			const std::vector<double>& tops = f.display.laneTops();
			return std::abs(shown.at("y").get<double>() - f.box(".event-area").at("y").get<double>() - tops[0]) <= 1 &&
				std::abs(shown.at("height").get<double>() - (tops[1] - tops[0])) <= 1;
		}));
	f.settle(2);
	// Edit In-Place closes the editor shown.
	f.app.keys().run("editor.editInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor()).empty(); }));
	CHECK(f.app.call("editor.inPlace").at("tracks").empty());
}

TEST_CASE("the inspector's Edit In-Place starts unchecked in another project", "[ui]")
{
	Fixture f;
	f.app.appUi().docking().open("inspector");
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string button = "button[control=editInPlace]";
	const auto checked = [&]
	{
		const Json found = f.elements(button);
		return !found.empty() && found.at(0).value("attributes", Json::object()).contains("checked");
	};
	REQUIRE(f.app.waitUntil([&] { return !f.has(button, "unavailable") && !f.elements(button).empty(); }));
	f.click(button);
	REQUIRE(f.app.waitUntil(checked));

	// The new project's ids start again: its first MIDI track may have the id of the track whose editor was open.
	f.app.call("project.new");
	const uint64_t track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json& project = f.display.project();
			if (!project.is_object())
				return false;
			// The new project's one track, not the old project's track with the same id: the list has had the
			// project.reset that clears its selection.
			const Json& tracks = project.at("tracks");
			return tracks.size() == 1 && tracks.at(0).at("id") == track;
		}));
	f.app.appUi().trackList()->select({track});
	REQUIRE(f.app.waitUntil([&] { return !f.has(button, "unavailable") && !f.elements(button).empty(); }));
	for (int i = 0; i < 5; ++i)
		f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(checked());
	f.click(button);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("editor.inPlace").at("tracks") == Json::array({track}); }));
	CHECK(f.app.waitUntil(checked));
}

TEST_CASE("two in-place editors and the lower zone's key editor have menus and selections of their own", "[ui]")
{
	Fixture f;
	const uint64_t strings = f.app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const uint64_t stringsPart =
		f.app.call("midiPart.add", {{"track", strings}, {"position", 0}, {"length", g_bar}, {"name", "Strings"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t held =
		f.app
			.call("note.add",
				{{"part", stringsPart},
					{"notes", {{{"position", g_quarter}, {"length", g_bar / 2}, {"pitch", 62}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("midiParts").size() == 2; }));
	f.app.appUi().trackList()->select({f.track, strings});
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	const std::string other = ".in-place-editor[track=\"" + std::to_string(strings) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(other + " .key-note").size() == 1; }));
	CHECK(f.app.call("editor.inPlace").at("tracks") == Json::array({f.track, strings}));
	f.settle(2);
	// The instrument track's lane grows too, and its note lies at its time.
	REQUIRE(f.app.waitUntil([&] { return f.display.trackHeight(strings) == ui::g_inPlaceHeight; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(other + " .key-note");
			return !found.empty() &&
				std::abs(found.at(0).at("box").at("x").get<double>() - f.timelineX(g_quarter)) <= 1.5;
		}));

	// The lower zone's key editor beside them.
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", {f.part}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".midi-editor .key-note").size() == 2; }));
	// Each editor's menus have ids of their own (ui::menuIdSuffix).
	for (const std::string& suffix :
		{std::string(), "-inPlace-" + std::to_string(f.track), "-inPlace-" + std::to_string(strings)})
	{
		INFO(suffix);
		CHECK(f.elements("#key-length-menu" + suffix).size() == 1);
		CHECK(f.elements("#key-editor-toolbox" + suffix).size() == 1);
		if (!suffix.empty())
			CHECK(f.elements("#in-place-editing-mode-menu" + suffix).size() == 1);
	}

	// A note selected in one editor is selected in its view only. The instrument track's lane is scrolled to the top
	// first: where the window opens smaller than asked, as on CI's macOS runner, which fits it to its 1024x684 monitor
	// (test::UiApp), the lower zone leaves the event display too little height to show it below the other two tracks.
	const std::vector<uint64_t>& lanes = f.display.laneTracks();
	const auto lane = std::find(lanes.begin(), lanes.end(), strings);
	REQUIRE(lane != lanes.end());
	f.display.scrollVertically(f.display.laneTops().at(static_cast<size_t>(lane - lanes.begin())));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().inPlaceEditors()->keyEditor(strings)->scrollToPitch(62); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(other + " .key-note[note=\"" + std::to_string(held) + "\"]");
	const auto viewOf = [&](const std::string& editor) { return f.app.call("editor.get", {{"editor", editor}}); };
	const std::string stringsView = "inPlace:" + std::to_string(strings);
	REQUIRE(f.app.waitUntil([&] { return viewOf(stringsView).at("selection").size() == 1; }));
	CHECK(f.view().at("selection").empty());
	CHECK(viewOf("lower").at("selection").empty());
	CHECK(f.display.selection().empty());
	f.display.scrollVertically(0.0);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::abs(f.box(f.editor()).at("y").get<double>() - f.box(".event-area").at("y").get<double>()) < 1.0;
		}));

	// The toolbar's multiple part controls (reference manual p. 1260): Part Editing Mode and Activate Part for
	// Editing, for the editor whose toolbar they are in. The part's name has an ampersand, which the button shows as
	// it is, encoded once.
	const uint64_t later =
		f.app.call("midiPart.add", {{"track", f.track}, {"position", 3 * g_bar}, {"length", g_bar}, {"name", "A & B"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.view().at("parts").size() == 2; }));
	f.click(f.triangle());
	const std::string suffix = "-inPlace-" + std::to_string(f.track);
	f.click(f.editor() + " .in-place-editing-mode");
	CHECK(f.elements("#in-place-editing-mode-menu" + suffix + " menuitem").size() == 2); // All Parts, Active Part
	f.click("#in-place-editing-mode-menu" + suffix + " menuitem[editing-mode=activePart]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("editingMode") == "activePart"; }));
	CHECK(viewOf(stringsView).at("editingMode") == "allParts");
	f.click(f.editor() + " .in-place-active-part");
	f.click("#in-place-active-part-menu" + suffix + " menuitem[active-part=\"" + std::to_string(later) + "\"]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("activePart") == later; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(f.editor() + " .in-place-active-part");
			return !found.empty() && found.at(0).value("text", std::string()) == "A & B";
		}));
	CHECK(viewOf(stringsView).at("activePart") == stringsPart);

	// Closing one leaves the other's menus.
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", false}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor()).empty(); }));
	CHECK(f.elements("#key-length-menu" + suffix).empty());
	CHECK(f.elements("#in-place-editing-mode-menu" + suffix).empty());
	CHECK(f.elements("#in-place-active-part-menu" + suffix).empty());
	CHECK(f.elements("#key-length-menu-inPlace-" + std::to_string(strings)).size() == 1);
	CHECK(f.elements("#key-length-menu").size() == 1);
}

TEST_CASE("dragging the keyboard's left part zooms the pitches of an in-place editor", "[ui]")
{
	// Reference manual p. 1261. The keyboard sits in the track's row of the track list, beside the editor (p. 1259):
	// the event display's start is the grid's own.
	Fixture f;
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.settle(2);
	// The row hosts the keyboard, and the editor has none of its own.
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.keys()).size() == 1; }));
	CHECK(f.elements(f.editor() + " .key-editor-keys").empty());
	const Json editorBox = f.box(f.editor());
	const Json area = f.box(".event-area");
	// The event display's start is the grid's own now, and the keyboard sits beside it, in the track list's column.
	CHECK(
		std::abs(f.box(f.editor() + " .key-editor-grid").at("x").get<double>() - editorBox.at("x").get<double>()) <= 1);
	CHECK(editorBox.at("x").get<double>() == area.at("x").get<double>());
	const Json host = f.box(".track-list listitem[value=\"" + std::to_string(f.track) + "\"] .track-keyboard");
	CHECK(host.at("x").get<double>() + host.at("width").get<double>() <= editorBox.at("x").get<double>());
	f.scroll(127); // the top of the pitches in view, where a zoom in keeps them
	const Json keyboard = f.box(f.keys());
	const Json grid = f.box(f.editor() + " .key-editor-grid");
	const Json body = f.box(f.editor() + " .key-editor-body");
	const int left = keyboard.at("x").get<int>() + 4; // the keyboard's left 12 dp
	const int high = body.at("y").get<int>() + 100;
	const double top = keyboard.at("y").get<double>();
	CHECK(std::abs(f.box(f.editor() + " .key-editor-row").at("height").get<double>() - 10.0) <= 0.5);
	// The keyboard in the row is as high as the note display's rows, starts where its grid does, and the host is as
	// high as the note display itself.
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.box(f.keys()).at("height").get<double>() - 1280.0) <= 1; }));
	CHECK(std::abs(keyboard.at("y").get<double>() - grid.at("y").get<double>()) <= 1);
	CHECK(std::abs(host.at("y").get<double>() - body.at("y").get<double>()) <= 1);
	CHECK(std::abs(host.at("height").get<double>() - body.at("height").get<double>()) <= 1);

	// A drag 100 px to the right doubles the rows' height; the pitch at the top of the view stays there.
	f.app.ui().drag(std::nullopt, {"", 0, ui::Point{left, high}}, {"", 0, ui::Point{left + 100, high}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(f.box(f.editor() + " .key-editor-row").at("height").get<double>() - 20.0) <= 0.5);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.box(f.keys()).at("height").get<double>() - 2560.0) <= 1; }));
	CHECK(std::abs(f.box(f.keys() + " .key-editor-key[pitch=\"127\"]").at("y").get<double>() - top) <= 1);

	// A drag 80 px up scrolls the pitches down by as much, in the row's keyboard as in the editor's rows.
	f.app.ui().drag(std::nullopt, {"", 0, ui::Point{left, high}}, {"", 0, ui::Point{left, high - 80}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(f.box(f.keys() + " .key-editor-key[pitch=\"127\"]").at("y").get<double>() - (top - 80)) <= 1);
}

TEST_CASE("an in-place editor has no Zoom tool and keeps its notes on the timeline as the project window zooms", "[ui]")
{
	// The in-place editor is the project window's timeline in its track's row (reference manual p. 1259): it zooms
	// only vertically, from its keyboard (p. 1261), so its toolbar and its toolbox have no Zoom tool, and its notes
	// stay at the ruler's positions as the project window zooms and scrolls.
	Fixture f;
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	const std::string suffix = "-inPlace-" + std::to_string(f.track);
	CHECK(f.elements(f.editor() + " .key-tool[key-tool=zoom]").empty());
	CHECK(f.elements("#key-editor-toolbox" + suffix + " > menuitem[key-tool=zoom]").empty());
	f.settle(2);
	f.display.zoomIn();
	f.settle(2);
	f.display.scrollTo(1.0);
	f.settle(2);
	f.display.zoomOut();
	f.settle(2);
}

TEST_CASE("the in-place editor's lane menu opens from the track's row and chooses a controller", "[ui]")
{
	// Reference manual pp. 1160-1161: the lane's name button, in the lane header in the track's row under the
	// keyboard (p. 1259), opens the lane menu, which chooses what the lane shows.
	Fixture f;
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.app.call("editor.set",
		{{"editor", "inPlace:" + std::to_string(f.track)},
			{"lanes", {{{"type", "velocity"}}, {{"type", "controller"}, {"number", 1}}}}});
	// The row hosts a header per lane, under the keyboard, each at its lane's height in the editor.
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.laneHeaders() + " .controller-lane-header").size() == 2; }));
	const auto aligned = [](const Json& header, const Json& lane)
	{
		return std::abs(header.at("y").get<double>() - lane.at("y").get<double>()) <= 1 &&
			std::abs(header.at("height").get<double>() - lane.at("height").get<double>()) <= 1;
	};
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json headers = f.elements(f.laneHeaders() + " .controller-lane-header");
			const Json lanes = f.elements(f.editor() + " .controller-lane");
			return headers.size() == 2 && lanes.size() == 2 &&
				aligned(headers.at(0).at("box"), lanes.at(0).at("box")) &&
				aligned(headers.at(1).at("box"), lanes.at(1).at("box"));
		}));
	const Json keyboardHost = f.box(f.row() + " .track-keyboard");
	const Json headersHost = f.box(f.laneHeaders());
	CHECK(headersHost.at("y").get<double>() >=
		keyboardHost.at("y").get<double>() + keyboardHost.at("height").get<double>() - 1);
	// The editor's own headers take no width: the lanes' areas span the editor, under the grid.
	CHECK(f.box(f.editor() + " .controller-lane-header").at("width").get<double>() <= 1);
	CHECK(std::abs(f.box(f.editor() + " .controller-lane-area").at("x").get<double>() -
			  f.box(f.editor()).at("x").get<double>()) <= 1);

	// The lane menu opens from the row's header and changes the lane's type.
	const std::string menu = "#controller-lane-menu-inPlace-" + std::to_string(f.track);
	f.click(f.laneHeaders() + " .controller-lane-type[lane-menu=\"1\"]");
	f.click(menu + " menuitem[lane-type=probability]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("lanes").at(1).at("type") == "probability"; }));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(f.laneHeaders() + " .controller-lane-type").at(1).at("text") == "Play Probability"; }));
}

TEST_CASE("the Articulations lane's controls work from the in-place editor's row", "[ui]")
{
	// Reference manual pp. 1287-1288: Collapse All Groups, Expand All Groups and Show/Hide Sound Slots Lane, in the
	// Articulations lane's header in the track's row under the keyboard (p. 1259).
	Fixture f;
	const Json map = f.app.call("articulationMap.add",
		{{"name", "Strings"}, {"groups", {"Length", "Style"}},
			{"articulations",
				{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 1}}}},
			{"slots", {{{"name", "Arco"}}}}});
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map.at("map").at("id")}});
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.app.call("editor.set",
		{{"editor", "inPlace:" + std::to_string(f.track)},
			{"lanes", {{{"type", "velocity"}}, {{"type", "articulations"}}}}});
	// The articulations' names and the lane's controls are in the row's header, at the lane's height.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.elements(f.laneHeaders() + " .articulation-name").size() == 2 &&
				f.elements(f.laneHeaders() + " .articulation-control").size() == 3;
		}));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json header = f.box(f.laneHeaders() + " .controller-lane-header[lane=\"1\"]");
			const Json lane = f.box(f.editor() + " .controller-lane[lane=\"1\"]");
			return std::abs(header.at("y").get<double>() - lane.at("y").get<double>()) <= 1 &&
				std::abs(header.at("height").get<double>() - lane.at("height").get<double>()) <= 1;
		}));

	// A lane's control in the row, clicked once its header has followed the lane list's scroll into view: the
	// Articulations lane lies below the velocity lane, past the lane list's lower edge, so the list is scrolled first.
	const auto control = [&](const std::string& action)
	{
		const std::string button = f.laneHeaders() + " .articulation-control[lane-action=" + action + "]";
		f.app.ui().wheel(std::nullopt, {f.editor() + " .controller-lane-list", 0, std::nullopt}, 0.0F, 6.0F);
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const Json host = f.box(f.laneHeaders());
				const Json box = f.box(button);
				return box.at("y").get<double>() >= host.at("y").get<double>() - 1 &&
					box.at("y").get<double>() + box.at("height").get<double>() <=
					host.at("y").get<double>() + host.at("height").get<double>() + 1;
			}));
		f.click(button);
	};

	// Collapse All Groups and Expand All Groups, clicked in the row.
	control("collapseGroups");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("collapsedGroups") == Json::array({0, 1}); }));
	control("expandGroups");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("collapsedGroups").empty(); }));
}

TEST_CASE("a double click on the lanes' footer closes the in-place editor", "[ui]")
{
	// Reference manual p. 1261: a double click below the controller display closes it; the footer strip under the
	// lanes is that place.
	Fixture f;
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));

	// A double click on the footer's empty place, right of its buttons, closes the editor.
	const Json footer = f.box(f.editor() + " .controller-lanes-footer");
	const ui::Target empty{"", 0,
		ui::Point{footer.at("x").get<int>() + footer.at("width").get<int>() - 10,
			footer.at("y").get<int>() + (footer.at("height").get<int>() / 2)}};
	f.click(empty, 2);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor()).empty(); }));
	CHECK_FALSE(f.view().at("open").get<bool>());

	// A double click on one of the footer's buttons doesn't close it.
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.click(ui::Target{f.editor() + " #controller-lane-create", 0, std::nullopt}, 2);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(f.editor()).size() == 1);
	CHECK(f.view().at("open").get<bool>());
}

TEST_CASE("a note dragged from one in-place editor to another moves to that track's part", "[ui]")
{
	// Reference manual p. 1261: "You can drag notes from one In-Place Editor to another."
	Fixture f;
	const uint64_t other = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	// The other track's part starts a bar later than this one's, so the move can't but count on the timeline.
	const uint64_t otherPart =
		f.app
			.call(
				"midiPart.add", {{"track", other}, {"position", 2 * g_bar}, {"length", 2 * g_bar}, {"name", "Strings"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("midiParts").size() == 2; }));
	f.app.call("editor.inPlace", {{"tracks", {f.track, other}}, {"open", true}});
	const std::string lane = ".in-place-editor[track=\"" + std::to_string(other) + "\"]";
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(f.editor() + " .key-note").size() == 2 && f.elements(lane + " .key-note").empty(); }));
	f.settle(2);

	// A point of the other editor's grid at project ticks, on the pitch's row.
	const auto otherAt = [&](int64_t ticks, int pitch)
	{
		const Json grid = f.box(lane + " .key-editor-grid");
		const double y = grid.at("y").get<double>() + ((127.5 - pitch) / 128.0 * grid.at("height").get<double>());
		return ui::Target{
			"", 0, ui::Point{static_cast<int>(std::lround(f.timelineX(ticks))), static_cast<int>(std::lround(y))}};
	};
	const auto partNotes = [&](uint64_t part)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				return each.at("notes");
		return Json::array();
	};
	const auto steps = f.app.call("history.get").at("steps").size();
	Json source = Json::object();
	for (const Json& note : partNotes(f.part))
		if (note.at("id") == f.notes[0])
			source = note;
	REQUIRE(source.is_object());

	// The first note, C3 on the bar's first beat, dragged into the other editor's third bar at E3: it moves to
	// that track's part, under the mouse less the half beat the press grabbed it by, with its length and velocity,
	// as one undo step. Its position counts from the other part's later start.
	f.app.ui().drag(std::nullopt, f.at(g_bar + (g_quarter / 2), 60), otherAt((2 * g_bar) + (g_quarter / 2), 64));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return partNotes(otherPart).size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(lane + " .key-note").size() == 1; }));
	CHECK(partNotes(f.part).size() == 1);
	const Json moved = partNotes(otherPart).at(0);
	CHECK(moved.at("id") == f.notes[0]); // note.move keeps the ids
	CHECK(moved.at("position") == 0);
	CHECK(moved.at("pitch") == 64);
	CHECK(std::abs(f.box(lane + " .key-note").at("x").get<double>() - f.timelineX(2 * g_bar)) <= 1.5);
	CHECK(moved.at("length") == g_quarter);
	CHECK(moved.at("velocity") == source.at("velocity"));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Move notes"); // also for several parts (#2014)
	// The moved note left its editor's selection.
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").empty(); }));

	// Both notes back where they were, in the engine and on the screen.
	const auto restored = [&]
	{
		REQUIRE(f.app.waitUntil(
			[&]
			{
				return partNotes(otherPart).empty() && partNotes(f.part).size() == 2 &&
					f.elements(lane + " .key-note").empty() && f.elements(f.editor() + " .key-note").size() == 2;
			}));
	};

	// Undo brings it back.
	f.app.call("history.undo");
	restored();

	// A drag to a time where the other track has no part leaves the note where it was.
	f.app.ui().drag(std::nullopt, f.at(g_bar + (g_quarter / 2), 60), otherAt(g_quarter, 60));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	CHECK(partNotes(otherPart).empty());
	CHECK(partNotes(f.part).size() == 2);
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);

	// Both notes selected: a drag whose press lands in the other part takes them both, each keeping its distance
	// to the pressed one, as one undo step: the history goes on by one, also with the undone step dropped.
	f.click(f.note(f.notes[0]));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 1; }));
	f.app.ui().click(std::nullopt, {f.note(f.notes[1]), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 2; }));
	const auto position = f.app.call("history.get").at("position").get<int64_t>();
	f.app.ui().drag(std::nullopt, f.at(g_bar + (g_quarter / 2), 60), otherAt((2 * g_bar) + (g_quarter / 2), 62));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return partNotes(otherPart).size() == 2; }));
	CHECK(partNotes(f.part).empty());
	std::map<int, int64_t> placed;
	for (const Json& note : partNotes(otherPart))
		placed[note.at("pitch").get<int>()] = note.at("position").get<int64_t>();
	CHECK(placed[62] == 0);
	CHECK(placed[66] == g_quarter);
	CHECK(f.app.call("history.get").at("position").get<int64_t>() == position + 1);
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);

	// Undo brings both back, into the selection they were in; a drag that would put a note before the other
	// part's start moves nothing.
	f.app.call("history.undo");
	restored();
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 2; }));
	// The press on the second note, dropped at the other part's start: the first note would land on the timeline
	// before it.
	f.app.ui().drag(
		std::nullopt, f.at(g_bar + g_quarter + (g_quarter / 2), 64), otherAt((2 * g_bar) + (g_quarter / 2), 62));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(partNotes(otherPart).empty());
	CHECK(partNotes(f.part).size() == 2);
	CHECK(f.app.call("history.get").at("position").get<int64_t>() == position);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
}

TEST_CASE("selected controller events go along with notes dragged from one in-place editor to another", "[ui]")
{
	// The key editor moves the selected controller events with the selected notes (reference manual p. 1188), so a
	// drag into another in-place editor (p. 1261) takes them to that track's part too.
	Fixture f;
	const uint64_t other = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherPart =
		f.app.call("midiPart.add", {{"track", other}, {"position", 2 * g_bar}, {"length", 2 * g_bar}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t controller =
		f.app
			.call("controller.add",
				{{"part", f.part}, {"controllers", {{{"position", g_quarter / 2}, {"number", 1}, {"value", 0.5}}}}})
			.at("controllers")
			.at(0)
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("midiParts").size() == 2; }));
	f.app.call("editor.inPlace", {{"tracks", {f.track, other}}, {"open", true}});
	const std::string lane = ".in-place-editor[track=\"" + std::to_string(other) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(lane + " .key-editor-grid").empty(); }));
	f.settle(2);
	f.app.call("editor.set",
		{{"editor", "inPlace:" + std::to_string(f.track)}, {"selection", {{{"part", f.part}, {"note", f.notes[0]}}}},
			{"controllerSelection", {{{"part", f.part}, {"controller", controller}}}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.elements(f.note(f.notes[0]) + ".selected").size() == 1 &&
				f.view().at("controllerSelection").size() == 1;
		}));
	const auto partOf = [&](uint64_t part)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				return each;
		return Json::object();
	};
	const auto steps = f.app.call("history.get").at("steps").size();

	// The note dragged a bar later into the other editor: the controller event half a beat after its start lands
	// half a beat into the other part, which starts there, with its id.
	const Json grid = f.box(lane + " .key-editor-grid");
	const double y = grid.at("y").get<double>() + ((127.5 - 64) / 128.0 * grid.at("height").get<double>());
	f.app.ui().drag(std::nullopt, f.at(g_bar + (g_quarter / 2), 60),
		ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(f.timelineX((2 * g_bar) + (g_quarter / 2)))),
				static_cast<int>(std::lround(y))}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return partOf(otherPart).at("controllers").size() == 1; }));
	const Json moved = partOf(otherPart).at("controllers").at(0);
	CHECK(moved.at("id") == controller);
	CHECK(moved.at("position") == g_quarter / 2);
	CHECK(moved.at("number") == 1);
	CHECK(partOf(f.part).at("controllers").empty());
	CHECK(partOf(otherPart).at("notes").size() == 1);
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);

	// One undo brings the note and the controller event back.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return partOf(f.part).at("controllers").size() == 1; }));
	CHECK(partOf(f.part).at("controllers").at(0).at("position") == g_quarter / 2);
	CHECK(partOf(f.part).at("notes").size() == 2);
	CHECK(partOf(otherPart).at("controllers").empty());
}

TEST_CASE("a controller event of another source part goes along as one undo step with the dragged note", "[ui]")
{
	// A note selected in one part of the track and a controller event in another: the second part sends a note.move
	// with no notes, in one history.transaction with the first's, so both arrive and one undo brings both back.
	Fixture f;
	const uint64_t other = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherPart =
		f.app.call("midiPart.add", {{"track", other}, {"position", 2 * g_bar}, {"length", 4 * g_bar}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	// The track's second part, in the third bar, with a controller event half a beat in.
	const uint64_t secondPart =
		f.app.call("midiPart.add", {{"track", f.track}, {"position", 2 * g_bar}, {"length", g_bar}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t controller =
		f.app
			.call("controller.add",
				{{"part", secondPart}, {"controllers", {{{"position", g_quarter / 2}, {"number", 1}, {"value", 0.5}}}}})
			.at("controllers")
			.at(0)
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("midiParts").size() == 3; }));
	f.app.call("editor.inPlace", {{"tracks", {f.track, other}}, {"open", true}});
	const std::string lane = ".in-place-editor[track=\"" + std::to_string(other) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(lane + " .key-editor-grid").empty(); }));
	f.settle(2);
	f.app.call("editor.set",
		{{"editor", "inPlace:" + std::to_string(f.track)}, {"selection", {{{"part", f.part}, {"note", f.notes[0]}}}},
			{"controllerSelection", {{{"part", secondPart}, {"controller", controller}}}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.elements(f.note(f.notes[0]) + ".selected").size() == 1 &&
				f.view().at("controllerSelection").size() == 1;
		}));
	const auto partOf = [&](uint64_t part)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				return each;
		return Json::object();
	};
	const auto steps = f.app.call("history.get").at("steps").size();

	// The note dragged a bar later into the other editor: it lands at the other part's start, and the controller
	// event, a bar and half a beat after the other part's start then, with its id.
	const Json grid = f.box(lane + " .key-editor-grid");
	const double y = grid.at("y").get<double>() + ((127.5 - 64) / 128.0 * grid.at("height").get<double>());
	f.app.ui().drag(std::nullopt, f.at(g_bar + (g_quarter / 2), 60),
		ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(f.timelineX((2 * g_bar) + (g_quarter / 2)))),
				static_cast<int>(std::lround(y))}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return partOf(otherPart).at("controllers").size() == 1; }));
	const Json moved = partOf(otherPart).at("controllers").at(0);
	CHECK(moved.at("id") == controller);
	CHECK(moved.at("position") == g_bar + (g_quarter / 2));
	CHECK(partOf(secondPart).at("controllers").empty());
	REQUIRE(partOf(otherPart).at("notes").size() == 1);
	CHECK(partOf(otherPart).at("notes").at(0).at("id") == f.notes[0]);
	CHECK(partOf(otherPart).at("notes").at(0).at("position") == 0);
	CHECK(partOf(f.part).at("notes").size() == 1);
	const Json history = f.app.call("history.get");
	CHECK(history.at("steps").size() == steps + 1);
	CHECK(history.at("steps").back().at("action") == "Move notes"); // as one part's lone note.move (#2014)

	// One undo brings the note and the controller event back to their parts.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return partOf(secondPart).at("controllers").size() == 1; }));
	CHECK(partOf(secondPart).at("controllers").at(0).at("position") == g_quarter / 2);
	CHECK(partOf(f.part).at("notes").size() == 2);
	CHECK(partOf(otherPart).at("controllers").empty());
	CHECK(partOf(otherPart).at("notes").empty());
}

TEST_CASE("a key held in an in-place editor that closes ends its pitch", "[ui]")
{
	// A key of the keyboard plays its pitch until the mouse is released (p. 1204); the in-place editor closing ends it
	// with the editor.
	Fixture f;
	const uint64_t strings = f.app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	f.app.call("midiPart.add", {{"track", strings}, {"position", g_bar}, {"length", g_bar}, {"name", "Strings"}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("midiParts").size() == 2; }));
	// The instrument noteProbe, so that the notes the keyboard sends are heard.
	test::NoteProbe sound(f.app, strings);

	f.app.appUi().trackList()->select({strings});
	f.app.call("editor.inPlace", {{"tracks", {strings}}, {"open", true}});
	const std::string lane = ".in-place-editor[track=\"" + std::to_string(strings) + "\"]";
	// The keyboard sits in the track's row of the track list, beside the editor (reference manual p. 1259).
	const std::string keys = ".track-list listitem[value=\"" + std::to_string(strings) + "\"] .key-editor-keys";
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(keys).size() == 1 && f.elements(lane + " .key-editor-keys").empty(); }));
	// The lane in view, and C3 in its rows.
	const std::vector<uint64_t>& lanes = f.display.laneTracks();
	const auto found = std::find(lanes.begin(), lanes.end(), strings);
	REQUIRE(found != lanes.end());
	f.display.scrollVertically(f.display.laneTops().at(static_cast<size_t>(found - lanes.begin())));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().inPlaceEditors()->keyEditor(strings)->scrollToPitch(60); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json keyboard = f.box(keys);
	const Json grid = f.box(lane + " .key-editor-grid");
	const double y = grid.at("y").get<double>() + ((127.5 - 60) / 128.0 * grid.at("height").get<double>());
	// The key is in view: inside the lane's box and the window, wherever the lower zone and the window's size leave it.
	const Json shown = f.box(lane);
	const Json area = f.box(".event-area");
	REQUIRE(y >= shown.at("y").get<double>());
	REQUIRE(y <= shown.at("y").get<double>() + shown.at("height").get<double>());
	REQUIRE(y >= area.at("y").get<double>());
	REQUIRE(y <= area.at("y").get<double>() + area.at("height").get<double>());
	f.app.ui().press(std::nullopt,
		{"", 0, ui::Point{keyboard.at("x").get<int>() + 2, static_cast<int>(std::lround(y))}}, ui::MouseButton::Left,
		{});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 60, 100}}));

	f.app.call("editor.inPlace", {{"tracks", {strings}}, {"open", false}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(lane).empty(); }));
	// The keyboard left the track's row with the editor.
	REQUIRE(f.app.waitUntil([&] { return f.elements(keys).empty(); }));
	CHECK(sound.plays({{0x90, 60, 100}, {0x80, 60, 0}}));
}

TEST_CASE("only a track's own lane grows for its in-place editor, which a folded folder hides", "[ui]")
{
	Fixture f;
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	// With its lanes shown (#99), they keep the track's own height.
	f.display.showLanes(f.track, true);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<uint64_t>& lanes = f.display.laneTracks();
			return std::count(lanes.begin(), lanes.end(), f.track) > 1;
		}));
	const std::vector<double>& tops = f.display.laneTops();
	const double zoom = f.display.view().trackZoom;
	for (size_t i = 0; i < f.display.laneTracks().size(); ++i)
		if (f.display.laneTracks()[i] == f.track)
		{
			INFO(i);
			const double height = f.display.laneTakes()[i] < 0 ? ui::g_inPlaceHeight : ui::g_trackHeight;
			CHECK(std::abs(tops[i + 1] - tops[i] - (height * zoom)) < 0.01);
		}
	f.display.showLanes(f.track, false);

	// In a folder: folded, the editor hides with the track's lane; unfolded, it is over the lane again.
	const uint64_t folder = f.app.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	f.app.call("track.move", {{"track", f.track}, {"parent", folder}, {"index", 0}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<uint64_t>& lanes = f.display.laneTracks();
			return std::find(lanes.begin(), lanes.end(), folder) != lanes.end() && lanes.size() == 3;
		}));
	f.app.appUi().trackList()->setFolded(folder, true);
	REQUIRE(f.app.waitUntil([&] { return f.has(f.editor(), "hidden"); }));
	CHECK(!f.elements(f.editor()).at(0).at("visible").get<bool>());
	f.app.appUi().trackList()->setFolded(folder, false);
	REQUIRE(f.app.waitUntil([&] { return !f.has(f.editor(), "hidden"); }));
	f.settle(2);
}

TEST_CASE("a time-linear track's in-place editor has its notes at their times on the timeline", "[ui]")
{
	Fixture f;
	f.app.call("track.set", {{"track", f.track}, {"timeBase", "linear"}});
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.settle(2);
	f.display.zoomIn();
	f.settle(2);
}

TEST_CASE("the track list's Edit In-Place opens and closes the in-place editor, whose triangle in the row shows its "
		  "toolbar",
	"[ui]")
{
	Fixture f;
	// Edit In-Place among the MIDI track's controls (reference manual pp. 194, 1261); audio tracks have none.
	Json controls = f.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["midi"].push_back("editInPlace");
	controls["audio"].push_back("editInPlace");
	f.app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const auto row = [](uint64_t track) { return ".track-list listitem[value=\"" + std::to_string(track) + "\"]"; };
	const std::string button = row(f.track) + " button[control=editInPlace]";
	const std::string triangle = f.triangle();
	REQUIRE(f.app.waitUntil([&] { return f.elements(button).size() == 1; }));
	CHECK(f.elements(row(f.audio) + " [control=editInPlace]").empty());
	CHECK_FALSE(f.elements(triangle).at(0).at("visible").get<bool>());

	// A click opens the editor: the button is checked, and the triangle shows at the upper right of the row.
	f.click(button);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(button, "checked"); }));
	CHECK(f.has(row(f.track), "in-place"));
	CHECK(f.app.appUi().trackList()->selection() == std::vector<uint64_t>{f.track});
	REQUIRE(f.app.waitUntil([&] { return f.elements(triangle).at(0).at("visible").get<bool>(); }));
	const Json shown = f.box(triangle);
	const Json rowBox = f.box(row(f.track));
	CHECK(std::abs(shown.at("y").get<double>() - rowBox.at("y").get<double>()) <= 1);
	// At the upper right of the row's name and controls, left of the keyboard the row hosts at its right edge.
	CHECK(std::abs(shown.at("x").get<double>() + shown.at("width").get<double>() - rowBox.at("x").get<double>() -
			  rowBox.at("width").get<double>() + 48.0) <= 1);
	CHECK(f.elements(f.editor() + " .in-place-toolbar-toggle").empty()); // not over the editor

	// The triangle shows the toolbar and the info line, and hides them again.
	CHECK_FALSE(f.elements(f.editor() + " .key-editor-toolbar").at(0).at("visible").get<bool>());
	f.click(triangle);
	REQUIRE(f.app.waitUntil([&] { return f.has(f.editor(), "toolbar-shown"); }));
	CHECK(f.has(triangle, "checked"));
	CHECK(f.display.inPlaceToolbarShown(f.track));
	f.click(triangle);
	REQUIRE(f.app.waitUntil([&] { return !f.has(f.editor(), "toolbar-shown"); }));
	CHECK_FALSE(f.has(triangle, "checked"));

	// Shown when the editor closes, the toolbar is hidden when it opens again; another click closes it.
	f.click(triangle);
	REQUIRE(f.app.waitUntil([&] { return f.has(f.editor(), "toolbar-shown"); }));
	f.click(button);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor()).empty(); }));
	CHECK_FALSE(f.view().at("open").get<bool>());
	REQUIRE(f.app.waitUntil([&] { return !f.has(button, "checked"); }));
	CHECK_FALSE(f.has(row(f.track), "in-place"));
	CHECK_FALSE(f.display.inPlaceToolbarShown(f.track));
	f.click(button);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	CHECK_FALSE(f.has(f.editor(), "toolbar-shown"));

	// A press on the triangle dragged down past the audio track's middle doesn't move the track in the list.
	REQUIRE(f.app.waitUntil([&] { return f.elements(triangle).at(0).at("visible").get<bool>(); }));
	const auto order = [&f]
	{
		std::vector<uint64_t> ids;
		const Json project = f.app.call("project.get");
		for (const Json& track : project.at("tracks"))
			ids.push_back(track.at("id").get<uint64_t>());
		return ids;
	};
	const std::vector<uint64_t> before = order();
	const Json from = f.box(triangle);
	const Json below = f.box(row(f.audio));
	const int x = static_cast<int>(from.at("x").get<double>() + (from.at("width").get<double>() / 2));
	const int y = static_cast<int>(from.at("y").get<double>() + (from.at("height").get<double>() / 2));
	const int lower = static_cast<int>(below.at("y").get<double>() + below.at("height").get<double>() - 2);
	f.app.ui().drag(std::nullopt, {"", 0, ui::Point{x, y}}, {"", 0, ui::Point{x, lower}});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(order() == before);
}

TEST_CASE("an in-place editor's notes stay under the ruler across a tempo change in the view", "[ui]")
{
	Fixture f;
	// From the middle of the first note on, a quarter of the tempo: a time axis linear in ticks puts the notes off.
	f.app.call("track.add", {{"type", "tempo"}});
	f.app.call("project.set", {{"tempoTrackActive", true}});
	f.app.call("tempo.add", {{"position", g_bar + (g_quarter / 2)}, {"bpm", 30.0}, {"ramp", false}});
	REQUIRE(f.app.waitUntil([&] { return f.display.time().tempo.points().size() == 2; }));
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.settle(2);
	f.display.zoomIn();
	f.settle(2);
	// From the part's start: up to its third beat, 5.25 seconds, in a window 1024 pixels wide too, as on CI.
	f.display.scrollTo(2.0);
	f.settle(2);
	// The part's box and the velocity lane's bars lie on the tempo map too.
	const Json partBox = f.box(f.editor() + " .editor-part[part=\"" + std::to_string(f.part) + "\"]");
	CHECK(std::abs(partBox.at("x").get<double>() + partBox.at("width").get<double>() - f.timelineX(2 * g_bar)) <= 1.5);
	const Json bar = f.box(f.editor() + " .controller-bar[note=\"" + std::to_string(f.notes[1]) + "\"]");
	CHECK(std::abs(bar.at("x").get<double>() - f.timelineX(g_bar + g_quarter)) <= 1.5);
	// So do the grid's lines (#2895), here the beats', on an axis in seconds; the ruler and the project cursor are the
	// project window's.
	auto* beats = dynamic_cast<ui::EventLanes*>(
		f.app.main().context().GetRootElement()->QuerySelector(f.editor() + " .key-editor-grid .grid-beats"));
	REQUIRE(beats != nullptr);
	const auto lineAt = [&](int64_t ticks)
	{
		const Json grid = f.box(f.editor() + " .key-editor-grid");
		const double from = std::stod(beats->GetAttribute<Rml::String>("start", ""));
		const double to = std::stod(beats->GetAttribute<Rml::String>("end", ""));
		const std::vector<ui::TimeSpan>& lines = beats->lanes().at(0).events;
		return std::any_of(lines.begin(), lines.end(),
			[&](const ui::TimeSpan& line)
			{
				const double x =
					grid.at("x").get<double>() + ((line.start - from) / (to - from) * grid.at("width").get<double>());
				return std::abs(x - f.timelineX(ticks)) <= 1.5;
			});
	};
	CHECK(lineAt(g_bar + g_quarter));
	CHECK(lineAt(g_bar + (2 * g_quarter)));
	CHECK_FALSE(lineAt(g_bar + (3 * g_quarter / 2)));
	CHECK(f.elements(f.editor() + " .key-editor-ruler").empty());
	CHECK(f.elements(f.editor() + " .project-cursor").empty());
	// A click lands where the ruler has its time: on the second note, after the tempo change.
	f.scroll(64);
	f.click(f.at(g_bar + g_quarter + (g_quarter / 2), 64));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 1; }));
	CHECK(f.view().at("selection").at(0).at("note") == f.notes[1]);
}

TEST_CASE("with Acoustic Feedback an in-place editor plays the notes it moves and draws", "[ui]")
{
	// Acoustic Feedback in the toolbar (reference manual p. 1259): a note sounds while it is moved, at the pitch
	// it is dragged to, and a note being drawn sounds, until the mouse is released.
	Fixture f;
	const uint64_t strings = f.app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part =
		f.app.call("midiPart.add", {{"track", strings}, {"position", g_bar}, {"length", g_bar}, {"name", "Strings"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	f.app.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("midiParts").size() == 2; }));
	test::NoteProbe sound(f.app, strings);
	f.track = strings; // the fixture's selectors for this track's editor
	f.app.call("editor.inPlace", {{"tracks", {strings}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 1; }));
	const std::vector<uint64_t>& lanes = f.display.laneTracks();
	const auto found = std::find(lanes.begin(), lanes.end(), strings);
	REQUIRE(found != lanes.end());
	f.display.scrollVertically(f.display.laneTops().at(static_cast<size_t>(found - lanes.begin())));
	f.scroll(61);

	// The toolbar's button turns it on.
	// The toolbar wraps to three rows in Linux CI's 1024 pixels wide window: a taller lane keeps rows for the notes.
	f.display.setTrackHeight(f.track, 300);
	f.click(f.triangle());
	f.click(f.editor() + " .key-input[setting=acousticFeedback]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("acousticFeedback") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(f.editor() + " .key-input[setting=acousticFeedback]", "checked"); }));
	f.scroll(61); // the toolbar took room from the rows

	// A press on the note plays it, a drag a row up plays the pitch there instead, the release ends it.
	f.app.ui().press(std::nullopt, f.at(g_bar + (g_quarter / 2), 60), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 60, 100}}));
	f.app.ui().move(std::nullopt, f.at(g_bar + (g_quarter / 2), 61));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 60, 100}, {0x80, 60, 0}, {0x90, 61, 100}}));
	f.app.ui().release(std::nullopt, f.at(g_bar + (g_quarter / 2), 61), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 60, 100}, {0x80, 60, 0}, {0x90, 61, 100}, {0x80, 61, 0}}));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 1; }));

	// The draw tool's new note sounds while it is drawn.
	sound.clear();
	f.click(f.editor() + " .key-tool[key-tool=draw]");
	f.scroll(62);
	f.app.ui().press(std::nullopt, f.at(g_bar + (2 * g_quarter) + (g_sixteenth / 2), 62), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 62, 100}}));
	f.app.ui().release(std::nullopt, f.at(g_bar + (2 * g_quarter) + (g_sixteenth / 2), 62), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 62, 100}, {0x80, 62, 0}}));

	// Off, a press on a note plays nothing.
	f.app.call("editor.set", {{"editor", "inPlace:" + std::to_string(strings)}, {"acousticFeedback", false}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(f.editor() + " .key-input[setting=acousticFeedback]", "checked"); }));
	f.click(f.editor() + " .key-tool[key-tool=objectSelection]");
	f.scroll(61);
	sound.clear();
	f.app.ui().drag(std::nullopt, f.at(g_bar + (g_quarter / 2), 61), f.at(g_bar + (g_quarter / 2), 63));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json notes = f.app.call("project.get").at("midiParts").at(1).at("notes");
			return std::any_of(notes.begin(), notes.end(), [](const Json& note) { return note.at("pitch") == 63; });
		}));
	CHECK(sound.plays({}));
}

TEST_CASE("quantizing in an in-place editor quantizes its notes, not the project window's selected parts", "[ui]")
{
	Fixture f;
	// Two notes off the sixteenths' grid.
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", (2 * g_quarter) + 7}, {"length", g_sixteenth}, {"pitch", 67}, {"velocity", 0.5}},
					{{"position", (3 * g_quarter) + 7}, {"length", g_sixteenth}, {"pitch", 69}, {"velocity", 0.5}}}}});
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	f.app.call("quantize.set", {{"preset", "1/16"}});
	f.waitForNotes(4);
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 4; }));
	f.display.select({f.part});
	f.scroll(67);
	f.click(f.note(first));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 1; }));
	// Q takes the selection from the in-place editors' copy of the view, which follows the engine's by an event.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json* shown = f.app.appUi().inPlaceEditors()->view(f.track);
			return shown != nullptr && shown->value("selection", Json::array()).size() == 1;
		}));
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});

	// Q, with the focus in the in-place editor: its selected note, not the selected part's notes.
	f.app.ui().key(std::nullopt, "Q");
	const auto position = [&](int pitch)
	{
		const Json project = f.app.call("project.get");
		for (const Json& note : project.at("midiParts").at(0).at("notes"))
			if (note.at("pitch") == pitch)
				return note.at("position").get<int64_t>();
		return int64_t{-1};
	};
	REQUIRE(f.app.waitUntil([&] { return position(67) == 2 * g_quarter; }));
	CHECK(position(69) == (3 * g_quarter) + 7);
}

TEST_CASE("Edit > Delete with an in-place editor focused deletes its selected notes, not the selected part", "[ui]")
{
	// #3004.
	Fixture f;
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.settle(2);
	f.display.select({f.part});
	f.scroll(62);
	f.click(f.note(f.notes[1]));
	REQUIRE(f.app.waitUntil([&] { return f.has(f.note(f.notes[1]), "selected"); }));
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});

	const std::string item = "#edit-menu menuitem[command=\"edit.delete\"]";
	const auto disabled = [&] { return f.elements(item).at(0).at("attributes").contains("disabled"); };
	REQUIRE(f.app.waitUntil([&] { return !disabled(); }));
	f.click("#menu-bar button[menu=edit-menu]");
	f.click(item);
	const auto left = [&] { return f.app.call("project.get").at("midiParts").at(0).at("notes"); };
	REQUIRE(f.app.waitUntil([&] { return left().size() == 1; }));
	CHECK(left().at(0).at("id") == f.notes[0]);
	CHECK(f.app.call("project.get").at("midiParts").size() == 1);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});

	// With nothing selected there, it has nothing to delete, whatever the project window has selected. The menu bar
	// took the keyboard focus, which a click on the empty grid brings back.
	f.click(f.at(g_bar + (2 * g_quarter) + (g_sixteenth / 2), 62));
	CHECK(f.app.waitUntil(disabled));
}

TEST_CASE("Open In-Place Editor and Edit In-Place wait for a MIDI or instrument track to be selected", "[ui]")
{
	Fixture f;
	for (const char* command : {"editor.openInPlace", "editor.editInPlace"})
	{
		INFO(command);
		f.app.appUi().trackList()->select({});
		CHECK(!f.app.keys().canRun(command, f.app.main(), nullptr));
		f.app.appUi().trackList()->select({f.audio});
		CHECK(!f.app.keys().canRun(command, f.app.main(), nullptr));
		f.app.appUi().trackList()->select({f.audio, f.track});
		CHECK(f.app.keys().canRun(command, f.app.main(), nullptr));
	}
}

TEST_CASE("the fade lines of the events below a track with an in-place editor and its lanes shown are on them", "[ui]")
{
	Fixture f;
	// A faded audio event on the audio track below.
	const Json media =
		f.app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = f.app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const uint64_t event =
		f.app.call("audioEvent.add", {{"track", f.audio}, {"clip", clip}, {"position", 0}, {"length", 48000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	f.app.call("audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 2400}, {"shape", "linear"}}}});
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.display.showLanes(f.track, true);
	const auto* fades = dynamic_cast<const ui::FadeLines*>(f.display.eventArea().QuerySelector("fade-lines"));
	REQUIRE(fades != nullptr);
	// The fades canvas's lanes are as high as the event display's, so the fade is drawn on its event.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<uint64_t>& lanes = f.display.laneTracks();
			const std::vector<double>& tops = f.display.laneTops();
			const std::vector<ui::FadeLines::Lane>& shown = fades->lanes();
			if (std::count(lanes.begin(), lanes.end(), f.track) < 2 || shown.size() != lanes.size() ||
				tops.size() != lanes.size() + 1)
				return false;
			std::vector<double> heights(tops.size());
			std::adjacent_difference(tops.begin(), tops.end(), heights.begin()); // from the second on
			if (!std::equal(shown.begin(), shown.end(), heights.begin() + 1,
					[](const ui::FadeLines::Lane& lane, double height)
					{ return std::abs(lane.height - height) <= 0.01; }))
				return false;
			const auto audio = std::find(lanes.begin(), lanes.end(), f.audio) - lanes.begin();
			return shown[static_cast<size_t>(audio)].fades.size() == 1;
		}));
}

TEST_CASE("a newly opened in-place editor scrolls to its notes", "[ui]")
{
	Fixture f;
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	// Without scrollToPitch: its notes are inside the note display's visible box.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json bodies = f.elements(f.editor() + " .key-editor-body");
			if (bodies.empty())
				return false;
			const Json body = bodies.at(0).at("box");
			const double top = body.at("y").get<double>();
			const double bottom = top + body.at("height").get<double>();
			return std::all_of(f.notes.begin(), f.notes.end(),
				[&](uint64_t id)
				{
					const Json found = f.elements(f.note(id));
					if (found.empty())
						return false;
					const double y = found.at(0).at("box").at("y").get<double>();
					return y >= top && y + found.at(0).at("box").at("height").get<double>() <= bottom;
				});
		}));
}

TEST_CASE(
	"the draw tool draws on a line of the expression editor in an in-place editor, the project window aside", "[ui]")
{
	// The expression editor's lines lie under the mouse where a point was drawn; a press there is the area's, and the
	// event display leaves its selection alone (#1512).
	Fixture f;
	const uint64_t other = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherPart =
		f.app.call("midiPart.add", {{"track", other}, {"position", 2 * g_bar}, {"length", g_bar}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("midiParts").size() == 2; }));
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 2; }));
	f.display.zoomIn(); // once: after a second step the note lies outside the 1024 pixels wide window of Linux CI
	f.settle(2);
	f.display.select({otherPart});
	// The toolbar wraps to three rows in Linux CI's 1024 pixels wide window: a taller lane keeps rows for the notes.
	f.display.setTrackHeight(f.track, 300);
	f.click(f.triangle());
	f.settle(2);
	f.scroll(60);
	f.app.call("editor.set", {{"editor", "inPlace:" + std::to_string(f.track)}, {"expressionDoubleClick", true}});
	REQUIRE(
		f.app.waitUntil([&] { return f.has(f.editor() + " .key-input[setting=expressionDoubleClick]", "checked"); }));
	const std::string editor = f.editor() + " .key-expression-editor";
	f.click(ui::Target{f.note(f.notes[0]), 0, std::nullopt}, 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(editor, "off"); }));
	f.click(f.editor() + " .key-tool[key-tool=draw]");
	REQUIRE(f.has(f.editor() + " .key-tool[key-tool=draw]", "checked"));

	const auto points = [&f]
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			for (const Json& note : part.at("notes"))
				if (note.at("id") == f.notes[0])
					return note.value("expressions", Json::array());
		return Json::array();
	};
	const std::string area = f.editor() + " .key-expression-area";
	const Json box = f.box(area);
	REQUIRE(box.at("width").get<double>() >= 40);
	const int y = static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2)));
	const int x = static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 4)));
	f.click(ui::Target{"", 0, ui::Point{x, y}});
	REQUIRE(f.app.waitUntil([&] { return points().size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(area + " .key-expression-step").size() == 1; }));
	// After the frame a line that took mouse events would be the next press's target; the lines take none.
	f.app.shell().step(std::chrono::milliseconds(0));
	// A press and release a few pixels to the right, on the line drawn from the point.
	f.click(ui::Target{"", 0, ui::Point{x + 6, y}});
	REQUIRE(f.app.waitUntil([&] { return points().size() == 2; }));
	CHECK(f.display.selection() == std::vector<uint64_t>{otherPart});
	CHECK(!f.has(editor, "off"));
}

TEST_CASE("the expression editor of an in-place editor knows the project read it shows: an erase over nothing in two "
		  "parts leaves the project unmodified",
	"[ui]")
{
	// #1831: the in-place editor hands its key editor the event display's read. Without it every gesture after the
	// first edit would count as made before that edit's read arrived and go to each note it reached, so that one
	// over notes of two parts that changes nothing would go as a history.transaction, which counts as a change.
	Fixture f;
	const uint64_t second =
		f.app.call("midiPart.add", {{"track", f.track}, {"position", 2 * g_bar}, {"length", g_bar}, {"name", "More"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t other =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 62}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.waitForNotes(3);
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note").size() == 3; }));
	f.scroll(61);
	const std::string name = "inPlace:" + std::to_string(f.track);
	f.app.call("editor.set",
		{{"editor", name}, {"expressionDoubleClick", true},
			{"selection",
				Json::array({{{"part", f.part}, {"note", f.notes[0]}}, {{"part", second}, {"note", other}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor() + " .key-note.selected").size() == 2; }));
	REQUIRE(
		f.app.waitUntil([&] { return f.has(f.editor() + " .key-input[setting=expressionDoubleClick]", "checked"); }));
	const std::string editor = f.editor() + " .key-expression-editor";
	f.click(ui::Target{f.note(f.notes[0]), 0, std::nullopt}, 2);
	REQUIRE(f.app.waitUntil([&] { return !f.has(editor, "off"); }));
	const std::string area = f.editor() + " .key-expression-area";
	// The editor spans both notes, from the first one's start to the other one's end: five quarters.
	const Json box = f.box(area);
	const double width = box.at("width").get<double>();
	REQUIRE(width >= 100);
	const auto at = [&](double share)
	{
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (share * width))),
				static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2)))}};
	};
	const auto points = [&f]
	{
		size_t count = 0;
		const Json project = f.app.call("project.get"); // kept: a range-for keeps no temporary it reaches into
		for (const Json& part : project.at("midiParts"))
			for (const Json& note : part.at("notes"))
				count += note.value("expressions", Json::array()).size();
		return count;
	};

	// A point drawn on the first note, in the first tenth of the span; the editor shows it once its read arrives.
	ui::KeyEditor& keys = *f.app.appUi().inPlaceEditors()->keyEditor(f.track);
	keys.setTool(ui::KeyTool::Draw);
	f.click(at(0.1));
	REQUIRE(f.app.waitUntil([&] { return points() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(area + " .key-expression-step").size() == 1; }));
	f.app.shell().step(std::chrono::milliseconds(0));

	// The erase tool dragged over both notes where neither has a point sends nothing.
	keys.setTool(ui::KeyTool::Erase);
	const Json revision = f.app.call("project.revision");
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.app.ui().drag(std::nullopt, at(0.15), at(0.95));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.call("engine.version");
	CHECK(f.app.call("project.revision") == revision);
	CHECK(f.app.call("history.get").at("steps").size() == steps);
	CHECK(points() == 1);
}

TEST_CASE("an in-place editor joins a dense note's expression steps by its pixels, after its layout and as the "
		  "project window zooms",
	"[ui]")
{
	// A recorded MPE note has a point every few milliseconds (#1671). The in-place editor's first show comes before its
	// layout, and the project window's zoom changes a pixel's ticks: the lines are built again for each, but once the
	// window's update has laid them out only for a quarter more or fewer ticks (#1716), not on every frame of a scroll
	// across a tempo change. The app's update task fits the in-place editors' lines for that (#1778, #1782).
	Fixture f;
	constexpr int count = 2000;
	Json points = Json::array();
	for (int i = 0; i < count; ++i)
		points.push_back(
			{{"type", "tuning"}, {"position", g_quarter * i / count}, {"value", i % 2 == 0 ? 10.0 : -10.0}});
	f.app.call("note.set", {{"part", f.part}, {"notes", Json::array({{{"id", f.notes[0]}, {"expressions", points}}})}});
	f.app.call("editor.set", {{"editor", "inPlace:" + std::to_string(f.track)}, {"showExpression", true}});
	f.app.keys().run("editor.openInPlace", Json::object(), f.app.main(), nullptr);
	f.settle(2);
	const std::string steps = f.note(f.notes[0]) + " .key-expression-step";
	const auto noteWidth = [&f] { return f.box(f.note(f.notes[0])).at("width").get<double>(); };
	// As many lines as the note has pixels, once they show: a line joined for fewer pixels spans several. The note's
	// points and the view come with the engine's events, which may follow the notes' placement.
	const auto linesFit = [&]
	{
		double width = 0.0;
		double shown = 0.0;
		const bool fit = f.app.waitUntil(
			[&]
			{
				width = noteWidth();
				shown = static_cast<double>(f.elements(steps).size());
				return shown <= width + 2 && shown >= width * 0.8;
			});
		INFO("width " << width << ", lines " << shown);
		CHECK(fit);
		CHECK(width < count / 4.0);
		return width;
	};
	const double before = linesFit();

	// A tenth more ticks per pixel, once the window has laid the lines out: they stay as they were built.
	const size_t lines = f.elements(steps).size();
	const ui::Window* window = &f.app.main();
	const uint64_t frames = window->frames();
	const double start = f.display.view().start;
	f.display.zoomTo(start, start + (f.display.visibleLength() * 1.1));
	REQUIRE(f.app.waitUntil([&] { return window->frames() > frames && noteWidth() < before * 0.93; }));
	REQUIRE(noteWidth() > before * 0.88);
	CHECK(f.elements(steps).size() == lines);

	// Zoomed in a step, a pixel has half the ticks or fewer: built again.
	f.display.zoomIn();
	f.settle(2);
	CHECK(linesFit() > before * 1.5);
}

TEST_CASE("an in-place editor's toolbar has Indicate Transpositions", "[ui]")
{
	// Indicate Transpositions in the in-place editor's toolbar (#1766, reference manual p. 1260): the part follows a
	// project root key of D from its own C, so its notes show 2 rows up.
	Fixture f;
	f.app.call("project.set", {{"rootKey", "D"}});
	f.app.call("midiPart.set", {{"part", f.part}, {"rootKey", "C"}});
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	f.settle(2);
	f.click(f.triangle());
	f.click(f.editor() + " .key-input[setting=indicateTranspositions]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("indicateTranspositions") == true; }));
	f.scroll(63);
	const auto on = [&f](uint64_t id, int64_t ticks, int pitch)
	{
		const Json found = f.elements(f.note(id));
		if (found.empty())
			return false;
		const auto y = static_cast<double>(f.at(ticks, pitch).point.value_or(ui::Point{}).y);
		const Json shown = found.at(0).at("box");
		return shown.at("y").get<double>() <= y && y <= shown.at("y").get<double>() + shown.at("height").get<double>();
	};
	CHECK(
		f.app.waitUntil([&] { return on(f.notes[0], g_bar + 10, 62) && on(f.notes[1], g_bar + g_quarter + 10, 66); }));
}

TEST_CASE("the in-place editor's toolbar and info line have setup panes", "[ui]")
{
	// Their context menus show, hide and order their sections (#1766, reference manual pp. 1259, 1575), for every
	// in-place editor of the window: a set of their own, not the key editor's.
	Fixture f;
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	f.click(f.triangle());
	const std::string suffix = "-inPlace-" + std::to_string(f.track);
	const ui::Docking& docking = f.app.appUi().docking();
	REQUIRE(f.app.waitUntil([&] { return !docking.sections("project", "inPlaceToolbar").empty(); }));
	CHECK(docking.sections("project", "inPlaceToolbar") ==
		std::vector<std::string>{"parts", "tools", "transpose", "stepInput", "autoSelect", "acousticFeedback",
			"lengthQuantize", "insertVelocity", "eventColors", "expression", "transpositions"});
	CHECK(docking.sections("project", "inPlaceInfoLine") ==
		std::vector<std::string>{"start", "end", "length", "pitch", "articulations", "lyric", "velocity",
			"releaseVelocity", "channel", "voice", "controllerType", "controllerStart", "controllerValue",
			"controllerChannel", "curveType"});

	// The toolbar's pane hides Event Colors.
	f.app.ui().click(std::nullopt, ui::Target{f.editor() + " .key-tool[key-tool=erase]", 0, std::nullopt},
		ui::MouseButton::Right, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.has("#key-toolbar-setup" + suffix, "open"); }));
	CHECK(f.elements("#key-toolbar-setup" + suffix + " [setup-section]").size() == 11);
	f.click("#key-toolbar-setup" + suffix + " [setup-section=eventColors]");
	const auto colorsHidden = [&] { return f.has(f.editor() + " [section=eventColors]", "hidden"); };
	REQUIRE(f.app.waitUntil(colorsHidden));
	CHECK_FALSE(f.elements(f.editor() + " #key-event-colors").at(0).at("visible").get<bool>());

	// The info line's pane hides the velocity.
	f.app.ui().click(std::nullopt, ui::Target{f.editor() + " .key-editor-info .info-empty", 0, std::nullopt},
		ui::MouseButton::Right, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.has("#key-info-setup" + suffix, "open"); }));
	f.click("#key-info-setup" + suffix + " [setup-section=velocity]");
	REQUIRE(f.app.waitUntil([&] { return f.has(f.editor() + " .info-field[section=velocity]", "hidden"); }));

	// An editor that opens again has them hidden still.
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", false}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(f.editor()).empty(); }));
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(f.editor() + " [section=eventColors]").empty(); }));
	CHECK(f.app.waitUntil(colorsHidden));
	CHECK(f.has(f.editor() + " .info-field[section=velocity]", "hidden"));
}

TEST_CASE("the in-place editor's lane values in the track's row follow the playback position", "[ui]")
{
	Fixture f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 1.0}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.0}}}}});
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(f.editor()).empty(); }));
	f.app.call("editor.set",
		{{"editor", "inPlace:" + std::to_string(f.track)}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	const auto value = [&f]
	{
		const Json found = f.elements(f.laneHeaders() + R"( .controller-lane-header[lane="0"] .controller-lane-value)");
		return found.empty() ? std::string("none") : found.at(0).value("text", std::string());
	};
	f.app.call("transport.locate", {{"position", 4 * 24000}}); // the part's start, a bar at 120 BPM and 48000 Hz
	REQUIRE(f.app.waitUntil([&] { return value() == "127"; }));
	// Playing past the second event on the dummy device, offline: no transport.changed comes as the position moves.
	f.app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}});
	f.app.call("transport.play");
	f.app.call("audio.render", {{"frames", 30000}}); // a quarter is 24000 frames
	REQUIRE(f.app.waitUntil([&] { return value() == "0"; }));
	f.app.call("transport.stop");
}

TEST_CASE("the in-place editor's part controls and their menus have no untranslated text in pseudo mode", "[ui]")
{
	Fixture f(true);
	f.app.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(f.editor() + " .in-place-active-part").empty(); }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("menu[id^=\"in-place-editing-mode-menu\"]").empty(); }));
	// Hidden elements still have their text and tooltips audited.
	const auto reveal = [](Json& node, auto&& self) -> void
	{
		if (!node.is_object())
			return;
		if (node.contains("visible"))
			node["visible"] = true;
		if (const auto children = node.find("children"); children != node.end())
			for (Json& child : *children)
				self(child, self);
	};
	const auto audit = [&](const std::string& selector)
	{
		const Json found = f.app.ui().dom(std::nullopt, selector, 16).at("elements");
		REQUIRE(found.size() == 1);
		Json shown = found.at(0);
		reveal(shown, reveal);
		INFO(selector << ": " << shown.dump());
		CHECK(test::translatedTree(shown));
	};
	audit(f.editor() + " .toolbar-section[section=\"parts\"]");
	audit("menu[id^=\"in-place-editing-mode-menu\"]");
	audit("menu[id^=\"in-place-active-part-menu\"]");
	// The parts' names stay as the user wrote them, so the menu shows them untranslated on purpose.
	CHECK(!f.elements("menu[id^=\"in-place-active-part-menu\"] menuitem[data-i18n-user]").empty());
}
