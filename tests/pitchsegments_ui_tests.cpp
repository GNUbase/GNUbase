// SPDX-License-Identifier: GPL-3.0-or-later
// The sample editor's Pitch section and its gestures (#183, docs/features/pitch-editing.md), driven with ui::Automation
// as MCP's UI tools drive them. tests/pitchsegments_tests.cpp checks the engine's side.
#include "testutils/singing.h"
#include "ui/sampleeditor.h"
#include "uiapp.h"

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

		// The pitches that the segments play.
		std::vector<double> plays()
		{
			std::vector<double> pitches;
			const Json got = app.call("clip.getPitchSegments", {{"clip", clip}});
			for (const Json& each : got.at("segments"))
				pitches.push_back(each.at("pitch").get<double>() + each.at("shift").get<double>());
			return pitches;
		}

		void editPitch()
		{
			click(of("#se-edit-pitch"));
			REQUIRE(has("#se-edit-pitch", "checked"));
			REQUIRE(app.waitUntil([&] { return elements(".se-pitch-segment").size() == 2; }));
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

	// A drag goes to semitones, with Shift freely, and only the segment pressed goes.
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
