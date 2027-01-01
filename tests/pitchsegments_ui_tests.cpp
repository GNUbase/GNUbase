// SPDX-License-Identifier: GPL-3.0-or-later
// The sample editor's Pitch section and its gestures (#183, docs/features/pitch-editing.md), driven with ui::Automation
// as MCP's UI tools drive them. tests/pitchsegments_tests.cpp checks the engine's side.
#include "testutils/singing.h"
#include "ui/canvas.h"
#include "ui/rmlui.h"
#include "ui/sampleeditor.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using Catch::Approx;
using namespace gnubase;
using engine::Json;

namespace
{
	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// A point in an element's box, a fraction of its width from its left edge and of its height above its bottom.
	ui::Point inBox(const Json& box, double across, double up)
	{
		return {static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() * across))),
			static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() * (1.0 - up))))};
	}

	// A point in the middle of an element's bottom edge.
	ui::Point bottomOf(const Json& box)
	{
		return {static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0))),
			static_cast<int>(std::lround(box.at("y").get<double>() + box.at("height").get<double>() - 1.0))};
	}

	// An event of a sung line, a sharp C and a G, or of the audio given, open in the sample editor.
	struct Fixture
	{
		explicit Fixture(const std::vector<float>& audio = test::sing(
							 {{0.0, 0.1}, {60.3, 0.4}, {0.0, 0.1}, {67.0, 0.4}, {0.0, 0.1}}))
			: display(app.appUi().showProject())
		{
			test::Audio file;
			file.samples = audio;
			test::writeWav(dir.path() / "lead.wav", file);
			const auto id = [](const Json& result, const char* object)
			{ return result.at(object).at("id").get<uint64_t>(); };
			const uint64_t track = id(app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
			const uint64_t media = id(app.call("media.add", {{"path", (dir.path() / "lead.wav").u8string()}}), "media");
			clip = id(app.call("clip.add", {{"media", media}}), "clip");
			event =
				id(app.call("audioEvent.add",
					   {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", audio.size()}}),
					"event");
			REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 1; }));
			display.select({event});
			app.keys().run("editor.openClose", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return app.appUi().sampleEditorWindow() != nullptr; }));
			window = app.appUi().sampleEditorWindowId();
			REQUIRE(app.waitUntil(
				[&] { return !has(".sample-editor", "empty") && app.appUi().sampleEditorWindow()->scale() > 0.0; }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		std::string text(const std::string& selector) { return elements(selector).at(0).value("text", ""); }

		bool has(const std::string& selector, const std::string& name, size_t index = 0)
		{
			const Json found = elements(selector);
			if (found.size() <= index)
				return false;
			const Json names = found.at(index).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		void click(const ui::Target& target, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Left, 1, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void key(const std::string& name)
		{
			app.ui().key(window, name);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// The middle of a segment, moved up by semitones.
		ui::Target segment(size_t index, double semitones = 0.0)
		{
			const Json box = elements(".se-pitch-segment").at(index).at("box");
			const double height = box.at("height").get<double>(); // a semitone's
			return {"", 0,
				ui::Point{
					static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0))),
					static_cast<int>(std::lround(box.at("y").get<double>() + (height / 2.0) - (semitones * height)))}};
		}

		Json segments() { return app.call("clip.getPitchSegments", {{"clip", clip}}).at("segments"); }

		Json markers()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("clips"))
				if (each.at("id") == clip)
					return each.at("warp").at("markers");
			return Json::array();
		}

		const ui::Curve* curve()
		{
			const ui::Window* editorWindow = app.shell().find(window);
			if (editorWindow == nullptr)
				return nullptr;
			Rml::ElementDocument* document = editorWindow->context().GetDocument(0);
			return document != nullptr ? dynamic_cast<const ui::Curve*>(document->QuerySelector(".se-pitch-curve"))
									   : nullptr;
		}

		// The pitch curve's points over the segment at index.
		std::vector<ui::CurvePoint> curvePoints(size_t index)
		{
			const Json list = segments();
			const auto start = static_cast<double>(list.at(index).at("start").get<int64_t>());
			const auto end = static_cast<double>(list.at(index).at("end").get<int64_t>());
			std::vector<ui::CurvePoint> result;
			if (const ui::Curve* line = curve())
				for (const ui::CurvePoint& point : line->points())
					if (point.position >= start - 0.5 && point.position <= end + 0.5)
						result.push_back(point);
			return result;
		}

		// The pitches that the segments play.
		std::vector<double> plays()
		{
			std::vector<double> pitches;
			for (const Json& each : segments())
				pitches.push_back(each.at("pitch").get<double>() + each.at("shift").get<double>());
			return pitches;
		}

		void editPitch()
		{
			click(of("#se-edit-pitch"));
			REQUIRE(has("#se-edit-pitch", "checked"));
			REQUIRE(app.waitUntil([&] { return elements(".se-pitch-segment").size() == 2; }));
		}

		// Makes the window low enough for the display to be dp high, as the sample editor in a lower zone would be.
		void lowerDisplay(double dp)
		{
			const ui::Window* editorWindow = app.shell().find(window);
			REQUIRE(editorWindow != nullptr);
			const ui::Rect bounds = app.shell().bounds(window);
			const float ratio = editorWindow->dpRatio();
			const double shown = elements(".se-display").at(0).at("box").at("height").get<double>() / ratio;
			app.shell().setBounds(
				window, {bounds.x, bounds.y, bounds.width, bounds.height - static_cast<int>(std::lround(shown - dp))});
			app.shell().step(std::chrono::milliseconds(0));
			REQUIRE(app.waitUntil(
				[&]
				{
					const double height = elements(".se-display").at(0).at("box").at("height").get<double>() / ratio;
					return std::abs(height - dp) < 8.0;
				}));
		}

		test::UiApp app{{1200, 800}};
		ui::EventDisplay& display;
		test::TempDir dir;
		ui::WindowId window = 0;
		uint64_t clip = 0;
		uint64_t event = 0;
	};
}

TEST_CASE("Edit Pitch shows a voice's notes, and drags and keys move the selected ones", "[ui]")
{
	Fixture f;
	CHECK(f.elements(".se-pitch-segment").empty());
	f.editPitch(); // finds the notes
	CHECK(f.has(".sample-editor", "edit-pitch"));
	const std::vector<double> sung = f.plays();
	REQUIRE(sung.size() == 2);
	CHECK(f.text(".se-pitch-segment[segment] .se-pitch-name").rfind("C3 +", 0) == 0);

	// A drag goes to semitones, and only the segment pressed goes.
	f.app.ui().move(f.window, f.segment(0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor") == "pointer"); // a hand (p. 674)
	f.app.ui().drag(f.window, f.segment(0), f.segment(0, 2.0));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(62.0); }));
	CHECK(f.plays().at(1) == Approx(sung[1]));
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-pitch-segment", "edited"); }));
	CHECK(f.has(".se-pitch-segment", "selected"));
	CHECK(!f.has(".se-pitch-segment", "selected", 1));
	CHECK(f.text(".se-pitch-segment[segment] .se-pitch-name") == "D3");

	// The arrow keys: a semitone, with Shift a cent, and the next segment.
	f.key("Down");
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(61.0); }));
	f.key("Shift+Up");
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(61.01); }));
	f.key("Right");
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-pitch-segment", "selected", 1); }));
	CHECK(!f.has(".se-pitch-segment", "selected"));

	// Shift and a click select both; a press without a drag moves nothing.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.click(f.segment(0), {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-pitch-segment", "selected"); }));
	CHECK(f.has(".se-pitch-segment", "selected", 1));
	CHECK(f.app.call("history.get").at("steps").size() == steps);

	// The Pitch Snap Mode of the menu: Relative keeps the cents.
	f.click(of("#se-pitch-snap"));
	f.click(of("#se-pitch-snap-menu [pitch-snap=relative]"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-pitch-snap") == "Relative"; }));
	f.app.ui().drag(f.window, f.segment(1), f.segment(1, -1.0));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.01); }));
	CHECK(f.plays().at(1) == Approx(sung[1] - 1.0));

	// Free Warp takes the display over, and the segments go.
	f.click(of("#se-free-warp"));
	CHECK(!f.has("#se-edit-pitch", "checked"));
	CHECK(f.elements(".se-pitch-segment").empty());
}

TEST_CASE("the modifier keys change the snap mode of a pitch drag, and what a click selects", "[ui]")
{
	Fixture f;
	f.editPitch();
	const std::vector<double> sung = f.plays();
	const auto cents = [](double pitch) { return pitch - std::round(pitch); };
	const auto selected = [&](bool first, bool second)
	{ return f.has(".se-pitch-segment", "selected") == first && f.has(".se-pitch-segment", "selected", 1) == second; };
	const auto drag = [&](size_t index, double semitones, const char* modifier)
	{
		const double before = f.plays().at(index);
		f.app.ui().drag(f.window, f.segment(index), f.segment(index, semitones), {modifier});
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(f.app.waitUntil([&] { return f.plays().at(index) != before; }));
	};

	// With Shift held from the start, a drag of a selected segment moves it freely, and it stays selected.
	f.click(f.segment(0));
	CHECK(selected(true, false));
	drag(0, 1.4, "shift");
	const double freely = f.plays().at(0);
	CHECK(freely == Approx(sung[0] + 1.4).margin(0.1));
	CHECK(std::abs(cents(freely)) > 0.05);
	CHECK(f.plays().at(1) == sung[1]);
	CHECK(selected(true, false));

	// Ctrl goes to semitones, and Alt by semitones, whatever the menu's mode.
	f.click(of("#se-pitch-snap"));
	f.click(of("#se-pitch-snap-menu [pitch-snap=off]"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-pitch-snap") == "Off"; }));
	drag(0, -1.4, "alt");
	CHECK(f.plays().at(0) == Approx(freely - 1.0));
	drag(0, 1.4, "ctrl");
	CHECK(cents(f.plays().at(0)) == Approx(0.0).margin(1e-9));

	// Shift and a drag of a segment that isn't selected adds it, and both go.
	const std::vector<double> before = f.plays();
	drag(1, -1.4, "shift");
	CHECK(selected(true, true));
	CHECK(f.plays().at(0) - before[0] == Approx(f.plays().at(1) - before[1]));

	// Shift and a click takes one out of the selection and adds it, and a click on one of several selects only that.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.click(f.segment(1), {"shift"});
	CHECK(selected(true, false));
	f.click(f.segment(1), {"shift"});
	CHECK(selected(true, true));
	f.click(f.segment(0));
	CHECK(selected(true, false));
	f.click(f.segment(0), {"shift"});
	CHECK(selected(false, false));
	CHECK(f.app.call("history.get").at("steps").size() == steps);
}

TEST_CASE("the segments selected are forgotten with Edit Pitch off and by another event", "[ui]")
{
	Fixture f;
	f.editPitch();
	const std::vector<double> sung = f.plays();
	const auto corrected = [&]
	{
		f.click(of("#se-pitch-quantize"));
		REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) != sung[0] || f.plays().at(1) != sung[1]; }));
		const std::vector<double> plays = f.plays();
		f.app.call("history.undo");
		REQUIRE(f.app.waitUntil([&] { return !f.has(".se-pitch-segment", "edited"); }));
		return plays == std::vector<double>{60.0, 67.0};
	};

	// Nothing shows as selected, so Correct Pitch goes to all segments.
	f.click(f.segment(1));
	CHECK(f.has(".se-pitch-segment", "selected", 1));
	f.click(of("#se-edit-pitch"));
	CHECK(f.elements(".se-pitch-segment").empty());
	CHECK(corrected());
	f.click(of("#se-edit-pitch"));
	REQUIRE(f.elements(".se-pitch-segment").size() == 2);
	CHECK(!f.has(".se-pitch-segment", "selected", 1));

	// The same with another event of the clip, whose segments start where the first one's do.
	f.click(f.segment(1));
	CHECK(f.has(".se-pitch-segment", "selected", 1));
	const Json first = f.app.call("project.get").at("audioEvents").at(0);
	const uint64_t second = f.app
								.call("audioEvent.add",
									{{"track", first.at("track")}, {"clip", f.clip}, {"position", 96000}, {"offset", 0},
										{"length", first.at("length")}})
								.at("event")
								.at("id")
								.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").size() == 2; }));
	f.app.call("sampleEditor.open", {{"event", second}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".se-pitch-segment", "selected", 1); }));
	CHECK(f.elements(".se-pitch-segment").size() == 2);
	CHECK(corrected());
}

TEST_CASE("Correct Pitch, Straighten Curve and Reset change the selected segments, or all", "[ui]")
{
	Fixture f;
	f.editPitch();
	const std::vector<double> sung = f.plays();
	const auto straightened = [&](size_t index)
	{ return f.app.call("clip.getPitchSegments", {{"clip", f.clip}}).at("segments").at(index).at("straighten"); };
	f.click(of("#se-pitch-quantize"));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.0) && f.plays().at(1) == Approx(67.0); }));
	f.click(f.segment(1));
	f.app.ui().click(f.window, of("#se-pitch-straighten"), ui::MouseButton::Left, 2, {});
	f.app.ui().key(f.window, "Ctrl+A");
	f.app.ui().text(f.window, "50");
	f.key("Enter");
	REQUIRE(f.app.waitUntil([&] { return straightened(1) == 0.5; }));
	CHECK(straightened(0) == 0.0);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Straighten pitch");
	f.click(of("#se-pitch-reset"));
	f.click(of("#se-pitch-reset-menu [pitch-reset=all]"));
	REQUIRE(f.app.waitUntil([&] { return straightened(1) == 0.0; }));
	CHECK(f.plays().at(1) == Approx(sung[1]));
	CHECK(f.plays().at(0) == Approx(60.0));
}

TEST_CASE("the sample editor says why no notes were found", "[ui]")
{
	Fixture f(std::vector<float>(9600));
	f.click(of("#se-edit-pitch"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-process-message").find("monophonic") != std::string::npos; }));
	CHECK(f.elements(".se-pitch-segment").empty());
}

TEST_CASE("the segment controls split and glue pitch segments, and Backspace deletes them", "[ui]")
{
	Fixture f;
	f.editPitch();
	const Json original = f.segments();
	REQUIRE(original.size() == 2);
	const auto start = [&](size_t i) { return original.at(i).at("start").get<int64_t>(); };
	const auto end = [&](size_t i) { return original.at(i).at("end").get<int64_t>(); };

	// Nothing selected: Backspace leaves the segments as they are.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.key("Backspace");
	CHECK(f.segments().size() == 2);
	CHECK(f.app.call("history.get").at("steps").size() == steps);

	// The controls show while the mouse is over a segment, with the split and glue pointers (pp. 667, 669-670).
	f.app.ui().move(f.window, of(".se-pitch-split"));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor") == "tool-split");
	const Json hovered = f.elements(".se-pitch-segment").at(0).value("pseudoClasses", Json::array());
	CHECK(std::find(hovered.begin(), hovered.end(), "hover") != hovered.end());
	f.app.ui().move(f.window, of(".se-pitch-glue[direction=next]"));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor") == "tool-glue");

	// The split control along the first segment's bottom edge splits it where it is clicked, at its middle (p. 669).
	f.click(of(".se-pitch-split"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 3; }));
	Json parts = f.segments();
	const double first = static_cast<double>(end(0)) - static_cast<double>(start(0));
	const double middle = static_cast<double>(start(0)) + (first / 2.0);
	CHECK(parts.at(0).at("start") == start(0));
	CHECK(parts.at(0).at("end") == Approx(middle).margin(first * 0.01));
	CHECK(parts.at(1).at("start") == parts.at(0).at("end"));
	CHECK(parts.at(1).at("end") == end(0));
	CHECK(parts.at(1).at("pitch").get<double>() == Approx(original.at(0).at("pitch").get<double>()).margin(0.05));
	CHECK(parts.at(2).at("start") == start(1));
	CHECK(parts.at(2).at("end") == end(1));
	CHECK(f.has(".se-pitch-segment", "selected")); // the part before the split

	// Undo takes the split back.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 2; }));

	// Alt and a click above the split control splits the second segment where clicked, without moving it.
	const Json box = f.elements(".se-pitch-segment").at(1).at("box");
	const ui::Point pressed = inBox(box, 0.7, 0.5);
	f.app.ui().click(f.window, {"", 0, pressed}, ui::MouseButton::Left, 1, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 3; }));
	parts = f.segments();
	const double second = static_cast<double>(end(1)) - static_cast<double>(start(1));
	const double split = static_cast<double>(start(1)) +
		(((pressed.x - box.at("x").get<double>()) / box.at("width").get<double>()) * second);
	const double pixel = second / box.at("width").get<double>();
	CHECK(parts.at(1).at("start") == start(1));
	CHECK(parts.at(1).at("end") == Approx(split).margin((2.0 * pixel) + 2.0));
	CHECK(parts.at(2).at("start") == parts.at(1).at("end"));
	CHECK(parts.at(2).at("end") == end(1));
	CHECK(parts.at(2).at("shift").get<double>() == 0.0);

	// The glue control on the first segment's right corner joins it to the next one (p. 670).
	f.click(of(".se-pitch-glue[direction=next]"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 2; }));
	parts = f.segments();
	CHECK(parts.at(0).at("start") == start(0));
	CHECK(parts.at(0).at("end") == Approx(split).margin((2.0 * pixel) + 2.0));
	CHECK(parts.at(1).at("start") == parts.at(0).at("end"));
	CHECK(parts.at(1).at("end") == end(1));

	// The glue control on the second segment's left corner joins it to the previous one.
	f.click(ui::Target{".se-pitch-glue[direction=previous]", 1, std::nullopt});
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 1; }));
	parts = f.segments();
	CHECK(parts.at(0).at("start") == start(0));
	CHECK(parts.at(0).at("end") == end(1));
	CHECK(f.has(".se-pitch-segment", "selected")); // the joined segment

	// Backspace deletes the selected segment (p. 670).
	f.key("Backspace");
	REQUIRE(f.app.waitUntil([&] { return f.segments().empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").empty(); }));
}

TEST_CASE("the segment controls glue the selected segments, and Backspace deletes only the selected ones", "[ui]")
{
	Fixture f;
	f.editPitch();
	const Json original = f.segments();
	REQUIRE(original.size() == 2);
	const auto start = [&](size_t i) { return original.at(i).at("start").get<int64_t>(); };
	const auto end = [&](size_t i) { return original.at(i).at("end").get<int64_t>(); };

	// Split the first segment, and select both parts.
	f.click(of(".se-pitch-split"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 3; }));
	f.click(f.segment(1), {"shift"});
	CHECK(f.has(".se-pitch-segment", "selected"));
	CHECK(f.has(".se-pitch-segment", "selected", 1));

	// The glue control on one of the selected segments joins them into one.
	f.click(of(".se-pitch-glue[direction=next]"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 2; }));
	Json parts = f.segments();
	CHECK(parts.at(0).at("start") == start(0));
	CHECK(parts.at(0).at("end") == end(0));
	CHECK(parts.at(1).at("start") == start(1));
	CHECK(parts.at(1).at("end") == end(1));

	// Backspace deletes the selected segment only.
	f.click(f.segment(1));
	CHECK(f.has(".se-pitch-segment", "selected", 1));
	CHECK(!f.has(".se-pitch-segment", "selected"));
	f.key("Backspace");
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 1; }));
	parts = f.segments();
	CHECK(parts.at(0).at("start") == start(0));
	CHECK(parts.at(0).at("end") == end(0));
}

TEST_CASE("Alt and a drag of a segment's edge resizes it, within the clip and its neighbours", "[ui]")
{
	Fixture f;
	f.editPitch();
	const Json original = f.segments();
	REQUIRE(original.size() == 2);
	const int64_t s0 = original.at(0).at("start").get<int64_t>();
	const int64_t e0 = original.at(0).at("end").get<int64_t>();
	const int64_t s1 = original.at(1).at("start").get<int64_t>();
	const int64_t e1 = original.at(1).at("end").get<int64_t>();

	// The pointer over a segment's end is a left-right arrow, and with Alt it resizes there (pp. 671, 682).
	const ui::Target endHandle{".se-pitch-resize[edge=end]", 0, std::nullopt};
	f.app.ui().move(f.window, endHandle);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor") == "ew-resize");
	f.app.ui().move(f.window, {".se-pitch-resize[edge=start]", 0, std::nullopt}, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor") == "resize");

	// Without Alt, a drag of the end warps it in time and leaves its stored end (pp. 682-683).
	Json box = f.elements(".se-pitch-segment").at(0).at("box");
	const ui::Point shorter = inBox(box, 0.6, 0.5);
	f.app.ui().drag(f.window, endHandle, {"", 0, shorter});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.markers().empty(); }));
	CHECK(f.segments().at(0).at("end") == e0);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.markers().empty(); }));
	box = f.elements(".se-pitch-segment").at(0).at("box");

	// With Alt, the end follows the drag, and the start and the next segment stay.
	f.app.ui().drag(f.window, endHandle, {"", 0, shorter}, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("end").get<int64_t>() != e0; }));
	Json resized = f.segments();
	const double firstLength = static_cast<double>(e0) - static_cast<double>(s0);
	const double expected = static_cast<double>(s0) +
		(((shorter.x - box.at("x").get<double>()) / box.at("width").get<double>()) * firstLength);
	CHECK(resized.at(0).at("start") == s0);
	CHECK(resized.at(0).at("end") ==
		Approx(expected).margin(((2.0 * firstLength) / box.at("width").get<double>()) + 2.0));
	CHECK(resized.at(1).at("start") == s1);
	CHECK(resized.at(1).at("end") == e1);

	// Dragged past the next segment, the end stops at its start.
	const Json other = f.elements(".se-pitch-segment").at(1).at("box");
	f.app.ui().drag(f.window, endHandle, {"", 0, inBox(other, 0.5, 0.5)}, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("end").get<int64_t>() == s1; }));
	CHECK(f.segments().at(1).at("start") == s1);

	// Dragged before the clip's start, the start stops at 0.
	REQUIRE(s0 > 0);
	box = f.elements(".se-pitch-segment").at(0).at("box");
	const ui::Point before{
		1, static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0)))};
	f.app.ui().drag(f.window, {".se-pitch-resize[edge=start]", 0, std::nullopt}, {"", 0, before}, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("start").get<int64_t>() == 0; }));
	CHECK(f.segments().at(0).at("end") == s1);
}

TEST_CASE("in a low display, the segment controls take only the bottom third and act on release", "[ui]")
{
	Fixture f;
	f.editPitch();
	f.lowerDisplay(200.0);
	const ui::Window* editorWindow = f.app.shell().find(f.window);
	REQUIRE(editorWindow != nullptr);
	const float ratio = editorWindow->dpRatio();
	const Json segmented = f.elements(".se-pitch-segment");
	const Json splits = f.elements(".se-pitch-split");
	const Json glues = f.elements(".se-pitch-glue");
	REQUIRE(segmented.size() == 2);
	REQUIRE(splits.size() == 2);
	REQUIRE(glues.size() == 4);
	for (size_t i = 0; i < segmented.size(); ++i)
	{
		const double height = segmented.at(i).at("box").at("height").get<double>();
		CHECK(height < 10.0 * ratio);
		CHECK(splits.at(i).at("box").at("height").get<double>() <= (height / 3.0) + (0.5 * ratio));
		CHECK(splits.at(i).at("box").at("height").get<double>() <= (6.0 * ratio) + (0.5 * ratio));
		for (size_t j = 0; j < 2; ++j)
			CHECK(glues.at((i * 2) + j).at("box").at("height").get<double>() <= (height / 3.0) + (0.5 * ratio));
	}

	// A click in the middle of a segment selects it, without splitting it.
	const Json first = f.elements(".se-pitch-segment").at(0).at("box");
	f.app.ui().click(f.window, {"", 0, inBox(first, 0.5, 0.5)}, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.segments().size() == 2);
	CHECK(f.has(".se-pitch-segment", "selected"));
	CHECK(!f.has(".se-pitch-segment", "selected", 1));

	// A drag from the bottom edge moves the segment instead of splitting it.
	const std::vector<double> sung = f.plays();
	const Json box = f.elements(".se-pitch-segment").at(0).at("box");
	const ui::Point from = bottomOf(box);
	const ui::Point up{from.x, static_cast<int>(std::lround(from.y - (box.at("height").get<double>() * 2.0)))};
	f.app.ui().drag(f.window, {"", 0, from}, {"", 0, up});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) != sung.at(0); }));
	CHECK(f.plays().at(1) == Approx(sung.at(1)));
	CHECK(f.segments().size() == 2);
	CHECK(f.has(".se-pitch-segment", "selected"));
	CHECK(!f.has(".se-pitch-segment", "selected", 1));

	// Shift and a click on the bottom edge adds the next segment instead of splitting it.
	const Json second = f.elements(".se-pitch-segment").at(1).at("box");
	f.app.ui().click(f.window, {"", 0, bottomOf(second)}, ui::MouseButton::Left, 1, {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.segments().size() == 2);
	CHECK(f.has(".se-pitch-segment", "selected"));
	CHECK(f.has(".se-pitch-segment", "selected", 1));

	// Ctrl and a click there splits nothing either.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.app.ui().click(f.window, {"", 0, bottomOf(second)}, ui::MouseButton::Left, 1, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.segments().size() == 2);
	CHECK(f.app.call("history.get").at("steps").size() == steps);
}

TEST_CASE("resizing a segment's start keeps it selected, so Correct Pitch changes only it", "[ui]")
{
	Fixture f;
	f.editPitch();
	const Json original = f.segments();
	REQUIRE(original.size() == 2);
	const int64_t s0 = original.at(0).at("start").get<int64_t>();
	REQUIRE(s0 > 0);
	const std::vector<double> sung = f.plays();

	// Alt and a drag of the start handle before the clip's start stops at 0 and keeps the segment selected.
	const Json box = f.elements(".se-pitch-segment").at(0).at("box");
	const ui::Point before{
		1, static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0)))};
	f.app.ui().drag(f.window, {".se-pitch-resize[edge=start]", 0, std::nullopt}, {"", 0, before}, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.segments().at(0).at("start").get<int64_t>() == 0 && f.has(".se-pitch-segment", "selected") &&
				!f.has(".se-pitch-segment", "selected", 1);
		}));

	// Correct Pitch changes only that segment; the other keeps its pitch.
	const std::vector<double> resized = f.plays();
	CHECK(resized.at(1) == Approx(sung.at(1)));
	f.click(of("#se-pitch-quantize"));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) != resized.at(0); }));
	CHECK(f.plays().at(0) == Approx(std::round(resized.at(0))));
	CHECK(f.plays().at(1) == Approx(resized.at(1)));
}

TEST_CASE("tilt, rotate, anchor and straighten range controls edit the selected pitch segments", "[ui]")
{
	Fixture f;
	f.editPitch();
	const Json original = f.segments();
	REQUIRE(original.size() == 2);
	const Json segBox = f.elements(".se-pitch-segment").at(0).at("box");
	const double semitone = segBox.at("height").get<double>();
	const auto dragTo = [&](const ui::Target& from, const ui::Point& to, const std::vector<std::string>& modifiers = {})
	{
		f.app.ui().drag(f.window, from, {"", 0, to}, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto field = [&](size_t index, const char* name) { return f.segments().at(index).at(name).get<double>(); };

	// Dragging the end's tilt control up by a semitone tilts the curve's end by one semitone (p. 680).
	const Json tiltBox = f.elements(".se-pitch-tilt[edge=end]").at(0).at("box");
	const ui::Point tiltStart = inBox(tiltBox, 0.5, 0.5);
	dragTo(of(".se-pitch-tilt[edge=end]"), {tiltStart.x, static_cast<int>(std::lround(tiltStart.y - semitone))});
	REQUIRE(f.app.waitUntil([&] { return std::abs(field(0, "tiltEnd") - 1.0) < 0.2; }));
	CHECK(field(0, "tiltStart") == 0.0);
	CHECK(field(1, "tiltEnd") == 0.0);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Tilt pitch");
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-pitch-segment", "edited"); }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return field(0, "tiltEnd") == 0.0; }));

	// Alt and a drag of the start's tilt control rotates the curve around its anchor (p. 681).
	const Json rotateBox = f.elements(".se-pitch-tilt[edge=start]").at(0).at("box");
	const ui::Point rotateStart = inBox(rotateBox, 0.5, 0.5);
	dragTo(of(".se-pitch-tilt[edge=start]"), {rotateStart.x, static_cast<int>(std::lround(rotateStart.y - semitone))},
		{"alt"});
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(field(0, "tiltStart") - 1.0) < 0.2 && std::abs(field(0, "tiltEnd") + 1.0) < 0.2; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Rotate pitch");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return field(0, "tiltStart") == 0.0; }));

	// Alt and a click on a tilt control takes the control and splits nothing, as a drag would rotate it (pp. 669, 681).
	const Json beforeClick = f.segments();
	const size_t stepsBeforeClick = f.app.call("history.get").at("steps").size();
	f.click(of(".se-pitch-tilt[edge=end]"), {"alt"});
	CHECK(!f.app.waitUntil([&] { return f.segments() != beforeClick; }, std::chrono::milliseconds(200)));
	CHECK(f.app.call("history.get").at("steps").size() == stepsBeforeClick);

	// The anchor's control slides along the upper edge, and Alt and a click resets it to the center (p. 680).
	const Json anchorBox = f.elements(".se-pitch-anchor").at(0).at("box");
	const ui::Point anchorStart = inBox(anchorBox, 0.5, 0.5);
	dragTo(of(".se-pitch-anchor"),
		{static_cast<int>(std::lround(segBox.at("x").get<double>() + (0.25 * segBox.at("width").get<double>()))),
			anchorStart.y});
	REQUIRE(f.app.waitUntil([&] { return std::abs(field(0, "anchor") - 0.25) < 0.05; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Set pitch anchor");
	f.app.ui().click(f.window, of(".se-pitch-anchor"), ui::MouseButton::Left, 1, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return std::abs(field(0, "anchor") - 0.5) < 1e-9; }));

	// The range's controls set where straightening starts and ends, for all the segments selected (pp. 681-682).
	f.click(f.segment(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-pitch-segment", "selected"); }));
	const Json rangeBox = f.elements(".se-pitch-range[edge=start]").at(0).at("box");
	const ui::Point rangeStart = inBox(rangeBox, 0.5, 0.5);
	dragTo(of(".se-pitch-range[edge=start]"),
		{static_cast<int>(std::lround(segBox.at("x").get<double>() + (0.3 * segBox.at("width").get<double>()))),
			rangeStart.y});
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(field(0, "straightenFrom") - 0.3) < 0.05 && field(0, "straightenTo") == 1.0; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Straighten pitch");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = f.elements(".se-pitch-range[edge=start]").at(0).at("box");
			const double x = shown.at("x").get<double>();
			return std::abs(x - (segBox.at("x").get<double>() + (0.3 * segBox.at("width").get<double>()))) < 3.0;
		}));
	f.click(f.segment(1), {"shift"});
	REQUIRE(f.app.waitUntil(
		[&] { return f.has(".se-pitch-segment", "selected") && f.has(".se-pitch-segment", "selected", 1); }));
	const size_t steps = f.app.call("history.get").at("steps").size();
	const Json rangeEndBox = f.elements(".se-pitch-range[edge=end]").at(0).at("box");
	const ui::Point rangeEnd = inBox(rangeEndBox, 0.5, 0.5);
	dragTo(of(".se-pitch-range[edge=end]"),
		{static_cast<int>(std::lround(segBox.at("x").get<double>() + (0.7 * segBox.at("width").get<double>()))),
			rangeEnd.y});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::abs(field(0, "straightenTo") - 0.7) < 0.05 && std::abs(field(1, "straightenTo") - 0.7) < 0.05;
		}));
	CHECK(std::abs(field(0, "straightenFrom") - 0.3) < 0.05);
	CHECK(field(1, "straightenFrom") == 0.0);
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
}

TEST_CASE("pitch range controls stay inside their segment and the anchor has a place of its own", "[ui]")
{
	Fixture f;
	f.editPitch();
	const auto field = [&](size_t index, const char* name) { return f.segments().at(index).at(name).get<double>(); };

	// Split the first segment into two parts that meet, and select the part before the split.
	f.click(of(".se-pitch-split"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-segment").size() == 3; }));
	const Json part = f.elements(".se-pitch-segment").at(0).at("box");
	const Json endBox = f.elements(".se-pitch-range[edge=end]").at(0).at("box");
	const Json nextStartBox = f.elements(".se-pitch-range[edge=start]").at(1).at("box");
	CHECK(endBox.at("x").get<double>() + endBox.at("width").get<double>() <= nextStartBox.at("x").get<double>() + 0.5);
	const ui::Point from = inBox(endBox, 0.5, 0.5);
	const ui::Point to{
		static_cast<int>(std::lround(part.at("x").get<double>() + (0.6 * part.at("width").get<double>()))), from.y};

	// The first part's end control is reachable beside the meeting part's start control (p. 682).
	f.app.ui().drag(f.window, of(".se-pitch-range[edge=end]"), {"", 0, to});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return std::abs(field(0, "straightenTo") - 0.6) < 0.05; }));
	CHECK(field(1, "straightenFrom") == 0.0);
	CHECK(field(1, "straightenTo") == 1.0);

	// A range control under the anchor is reachable, and the anchor sits above the upper edge (pp. 680, 682).
	const Json rangeEnd = f.elements(".se-pitch-range[edge=end]").at(0).at("box");
	const ui::Point rangeFrom = inBox(rangeEnd, 0.5, 0.5);
	const ui::Point overAnchor{
		static_cast<int>(std::lround(part.at("x").get<double>() + (0.5 * part.at("width").get<double>()))),
		rangeFrom.y};
	f.app.ui().drag(f.window, of(".se-pitch-range[edge=end]"), {"", 0, overAnchor});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return std::abs(field(0, "straightenTo") - 0.5) < 0.05; }));
	CHECK(field(0, "anchor") == 0.5);
	const Json anchorBox = f.elements(".se-pitch-anchor").at(0).at("box");
	const Json underAnchor = f.elements(".se-pitch-range[edge=end]").at(0).at("box");
	CHECK(anchorBox.at("y").get<double>() + anchorBox.at("height").get<double>() <=
		underAnchor.at("y").get<double>() + 0.5);
	const ui::Point underFrom = inBox(underAnchor, 0.5, 0.5);
	const ui::Point underTo{
		static_cast<int>(std::lround(part.at("x").get<double>() + (0.35 * part.at("width").get<double>()))),
		underFrom.y};
	f.app.ui().drag(f.window, of(".se-pitch-range[edge=end]"), {"", 0, underTo});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return std::abs(field(0, "straightenTo") - 0.35) < 0.05; }));
	CHECK(field(0, "anchor") == 0.5);
	const Json anchorNow = f.elements(".se-pitch-anchor").at(0).at("box");
	const ui::Point anchorFrom = inBox(anchorNow, 0.5, 0.5);
	const ui::Point anchorTo{
		static_cast<int>(std::lround(part.at("x").get<double>() + (0.75 * part.at("width").get<double>()))),
		anchorFrom.y};
	f.app.ui().drag(f.window, of(".se-pitch-anchor"), {"", 0, anchorTo});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return std::abs(field(0, "anchor") - 0.75) < 0.05; }));
}

TEST_CASE("dragging a pitch segment's end warps it in time, and Reset Warp Changes takes the markers back", "[ui]")
{
	Fixture f;
	f.editPitch();
	const Json original = f.segments();
	REQUIRE(original.size() == 2);
	const Json handle = f.elements(".se-pitch-resize[edge=end]").at(0).at("box");
	const ui::Point from = inBox(handle, 0.5, 0.5);
	f.app.ui().drag(f.window, of(".se-pitch-resize[edge=end]"), {"", 0, ui::Point{from.x + 20, from.y}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.markers().empty(); }));
	CHECK(f.segments() == original);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Warp pitch");

	// Reset Warp Changes from the Pitch section's Reset menu removes the markers of the selected segment (p. 686).
	f.click(f.segment(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-pitch-segment", "selected"); }));
	f.click(of("#se-pitch-reset"));
	f.click(of("#se-pitch-reset-menu [pitch-reset=warp]"));
	REQUIRE(f.app.waitUntil([&] { return f.markers().empty(); }));
	CHECK(f.segments() == original);
}

TEST_CASE("a pitch warp stops at the neighbour's outer end and a refused warp says why", "[ui]")
{
	Fixture f;
	f.editPitch();
	const Json original = f.segments();
	REQUIRE(original.size() == 2);
	const int64_t firstEnd = original.at(0).at("end").get<int64_t>();
	const int64_t nextStart = original.at(1).at("start").get<int64_t>();
	const int64_t nextEnd = original.at(1).at("end").get<int64_t>();

	// Dragged far past the next note, the end stops before the next note's outer end and the engine takes the warp.
	const Json handle = f.elements(".se-pitch-resize[edge=end]").at(0).at("box");
	const Json display = f.elements(".se-display").at(0).at("box");
	const ui::Point from = inBox(handle, 0.5, 0.5);
	const ui::Point far{
		static_cast<int>(std::lround(display.at("x").get<double>() + display.at("width").get<double>() - 2.0)), from.y};
	f.app.ui().drag(f.window, of(".se-pitch-resize[edge=end]"), {"", 0, far});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.markers().empty(); }));
	CHECK(f.text("#se-process-message").empty());
	const Json markers = f.markers();
	const auto moved = std::find_if(markers.begin(), markers.end(),
		[&](const Json& marker) { return marker.at("position").get<int64_t>() == firstEnd; });
	REQUIRE(moved != markers.end());
	CHECK(moved->at("target").get<int64_t>() < nextEnd);
	CHECK(moved->at("target").get<int64_t>() > nextStart);

	// An edge at the clip's start can't be warped, and the editor says why (p. 682).
	const Json box = f.elements(".se-pitch-segment").at(0).at("box");
	const ui::Point before{
		1, static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0)))};
	f.app.ui().drag(f.window, {".se-pitch-resize[edge=start]", 0, std::nullopt}, {"", 0, before}, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.segments().at(0).at("start").get<int64_t>() == 0 &&
				f.elements(".se-pitch-segment").at(0).at("box").at("x").get<double>() <
				display.at("x").get<double>() + 8.0;
		}));
	const Json edged = f.elements(".se-pitch-resize[edge=start]").at(0).at("box");
	const ui::Point edgeFrom = inBox(edged, 0.5, 0.5);
	f.app.ui().drag(f.window, of(".se-pitch-resize[edge=start]"), {"", 0, ui::Point{edgeFrom.x + 20, edgeFrom.y}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-process-message").find("clip's edge") != std::string::npos; }));
}

TEST_CASE("the pitch curve draws the tilt and the straighten range", "[ui]")
{
	Fixture f(test::sing({{60.0, 0.5, 1.0}, {0.0, 0.1}, {67.0, 0.5}}));
	f.editPitch();
	const Json original = f.segments();
	REQUIRE(original.size() == 2);
	const int64_t start = original.at(0).at("start").get<int64_t>();
	const int64_t end = original.at(0).at("end").get<int64_t>();
	const auto midpoint = static_cast<double>(start) + (0.5 * static_cast<double>(end - start));
	const std::vector<ui::CurvePoint> before = f.curvePoints(0);
	REQUIRE(before.size() > 10);
	const double firstBefore = before.front().value;
	const double lastBefore = before.back().value;

	// A tilt of the end raises the curve's end and leaves its start as it was (p. 680).
	f.app.call(
		"clip.tiltPitchSegments", {{"clip", f.clip}, {"segments", {start}}, {"edge", "end"}, {"semitones", 4.0}});
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("tiltEnd").get<double>() == Approx(4.0); }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<ui::CurvePoint> now = f.curvePoints(0);
			return now.size() == before.size() && std::abs(now.back().value - lastBefore) > 0.02;
		}));
	const std::vector<ui::CurvePoint> tilted = f.curvePoints(0);
	CHECK(std::abs(tilted.front().value - firstBefore) < 0.01);
	CHECK(tilted.back().value > lastBefore + 0.05);

	// Straightening the first half levels the curve there and leaves the second half as it was (p. 682).
	f.app.call("clip.resetPitchSegments", {{"clip", f.clip}, {"what", "curve"}});
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("tiltEnd").get<double>() == 0.0; }));
	f.app.call("clip.straightenPitchSegments",
		{{"clip", f.clip}, {"segments", {start}}, {"amount", 100.0}, {"from", 0.0}, {"to", 0.5}});
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("straightenTo").get<double>() == Approx(0.5); }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<ui::CurvePoint> now = f.curvePoints(0);
			if (now.size() != before.size())
				return false;
			double low = 1.0;
			double high = 0.0;
			for (const ui::CurvePoint& point : now)
				if (point.position <= midpoint + 1e-6)
				{
					low = std::min(low, point.value);
					high = std::max(high, point.value);
				}
			return high - low < 1e-9;
		}));
	const std::vector<ui::CurvePoint> straightened = f.curvePoints(0);
	double low = 1.0;
	double high = 0.0;
	for (const ui::CurvePoint& point : straightened)
		if (point.position > midpoint + 1e-6)
		{
			low = std::min(low, point.value);
			high = std::max(high, point.value);
		}
	CHECK(high - low > 0.01);
}

TEST_CASE("Bypass, Shift Formant, Volume, Mute and their resets change the selected segments", "[ui]")
{
	Fixture f;
	f.editPitch();
	const auto slide = [&](const char* selector, bool high)
	{
		f.app.ui().move(f.window, of(selector));
		f.app.shell().step(std::chrono::milliseconds(0));
		const Json box = f.elements(selector).at(0).at("box");
		const auto y =
			static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0)));
		const auto from =
			static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0)));
		const auto to =
			static_cast<int>(std::lround(high ? box.at("x").get<double>() + box.at("width").get<double>() + 20.0
											  : box.at("x").get<double>() - 20.0));
		f.app.ui().drag(f.window, {"", 0, ui::Point{from, y}}, {"", 0, ui::Point{to, y}});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto bypassed = [&]()
	{
		const Json project = f.app.call("project.get");
		for (const Json& clip : project.at("clips"))
			if (clip.at("id") == f.clip)
				return clip.value("pitchBypass", false);
		return false;
	};

	f.click(f.segment(0));
	slide("#se-pitch-formant", true);
	REQUIRE(
		f.app.waitUntil([&] { return f.segments().at(0).at("formant").get<double>() == Approx(100.0).margin(1.0); }));
	CHECK(f.segments().at(1).at("formant") == 0.0);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Shift formant");
	slide("#se-pitch-volume", false);
	REQUIRE(
		f.app.waitUntil([&] { return f.segments().at(0).at("volume").get<double>() == Approx(-24.0).margin(1.0); }));
	CHECK(f.segments().at(1).at("volume") == 0.0);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Set pitch volume");

	f.click(of("#se-pitch-mute"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("muted") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-pitch-mute", "checked"); }));
	CHECK(f.segments().at(1).at("muted") == false);
	f.click(of("#se-pitch-mute"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("muted") == false; }));
	REQUIRE(f.app.waitUntil([&] { return !f.has("#se-pitch-mute", "checked"); }));

	// Bypassing shows as on and is saved with the clip; off again.
	f.click(of("#se-pitch-bypass"));
	REQUIRE(f.app.waitUntil([&] { return bypassed(); }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-pitch-bypass", "checked"); }));
	f.click(of("#se-pitch-bypass"));
	REQUIRE(f.app.waitUntil([&] { return !bypassed(); }));
	REQUIRE(f.app.waitUntil([&] { return !f.has("#se-pitch-bypass", "checked"); }));

	// Reset Formant Shift Changes leaves the volume, and Reset Volume Changes takes it back.
	f.click(of("#se-pitch-reset"));
	f.click(of("#se-pitch-reset-menu [pitch-reset=formant]"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("formant") == 0.0; }));
	CHECK(f.segments().at(0).at("volume").get<double>() == Approx(-24.0).margin(1.0));
	f.click(of("#se-pitch-reset"));
	f.click(of("#se-pitch-reset-menu [pitch-reset=volume]"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(0).at("volume") == 0.0; }));
	CHECK(f.segments().at(0).at("muted") == false);

	// A segment's own formant and mute, and Reset All Changes.
	f.click(f.segment(1));
	slide("#se-pitch-formant", false);
	REQUIRE(
		f.app.waitUntil([&] { return f.segments().at(1).at("formant").get<double>() == Approx(-100.0).margin(1.0); }));
	f.click(of("#se-pitch-mute"));
	REQUIRE(f.app.waitUntil([&] { return f.segments().at(1).at("muted") == true; }));
	f.click(of("#se-pitch-reset"));
	f.click(of("#se-pitch-reset-menu [pitch-reset=all]"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.segments().at(1).at("formant") == 0.0 && f.segments().at(1).at("muted") == false; }));
}

TEST_CASE("Extract MIDI opens its dialog and makes a MIDI part", "[ui]")
{
	Fixture f;
	f.editPitch();
	CHECK(f.has(".se-extract-options", "off"));
	f.click(of("#se-pitch-extract"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".se-extract-options", "off"); }));
	f.click(of("[extract-pitch-mode=staticPitchBend]"));
	REQUIRE(f.app.waitUntil([&] { return f.has("[extract-pitch-mode=staticPitchBend]", "checked"); }));
	CHECK(!f.has("[extract-pitch-mode=notes]", "checked"));
	f.click(of("[extract-volume-mode=dynamic]"));
	REQUIRE(f.app.waitUntil([&] { return f.has("[extract-volume-mode=dynamic]", "checked"); }));
	f.click(of("#se-extract-ok"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json project = f.app.call("project.get");
			return project.at("midiParts").size() == 1;
		}));
	CHECK(f.has(".se-extract-options", "off"));
	const Json project = f.app.call("project.get");
	const Json& part = project.at("midiParts").at(0);
	CHECK(part.at("notes").size() == 2);
	CHECK(part.at("controllers").size() == 2);
	bool midiTrack = false;
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == part.at("track"))
			midiTrack = track.at("type") == "midi";
	CHECK(midiTrack);

	// Cancel opens and closes the dialog without making anything.
	f.click(of("#se-pitch-extract"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".se-extract-options", "off"); }));
	f.click(of("#se-extract-cancel"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-extract-options", "off"); }));
	CHECK(f.app.call("project.get").at("midiParts").size() == 1);
}

TEST_CASE(
	"the Scale Assistant sets the shared editor scale, guides, suggestions, Quantize Pitches and Snap Pitch Editing",
	"[ui]")
{
	Fixture f;
	f.editPitch();
	Json view = f.app.call("sampleEditor.get");
	CHECK(view.at("useEditorScale") == false);
	CHECK(view.at("scale") == Json({{"root", 0}, {"type", "major"}}));
	CHECK(view.at("chordTrackMode") == "chordsAndScales");

	// The key editor's view sets the shared editor scale to D Dorian; the sample editor shows it in its fields.
	f.app.call(
		"editor.set", {{"editor", "window"}, {"useEditorScale", true}, {"scale", {{"root", 2}, {"type", "dorian"}}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.call("sampleEditor.get").at("useEditorScale") == true &&
				f.has("#se-scale-use-editor", "checked");
		}));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-scale-root") == "D" && f.text("#se-scale-type") == "Dorian"; }));

	// Scale Suggestions fit the sharp C and the G; the first is C major, and choosing it sets the editor scale.
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-scale-suggestions") != "Scale Suggestions (0)"; }));
	f.click(of("#se-scale-suggestions"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#se-scale-suggestions-menu menuitem").empty(); }));
	const Json suggestion = f.elements("#se-scale-suggestions-menu menuitem").at(0);
	CHECK(suggestion.at("attributes").at("scale-suggestion-root") == "0");
	CHECK(suggestion.at("attributes").at("scale-suggestion-type") == "major");
	f.click(of("#se-scale-suggestions-menu menuitem[scale-suggestion-root=\"0\"][scale-suggestion-type=major]"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json scale = f.app.call("sampleEditor.get").at("scale");
			return scale.at("root") == 0 && scale.at("type") == "major";
		}));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-scale-root") == "C" && f.text("#se-scale-type") == "Major"; }));

	// The Editor Scale menus set another root and type.
	f.click(of("#se-scale-root"));
	f.click(of("#se-scale-root-menu menuitem[scale-root=\"2\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("scale").at("root") == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-scale-root") == "D"; }));
	f.click(of("#se-scale-type"));
	f.click(of("#se-scale-type-menu menuitem[scale-type=dorian]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("scale").at("type") == "dorian"; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-scale-type") == "Dorian"; }));
	f.click(of("#se-scale-type"));
	f.click(of("#se-scale-type-menu menuitem[scale-type=major]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("scale").at("type") == "major"; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-scale-type") == "Major"; }));

	// Show Scale Note Guides shades the pitches D major does not allow, and hides them again.
	f.click(of("#se-scale-guides"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("showScaleNoteGuides") == true; }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".se-pitch-guide").empty(); }));
	f.click(of("#se-scale-guides"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("showScaleNoteGuides") == false; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-pitch-guide").empty(); }));

	// Quantize Pitches moves the sharp C to C sharp in D major, which has no C; the G stays.
	f.click(of("#se-scale-quantize"));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(61.0); }));
	CHECK(f.plays().at(1) == Approx(67.0));
	f.app.call("clip.resetPitchSegments", {{"clip", f.clip}, {"what", "pitch"}});
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.3).margin(0.05); }));

	// With the editor scale on and Snap Pitch Editing off, a drag moves freely: C up a semitone goes to C sharp.
	f.click(of("#se-scale-root"));
	f.click(of("#se-scale-root-menu menuitem[scale-root=\"0\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("scale").at("root") == 0; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-scale-root") == "C"; }));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("snapPitchEditing") == false; }));
	f.click(of("#se-scale-quantize"));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.0); }));
	f.app.ui().drag(f.window, f.segment(0), f.segment(0, 1.0));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(61.0); }));

	// With Snap Pitch Editing on, the arrow keys go to the next pitch of the scale in their direction: Up from C
	// in C major goes to D, and Down comes back to C.
	f.click(of("#se-scale-snap"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("snapPitchEditing") == true; }));
	f.click(f.segment(0));
	REQUIRE(f.app.waitUntil(
		[&] { return f.has(".se-pitch-segment", "selected") && !f.has(".se-pitch-segment", "selected", 1); }));
	f.app.call("clip.resetPitchSegments", {{"clip", f.clip}, {"what", "pitch"}});
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.3).margin(0.05); }));
	f.click(of("#se-scale-quantize"));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.0); }));
	f.click(f.segment(0));
	REQUIRE(f.app.waitUntil(
		[&] { return f.has(".se-pitch-segment", "selected") && !f.has(".se-pitch-segment", "selected", 1); }));
	f.key("Up");
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(62.0); }));
	f.key("Down");
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.0); }));

	// Snap Pitch Editing snaps a drag to the scale: the G down one semitone goes to F, not F sharp.
	f.app.ui().drag(f.window, f.segment(1), f.segment(1, -1.0));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(1) == Approx(65.0); }));

	// The chord track is a scale too: its Chords mode holds a C chord's notes, and its arrow keys step from C to E
	// and back to C; Quantize Pitches follows it.
	f.app.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.app.call("chord.add", {{"position", 0}, {"scale", "D major"}});
	f.app.call("chord.setTrack", {{"automaticScales", false}});
	f.app.call("clip.resetPitchSegments", {{"clip", f.clip}, {"what", "pitch"}});
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.3).margin(0.05); }));
	f.click(of("#se-scale-use-chord"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json sample = f.app.call("sampleEditor.get");
			return sample.at("useChordTrack") == true && sample.at("useEditorScale") == false &&
				!f.has("#se-scale-use-editor", "checked");
		}));
	f.click(of("#se-scale-chord-mode"));
	f.click(of("#se-scale-chord-mode-menu menuitem[chord-track-mode=chords]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("chordTrackMode") == "chords"; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-scale-chord-mode") == "Chords"; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json guides = f.app.call("sampleEditor.get").at("scaleGuides");
			return guides.size() == 1 && guides.at(0).at("notes") == Json::array({0, 4, 7});
		}));
	f.click(f.segment(0));
	REQUIRE(f.app.waitUntil(
		[&] { return f.has(".se-pitch-segment", "selected") && !f.has(".se-pitch-segment", "selected", 1); }));
	f.click(of("#se-scale-quantize"));
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.0); }));
	f.click(f.segment(0));
	REQUIRE(f.app.waitUntil(
		[&] { return f.has(".se-pitch-segment", "selected") && !f.has(".se-pitch-segment", "selected", 1); }));
	f.key("Up");
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(64.0); }));
	f.key("Down");
	REQUIRE(f.app.waitUntil([&] { return f.plays().at(0) == Approx(60.0); }));
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("useChordTrack") == true);
}
