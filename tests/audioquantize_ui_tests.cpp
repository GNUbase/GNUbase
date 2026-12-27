// SPDX-License-Identifier: GPL-3.0-or-later
// Audio quantizing in the app (#145, docs/features/audio-quantize.md), driven with ui::Automation as MCP's UI tools
// drive it: Edit > Quantize and Reset Quantize on the project window's selected audio events, the sample editor
// toolbar's quantize functions, Warp Quantize On/Off in the quantize panel and the toolbar, the panel's section for
// several audio tracks: the Hitpoint Tracks' priorities, Slice, Create, Crossfade, Nudge Crossfade and Open Crossfade
// Editor, and Create Groove Quantize Preset from an audio event.
// tests/audioquantize_tests.cpp checks the engine's side.
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/sampleeditor.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = 24000; // samples at 120 BPM and 48 kHz

	// Two linear audio tracks with an event each at the project start playing a bar of clicks a little off the
	// quarters, with hitpoints at the clicks: the second track's a little later.
	struct Fixture
	{
		Fixture() : display(app.appUi().showProject()) { build(); }

		// The tracks, clips and events, in a new project too: ids start at 1 again in every project.
		void build()
		{
			tracks.clear();
			clips.clear();
			events.clear();
			test::Audio audio;
			audio.samples.assign(4 * g_quarter, 0.0F);
			for (const int64_t click : {1000, 25000, 47000, 73000})
				for (int64_t i = 0; i < 240; ++i)
					audio.samples[static_cast<size_t>(click + i)] = 0.5F;
			test::writeWav(file, audio);
			const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
			for (int i = 0; i < 2; ++i)
			{
				const auto track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}})
									   .at("track")
									   .at("id")
									   .get<uint64_t>();
				const auto clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
				Json hitpoints = Json::array();
				for (const int64_t position : {1000, 25000, 47000, 73000})
					hitpoints.push_back(
						{{"position", position + (static_cast<int64_t>(i) * 100)}, {"peak", -6.0}, {"intensity", 1.0}});
				app.call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", hitpoints}});
				tracks.push_back(track);
				clips.push_back(clip);
				events.push_back(
					app.call("audioEvent.add",
						   {{"track", track}, {"clip", clip}, {"position", 2000}, {"offset", 0},
							   {"length", 4 * g_quarter}})
						.at("event")
						.at("id")
						.get<uint64_t>());
			}
			app.call("quantize.set", {{"preset", "1/4"}});
			REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 2; }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool shown(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found[0].at("visible").get<bool>();
		}

		bool hasClass(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json classes = found[0].value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		void click(const std::string& selector, int count = 1)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void menu(const std::string& command)
		{
			click("#menu-bar button[menu=edit-menu]");
			click("menuitem[command=\"" + command + "\"]");
		}

		void openPanel()
		{
			app.keys().run("window.quantizePanel", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([this] { return shown("#quantize-panel"); }));
		}

		void openAudioPartEditor(const std::vector<uint64_t>& parts)
		{
			display.select(parts);
			app.keys().run("audio.openPartEditor", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
		}

		void selectInEditor(const std::vector<uint64_t>& events)
		{
			app.call("editor.set", {{"editor", "window"}, {"eventSelection", events}});
			REQUIRE(app.waitUntil(
				[&]
				{
					return app.call("editor.get", {{"editor", "window"}})
							   .at("eventSelection")
							   .get<std::vector<uint64_t>>() == events;
				}));
		}

		Json project() { return app.call("project.get"); }

		// The positions of a track's events, sorted.
		std::vector<int64_t> positions(uint64_t track)
		{
			std::vector<int64_t> found;
			const Json all = project();
			for (const Json& event : all.at("audioEvents"))
				if (event.at("track") == track)
					found.push_back(event.at("position").get<int64_t>());
			std::sort(found.begin(), found.end());
			return found;
		}

		bool positionsAre(uint64_t track, const std::vector<int64_t>& expected)
		{
			return app.waitUntil([&] { return positions(track) == expected; });
		}

		Json settings() { return app.call("quantize.get").at("settings"); }

		static std::string priorityField(uint64_t track)
		{
			return "#quantize-hitpoint-tracks .quantize-priority[track=\"" + std::to_string(track) + "\"]";
		}

		// A priority field's value, -1 without one.
		double priority(const std::string& selector)
		{
			const Json fields = elements(selector);
			return fields.empty() ? -1.0 : std::stod(fields[0].at("attributes").at("value").get<std::string>());
		}

		void setPriority(uint64_t track, const std::string& value)
		{
			click(priorityField(track), 2);
			app.ui().key(std::nullopt, "Mod+A");
			app.ui().text(std::nullopt, value);
			app.ui().key(std::nullopt, "Enter");
			app.shell().step(std::chrono::milliseconds(0));
		}

		test::TempDir dir;
		std::filesystem::path file = dir.path() / "clicks.wav";
		test::UiApp app{{1024, 720}};
		ui::EventDisplay& display;
		std::vector<uint64_t> tracks;
		std::vector<uint64_t> clips;
		std::vector<uint64_t> events;
	};
}

TEST_CASE("Edit > Quantize and Reset Quantize quantize the selected audio events", "[ui]")
{
	Fixture f;
	CHECK(!f.app.keys().canRun("edit.quantize", f.app.main(), nullptr));
	f.display.select({f.events[0]});
	CHECK(f.app.keys().canRun("edit.quantize", f.app.main(), nullptr));
	CHECK(f.app.keys().canRun("edit.resetQuantize", f.app.main(), nullptr));
	// Audio events have no ends or lengths to quantize.
	CHECK(!f.app.keys().canRun("edit.quantizeEnds", f.app.main(), nullptr));
	f.menu("edit.quantize");
	CHECK(f.positionsAre(f.tracks[0], {0}));
	CHECK(f.positions(f.tracks[1]) == std::vector<int64_t>{2000});
	f.menu("edit.resetQuantize");
	CHECK(f.positionsAre(f.tracks[0], {2000}));
}

TEST_CASE("the sample editor's toolbar quantizes the event it edits", "[ui]")
{
	Fixture f;
	// Apply Quantize there quantizes the event it edits (reference manual p. 367).
	f.display.select({f.events[0]});
	f.app.keys().run("editor.openClose", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().sampleEditorWindow() != nullptr; }));
	const ui::WindowId window = f.app.appUi().sampleEditorWindowId();
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().sampleEditorWindow()->event() == f.events[0]; }));
	// The other track's event selected in the project window, so that quantizing the selection would show.
	f.display.select({f.events[1]});
	REQUIRE(f.app.waitUntil([&] { return f.display.selection() == std::vector<uint64_t>{f.events[1]}; }));
	REQUIRE(f.app.appUi().sampleEditorWindow()->event() == f.events[0]);
	const auto shown = [&](const std::string& selector)
	{
		const Json found = f.app.ui().dom(window, selector, 0).at("elements");
		return !found.empty() && found[0].at("visible").get<bool>();
	};
	REQUIRE(f.app.waitUntil([&] { return shown("#toolbar-quantize-apply"); }));
	CHECK(shown("#toolbar-quantize-presets"));
	CHECK(shown("#toolbar-quantize-soft"));
	CHECK(shown("#toolbar-quantize-panel"));
	f.app.ui().click(window, {"#toolbar-quantize-apply", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.positionsAre(f.tracks[0], {0}));
	CHECK(f.positions(f.tracks[1]) == std::vector<int64_t>{2000});
}

TEST_CASE("Warp Quantize On/Off in the quantize panel follows the settings, as the toolbar does", "[ui]")
{
	Fixture f;
	f.openPanel();
	CHECK(f.shown("#quantize-slice"));
	CHECK(f.hasClass("#quantize-create-markers", "hidden"));
	f.click("#quantize-warp");
	CHECK(f.app.waitUntil([&] { return f.settings().at("warpQuantize") == true; }));
	CHECK(f.app.waitUntil([&] { return f.hasClass("#quantize-warp", "checked"); }));
	CHECK(f.app.waitUntil([&] { return f.hasClass("#toolbar-quantize-warp", "checked"); }));
	CHECK(f.hasClass("#quantize-slice", "hidden"));
	CHECK(f.shown("#quantize-create-markers"));
	f.app.call("quantize.set", {{"settings", {{"warpQuantize", false}}}});
	CHECK(f.app.waitUntil([&] { return !f.hasClass("#quantize-warp", "checked"); }));
	CHECK(f.app.waitUntil([&] { return !f.hasClass("#toolbar-quantize-warp", "checked"); }));
}

TEST_CASE("the quantize panel slices, quantizes and crossfades several audio tracks", "[ui]")
{
	Fixture f;
	f.display.select({f.events[0], f.events[1]});
	f.openPanel();
	// Sliced at the hitpoints of both tracks, which are within the range of each other: the first one's.
	f.click("#quantize-slice");
	CHECK(f.positionsAre(f.tracks[0], {2000, 3000, 27000, 49000, 75000}));
	CHECK(f.positions(f.tracks[1]) == f.positions(f.tracks[0]));

	// Slicing selects every slice, so that Quantize and Crossfade go on with all of them.
	const size_t slices = f.project().at("audioEvents").size();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").size() == slices; }));
	REQUIRE(f.app.waitUntil([&] { return f.display.selection().size() == slices; }));
	// Quantized, both tracks' slices move alike: the first two to the bar's start.
	f.click("#quantize-apply");
	CHECK(f.positionsAre(f.tracks[0], {0, 0, 24000, 48000, 72000}));
	CHECK(f.positions(f.tracks[1]) == f.positions(f.tracks[0]));

	// Crossfade closes the gaps and crossfades each slice into the next, but for the two at the same place.
	f.click("#quantize-crossfade");
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json now = f.project();
			return std::count_if(now.at("audioEvents").begin(), now.at("audioEvents").end(),
					   [](const Json& event) { return event.at("crossfade").is_object(); }) == 6;
		}));

	// Nudge Crossfade Right moves every crossfaded slice's start a millisecond later, Left back again.
	const std::vector<int64_t> crossfaded = f.positions(f.tracks[0]);
	f.click("#quantize-nudge-right");
	CHECK(f.app.waitUntil([&] { return f.positions(f.tracks[0]) != crossfaded; }));
	const std::vector<int64_t> nudged = f.positions(f.tracks[0]);
	REQUIRE(nudged.size() == crossfaded.size());
	for (size_t i = 0; i < nudged.size(); ++i)
		CHECK((nudged[i] == crossfaded[i] || nudged[i] == crossfaded[i] + 48));
	f.click("#quantize-nudge-left");
	CHECK(f.positionsAre(f.tracks[0], crossfaded));

	// Open Crossfade Editor opens the editor of a selected slice's crossfade, and crossfades nothing itself.
	const Json before = f.project().at("audioEvents");
	f.click("#quantize-crossfade-editor");
	CHECK(f.app.waitUntil([&] { return f.shown("#crossfade-editor"); }));
	CHECK(f.project().at("audioEvents") == before);
}

TEST_CASE("Create Groove Quantize Preset makes a groove of the selected audio event's hitpoints", "[ui]")
{
	Fixture f;
	CHECK(!f.app.keys().canRun("edit.createGrooveQuantize", f.app.main(), nullptr));
	f.display.select({f.events[0]});
	CHECK(f.app.keys().canRun("edit.createGrooveQuantize", f.app.main(), nullptr));
	f.app.keys().run("edit.createGrooveQuantize", Json::object(), f.app.main(), nullptr);
	// A groove of the four hitpoints, which the project's settings then are.
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json groove = f.settings().at("groove");
			return groove.is_object() && groove.at("points").size() == 4;
		}));
	const Json presets = f.app.call("quantize.presets").at("presets");
	CHECK(std::any_of(presets.begin(), presets.end(),
		[&](const Json& preset) { return preset.at("name") == f.app.call("quantize.get").at("preset"); }));
}

TEST_CASE("the quantize panel's Hitpoint Tracks give each track's priority to Slice", "[ui]")
{
	Fixture f;
	f.openPanel();
	// The tracks of the selected events that have hitpoints, at priority 1.
	CHECK(f.elements("#quantize-hitpoint-tracks .quantize-priority").empty());
	f.display.select({f.events[0], f.events[1]});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 2; }));
	CHECK(f.priority("#quantize-hitpoint-tracks .quantize-priority") == 1.0);
	f.display.select({f.events[1]});
	CHECK(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 1; }));
	f.display.select({f.events[0], f.events[1]});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 2; }));

	// At priority 0 the first track's hitpoints don't count: the second track's, 100 samples later, cut both.
	const std::string first = Fixture::priorityField(f.tracks[0]);
	f.setPriority(f.tracks[0], "0");
	f.click("#quantize-slice");
	CHECK(f.positionsAre(f.tracks[0], {2000, 3100, 27100, 49100, 75100}));
	CHECK(f.positions(f.tracks[1]) == f.positions(f.tracks[0]));
	// The slices are selected now, and the first track keeps its priority.
	CHECK(f.app.waitUntil([&] { return f.priority(first) == 0.0; }));
}

TEST_CASE("the Hitpoint Tracks' priorities go with Create too", "[ui]")
{
	Fixture f;
	f.display.select({f.events[0], f.events[1]});
	f.openPanel();
	f.click("#quantize-warp");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 2; }));
	// At priority 0 the first track's hitpoints don't count: both clips get markers at the second track's.
	f.setPriority(f.tracks[0], "0");
	f.click("#quantize-create-markers");
	const auto markers = [&f](size_t clip)
	{
		std::vector<int64_t> found;
		const Json all = f.project();
		for (const Json& each : all.at("clips"))
			if (each.at("id") == f.clips[clip])
				for (const Json& marker : each.at("warp").at("markers"))
					found.push_back(marker.at("position").get<int64_t>());
		return found;
	};
	CHECK(f.app.waitUntil([&] { return markers(0) == std::vector<int64_t>{1100, 25100, 47100, 73100}; }));
	CHECK(markers(1) == markers(0));
}

TEST_CASE("the Hitpoint Tracks' priorities don't outlive the project", "[ui]")
{
	Fixture f;
	f.display.select({f.events[0], f.events[1]});
	f.openPanel();
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 2; }));
	const uint64_t track = f.tracks[0];
	f.setPriority(track, "0");
	REQUIRE(f.app.waitUntil([&] { return f.priority(Fixture::priorityField(track)) == 0.0; }));

	// A new project's track of the same id starts at priority 1.
	f.app.call("project.new");
	// The old project's events have the new ones' ids: wait until they are gone and deselected (#2960).
	REQUIRE(f.app.waitUntil(
		[&] { return f.display.selection().empty() && f.display.project().at("audioEvents").empty(); }));
	f.build();
	REQUIRE(f.tracks[0] == track);
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").size() == 2; }));
	f.display.select({f.events[0], f.events[1]});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 2; }));
	CHECK(f.app.waitUntil([&] { return f.priority(Fixture::priorityField(track)) == 1.0; }));
}

TEST_CASE("a refused Slice in the quantize panel is logged", "[ui]")
{
	const test::TempDir folder;
	const std::filesystem::path file = folder.path() / "quantize.log";
	const logging::Session log(file);
	Fixture f;
	for (const uint64_t clip : f.clips)
		f.app.call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", Json::array()}});
	f.display.select(f.events);
	f.openPanel();
	f.click("#quantize-slice");
	REQUIRE(f.app.waitUntil(
		[&] { return test::readText(file).find("Slicing audio events failed:") != std::string::npos; }));
	CHECK(test::readText(file).find("the events have no hitpoints that count") != std::string::npos);
}

TEST_CASE("a refused Create Groove Quantize Preset from an audio event is logged", "[ui]")
{
	const test::TempDir folder;
	const std::filesystem::path file = folder.path() / "groove.log";
	const logging::Session log(file);
	Fixture f;
	f.app.call("clip.setHitpoints", {{"clip", f.clips[0]}, {"hitpoints", Json::array()}});
	f.display.select({f.events[0]});
	f.app.keys().run("edit.createGrooveQuantize", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil(
		[&] { return test::readText(file).find("Creating a groove quantize preset failed:") != std::string::npos; }));
	CHECK(test::readText(file).find("no hitpoints") != std::string::npos);
}

TEST_CASE("the quantize panel slices audio parts and quantizes and crossfades every slice in them", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> parts =
		f.app.call("event.toPart", {{"events", f.events}}).at("events").get<std::vector<uint64_t>>();
	REQUIRE(parts.size() == 2);
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioParts").size() == 2; }));
	f.display.select(parts);
	f.openPanel();
	f.click("#quantize-slice");
	CHECK(f.positionsAre(f.tracks[0], {2000, 3000, 27000, 49000, 75000}));
	CHECK(f.positions(f.tracks[1]) == f.positions(f.tracks[0]));

	// The parts stay selected, so that Quantize and Crossfade go on with every slice in them.
	const size_t slices = f.project().at("audioEvents").size();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").size() == slices; }));
	CHECK(f.app.waitUntil([&] { return f.display.selection() == parts; }));
	f.click("#quantize-apply");
	CHECK(f.positionsAre(f.tracks[0], {0, 0, 24000, 48000, 72000}));
	CHECK(f.positions(f.tracks[1]) == f.positions(f.tracks[0]));
	f.click("#quantize-crossfade");
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json now = f.project();
			return std::count_if(now.at("audioEvents").begin(), now.at("audioEvents").end(),
					   [](const Json& event) { return event.at("crossfade").is_object(); }) == 6;
		}));
}

TEST_CASE("the quantize panel creates warp markers on several audio tracks", "[ui]")
{
	Fixture f;
	f.display.select({f.events[0], f.events[1]});
	f.openPanel();
	f.click("#quantize-warp");
	f.click("#quantize-create-markers");
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json all = f.project();
			return std::all_of(all.at("clips").begin(), all.at("clips").end(),
				[](const Json& clip) { return clip.at("warp").at("markers").size() == 4; });
		}));
}

TEST_CASE("the quantize panel's Reset buttons undo Slice and Create", "[ui]")
{
	Fixture f;
	f.display.select({f.events[0], f.events[1]});
	f.openPanel();
	// Reset of the Slice Rules (reference manual p. 378) puts the slices back together.
	CHECK(f.shown("#quantize-slice-reset"));
	CHECK(f.hasClass("#quantize-markers-reset", "hidden"));
	f.click("#quantize-slice");
	CHECK(f.positionsAre(f.tracks[0], {2000, 3000, 27000, 49000, 75000}));
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").size() == 10; }));
	REQUIRE(f.app.waitUntil([&] { return f.display.selection().size() == 10; }));
	f.click("#quantize-apply");
	CHECK(f.positionsAre(f.tracks[0], {0, 0, 24000, 48000, 72000}));
	f.click("#quantize-slice-reset");
	CHECK(f.positionsAre(f.tracks[0], {2000}));
	CHECK(f.positionsAre(f.tracks[1], {2000}));

	// Reset of the Warp Marker Creation Rules (p. 380) removes the markers Create made.
	f.display.select({f.events[0], f.events[1]});
	f.click("#quantize-warp");
	CHECK(f.app.waitUntil([&] { return f.shown("#quantize-markers-reset"); }));
	CHECK(f.hasClass("#quantize-slice-reset", "hidden"));
	const auto markers = [&](size_t count)
	{
		return f.app.waitUntil(
			[&]
			{
				const Json all = f.project();
				return std::all_of(all.at("clips").begin(), all.at("clips").end(),
					[count](const Json& clip) { return clip.at("warp").at("markers").size() == count; });
			});
	};
	f.click("#quantize-create-markers");
	CHECK(markers(4));
	f.click("#quantize-markers-reset");
	CHECK(markers(0));
}

TEST_CASE("Edit > Quantize warp quantizes the selection range of an audio event", "[ui]")
{
	Fixture f;
	f.app.call("quantize.set", {{"settings", {{"warpQuantize", true}}}});
	// The range on the first track from the second click to the third (p. 370): only its marker moves.
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{12000, 60000, {f.tracks[0]}});
	CHECK(f.app.keys().canRun("edit.quantize", f.app.main(), nullptr));
	f.menu("edit.quantize");
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json clip = f.project().at("clips").at(0);
			return clip.at("id") == f.clips[0] && clip.at("warp").at("markers").size() == 4;
		}));
	const Json markers = f.project().at("clips").at(0).at("warp").at("markers");
	// At the range's start and end, in the event's clip, and the two hitpoints inside it.
	CHECK(markers.at(0) == Json{{"position", 10000}, {"target", 10000}});
	CHECK(markers.at(1).at("position") == 25000);
	CHECK(markers.at(2).at("position") == 47000);
	CHECK(markers.at(3) == Json{{"position", 58000}, {"target", 58000}});
	CHECK(f.project().at("clips").at(1).at("warp").at("markers").empty());
}

TEST_CASE("Edit > Quantize on a selection range with Warp Quantize off logs the refusal", "[ui]")
{
	const test::TempDir folder;
	const std::filesystem::path file = folder.path() / "quantize.log";
	const logging::Session log(file);
	Fixture f;
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{12000, 60000, {f.tracks[0]}});
	f.menu("edit.quantize");
	REQUIRE(f.app.waitUntil([&] { return test::readText(file).find("Quantize failed:") != std::string::npos; }));
	CHECK(test::readText(file).find("turn on settings.warpQuantize") != std::string::npos);
	CHECK(f.positions(f.tracks[0]) == std::vector<int64_t>{2000});
}

TEST_CASE("Create Groove Quantize Preset on a selection range takes the audio event it reaches", "[ui]")
{
	Fixture f;
	// Another event of the second track's clip, two quarters long, later than the one at 2000 samples and with a
	// higher id: a range over it only makes the groove of it, starting there with its three hitpoints, not of the
	// event at 2000 samples (#1672, #1723).
	f.app.call("audioEvent.add",
		{{"track", f.tracks[1]}, {"clip", f.clips[1]}, {"position", 200000}, {"offset", 0}, {"length", 2 * g_quarter}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").size() == 3; }));
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{190000, 260000, {f.tracks[1]}});
	f.app.keys().run("edit.createGrooveQuantize", Json::object(), f.app.main(), nullptr);
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json settings = f.settings();
			const Json groove = settings.value("groove", Json());
			return groove.is_object() && groove.at("points").size() == 3 &&
				settings.value("origin", int64_t{0}) == time::g_ticksPerQuarter * 200000 / g_quarter;
		}));
}

TEST_CASE("Edit > Reset Quantize with a selection range resets only the audio events it reaches", "[ui]")
{
	Fixture f;
	// A second event on the first track, after the range.
	const auto later = f.app
						   .call("audioEvent.add",
							   {{"track", f.tracks[0]}, {"clip", f.clips[0]}, {"position", 194000}, {"offset", 0},
								   {"length", g_quarter}})
						   .at("event")
						   .at("id")
						   .get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").size() == 3; }));
	f.display.select({f.events[0], later});
	f.menu("edit.quantize");
	CHECK(f.positionsAre(f.tracks[0], {0, 192000}));

	// The range reaches the first event only: Reset Quantize puts back that one, and the later one stays quantized.
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{12000, 60000, {f.tracks[0]}});
	f.menu("edit.resetQuantize");
	CHECK(f.positionsAre(f.tracks[0], {2000, 192000}));
	// A range that reaches no event leaves nothing to reset.
	f.display.setRange(ui::RangeSelection{120000, 150000, {f.tracks[0]}});
	CHECK(!f.app.keys().canRun("edit.resetQuantize", f.app.main(), nullptr));
}

TEST_CASE(
	"Edit > Reset Quantize with Group Editing resets the events of every track of the folder in the range", "[ui]")
{
	Fixture f;
	const auto folder = f.app.call("track.add", {{"type", "folder"}, {"tracks", {f.tracks[0], f.tracks[1]}}})
							.at("track")
							.at("id")
							.get<uint64_t>();
	f.app.call("track.set", {{"track", folder}, {"groupEditing", true}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("tracks").at(0).value("groupEditing", false); }));
	f.display.select({f.events[0], f.events[1]});
	f.menu("edit.quantize");
	CHECK(f.positionsAre(f.tracks[0], {0}));
	CHECK(f.positionsAre(f.tracks[1], {0}));
	// A range on the first track is on both (#1672).
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{12000, 60000, {f.tracks[0]}});
	f.menu("edit.resetQuantize");
	CHECK(f.positionsAre(f.tracks[0], {2000}));
	CHECK(f.positionsAre(f.tracks[1], {2000}));
}

TEST_CASE("the project window marks the cutting positions while the quantize panel is open", "[ui]")
{
	Fixture f;
	f.display.select({f.events[0], f.events[1]});
	f.openPanel();
	// Where Slice would cut (reference manual p. 378): the first track's hitpoints, the second's within the range.
	const std::vector<int64_t> cuts{3000, 27000, 49000, 75000};
	CHECK(f.app.waitUntil([&] { return f.display.cuttingPositions() == cuts; }));
	CHECK(f.app.waitUntil([&] { return f.elements(".event-display .cutting-position").size() == 4; }));
	// Zoomed out until they run together, the first stays, and each line that is far enough from it (#1668).
	f.display.zoomTo(0.0, 3600.0);
	CHECK(f.app.waitUntil([&] { return f.elements(".event-display .cutting-position").size() == 1; }));
	f.display.zoomTo(0.0, 4.0);
	CHECK(f.app.waitUntil([&] { return f.elements(".event-display .cutting-position").size() == 4; }));
	// With warp quantizing on, nothing is cut, and without a selection neither.
	f.click("#quantize-warp");
	CHECK(f.app.waitUntil([&] { return f.display.cuttingPositions().empty(); }));
	f.click("#quantize-warp");
	CHECK(f.app.waitUntil([&] { return f.display.cuttingPositions() == cuts; }));
	f.display.select({});
	CHECK(f.app.waitUntil([&] { return f.display.cuttingPositions().empty(); }));
	// Closing the panel takes them away.
	f.display.select({f.events[0], f.events[1]});
	REQUIRE(f.app.waitUntil([&] { return f.display.cuttingPositions() == cuts; }));
	f.app.appUi().docking().setTabHidden("quantize", true);
	CHECK(f.app.waitUntil([&] { return f.display.cuttingPositions().empty(); }));
}

TEST_CASE("Group Editing of a folder selects the events and ranges of its other tracks at the same place", "[ui]")
{
	Fixture f;
	// The two tracks in a folder, a third event on the second track elsewhere.
	const auto folder = f.app.call("track.add", {{"type", "folder"}, {"tracks", {f.tracks[0], f.tracks[1]}}})
							.at("track")
							.at("id")
							.get<uint64_t>();
	const auto elsewhere = f.app
							   .call("audioEvent.add",
								   {{"track", f.tracks[1]}, {"clip", f.clips[1]}, {"position", 120000}, {"offset", 0},
									   {"length", g_quarter}})
							   .at("event")
							   .at("id")
							   .get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").size() == 3; }));
	f.display.select({f.events[0]});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.events[0]});

	// The folder's Group Editing button in the track list (reference manual pp. 196, 274) turns it on.
	const std::string button = "#track-list listitem[value=\"" + std::to_string(folder) + "\"] [control=groupEditing]";
	f.click(button);
	CHECK(f.app.waitUntil([&] { return f.hasClass(button, "checked"); }));
	CHECK(f.app.call("project.get").at("tracks").at(0).at("groupEditing") == true);
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("tracks").at(0).value("groupEditing", false); }));

	// An event selected selects the one on the other track with the same start and end, not the one elsewhere.
	f.display.select({f.events[0]});
	std::vector<uint64_t> both{f.events[0], f.events[1]};
	std::sort(both.begin(), both.end());
	CHECK(f.display.selection() == both);
	f.display.select({elsewhere});
	CHECK(f.display.selection() == std::vector<uint64_t>{elsewhere});
	// A range on one track is on every track of the folder.
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{12000, 60000, {f.tracks[0]}});
	const std::optional<ui::RangeSelection> range = f.display.range();
	CHECK(range.value_or(ui::RangeSelection{}).tracks == std::vector<uint64_t>{f.tracks[0], f.tracks[1]});

	// Off again, selecting is as before.
	f.click(button);
	CHECK(f.app.waitUntil([&] { return !f.display.project().at("tracks").at(0).value("groupEditing", true); }));
	f.display.select({f.events[0]});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.events[0]});
}

TEST_CASE("the quantize panel's audio sections use the audio part editor's selection", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> parts =
		f.app.call("event.toPart", {{"events", f.events}}).at("events").get<std::vector<uint64_t>>();
	REQUIRE(parts.size() == 2);
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioParts").size() == 2; }));
	f.display.select(parts);
	f.openPanel();
	// The project window's selected parts: both tracks with hitpoints.
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 2; }));

	// The audio part editor's selected event is the second track's: its Hitpoint Tracks are the editor's, not the
	// project window's.
	f.openAudioPartEditor(parts);
	f.selectInEditor({f.events[1]});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 1; }));
	CHECK(f.elements(Fixture::priorityField(f.tracks[1])).size() == 1);
	CHECK(f.elements(Fixture::priorityField(f.tracks[0])).empty());
	// The cutting positions follow the editor's selection too: the second track's hitpoints.
	REQUIRE(f.app.waitUntil(
		[&] { return f.display.cuttingPositions() == std::vector<int64_t>{3100, 27100, 49100, 75100}; }));
	// An editor.changed that leaves the audio selection as it is doesn't ask for the cutting positions again.
	const auto cutsAsked = [&f]
	{
		const Json log = f.app.call("engine.commandLog").at("commands");
		return static_cast<size_t>(std::count_if(
			log.begin(), log.end(), [](const Json& each) { return each.at("command") == "quantize.slicePositions"; }));
	};
	const size_t cutsBefore = cutsAsked();
	f.app.call("editor.set", {{"editor", "window"}, {"snap", false}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(cutsAsked() == cutsBefore);

	// With nothing selected in the editor, the project window's selection counts again.
	f.selectInEditor(Json::array().get<std::vector<uint64_t>>());
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 2; }));
	f.selectInEditor({f.events[1]});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#quantize-hitpoint-tracks .quantize-priority").size() == 1; }));

	// Slice cuts the editor's selected event only.
	f.click("#quantize-slice");
	CHECK(f.positions(f.tracks[0]) == std::vector<int64_t>{2000});
	CHECK(f.positionsAre(f.tracks[1], {2000, 3100, 27100, 49100, 75100}));
	// Every slice is selected in the editor, so that Apply and Crossfade act on all of them.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.call("editor.get", {{"editor", "window"}}).at("eventSelection").size() == 5 &&
				f.app.ui().dom(f.app.appUi().editorWindowId(), ".ape-event.selected", 0).at("elements").size() == 5;
		}));
	f.click("#quantize-apply");
	CHECK(f.positionsAre(f.tracks[1], {0, 0, 24000, 48000, 72000}));
	CHECK(f.positions(f.tracks[0]) == std::vector<int64_t>{2000});
	f.click("#quantize-crossfade");
	const auto withCrossfade = [&f](uint64_t track)
	{
		const Json now = f.project();
		return std::count_if(now.at("audioEvents").begin(), now.at("audioEvents").end(),
			[&](const Json& event) { return event.at("track") == track && event.at("crossfade").is_object(); });
	};
	REQUIRE(f.app.waitUntil([&] { return withCrossfade(f.tracks[1]) > 0; }));
	CHECK(withCrossfade(f.tracks[0]) == 0);
	// Slice Reset puts the editor's sliced event back together, not the other track's event.
	f.click("#quantize-slice-reset");
	CHECK(f.positionsAre(f.tracks[1], {2000}));
	CHECK(f.positions(f.tracks[0]) == std::vector<int64_t>{2000});
	// Reset took the new slices out of the editor's selection and announced it, keeping the original event
	// selected: Slice cuts it again instead of sending the gone slices.
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("editor.get", {{"editor", "window"}}).at("eventSelection").size() == 1; }));
	f.click("#quantize-slice");
	CHECK(f.positionsAre(f.tracks[1], {2000, 3100, 27100, 49100, 75100}));
	CHECK(f.positions(f.tracks[0]) == std::vector<int64_t>{2000});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("editor.get", {{"editor", "window"}}).at("eventSelection").size() == 5; }));

	// Undoing the slices takes them out of the editor's selection too, and Slice cuts again.
	f.app.call("history.undo");
	CHECK(f.positionsAre(f.tracks[1], {2000}));
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("editor.get", {{"editor", "window"}}).at("eventSelection").size() == 1; }));
	f.click("#quantize-slice");
	CHECK(f.positionsAre(f.tracks[1], {2000, 3100, 27100, 49100, 75100}));
	CHECK(f.positions(f.tracks[0]) == std::vector<int64_t>{2000});
}

TEST_CASE("the quantize panel ignores the lower zone's editor while another tab hides it", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> parts =
		f.app.call("event.toPart", {{"events", f.events}}).at("events").get<std::vector<uint64_t>>();
	REQUIRE(parts.size() == 2);
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioParts").size() == 2; }));
	f.display.select(parts);
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.appUi().lowerZoneEditor() != nullptr &&
				f.app.call("editor.get", {{"editor", "lower"}}).at("content") == "audioPart" &&
				!f.elements("#lower-zone .ape-event").empty();
		}));
	// Keep the editor's parts when a part of the other track is selected in the project window.
	f.app.call("editor.set", {{"editor", "lower"}, {"keepContents", true}});
	f.app.call("editor.set", {{"editor", "lower"}, {"eventSelection", {f.events[1]}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.call("editor.get", {{"editor", "lower"}}).at("eventSelection") == Json::array({f.events[1]});
		}));
	uint64_t part0 = 0;
	for (const Json& part : f.display.project().at("audioParts"))
		if (part.at("track") == f.tracks[0])
			part0 = part.at("id").get<uint64_t>();
	REQUIRE(part0 != 0);
	f.display.select({part0});
	// The panel opens while the Editor tab shows: Hitpoint Tracks and cutting positions are the editor's, track 2's.
	f.openPanel();
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::priorityField(f.tracks[1])).size() == 1; }));
	CHECK(f.elements(Fixture::priorityField(f.tracks[0])).empty());
	const std::vector<int64_t> editorCuts{3100, 27100, 49100, 75100};
	const std::vector<int64_t> projectCuts{3000, 27000, 49000, 75000};
	REQUIRE(f.app.waitUntil([&] { return f.display.cuttingPositions() == editorCuts; }));

	// The Mixer's tab comes in front of the editor's: its selection no longer counts, the project window's does,
	// and the panel and cutting positions follow the tab.
	f.app.keys().run("window.lowerZoneMixer", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().docking().showing("mixer"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::priorityField(f.tracks[0])).size() == 1; }));
	CHECK(f.elements(Fixture::priorityField(f.tracks[1])).empty());
	REQUIRE(f.app.waitUntil([&] { return f.display.cuttingPositions() == projectCuts; }));
	// Going back to the Editor tab shows the editor's selection again, without an editor.changed.
	f.app.appUi().docking().open("editor");
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().docking().showing("editor"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::priorityField(f.tracks[1])).size() == 1; }));
	CHECK(f.elements(Fixture::priorityField(f.tracks[0])).empty());
	REQUIRE(f.app.waitUntil([&] { return f.display.cuttingPositions() == editorCuts; }));
	f.app.keys().run("window.lowerZoneMixer", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().docking().showing("mixer"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::priorityField(f.tracks[0])).size() == 1; }));
	CHECK(f.elements(Fixture::priorityField(f.tracks[1])).empty());
	f.click("#quantize-apply");
	CHECK(f.positionsAre(f.tracks[0], {0}));
	CHECK(f.positions(f.tracks[1]) == std::vector<int64_t>{2000});
	f.click("#quantize-slice");
	CHECK(f.positionsAre(f.tracks[0], {0, 1000, 25000, 47000, 73000}));
	CHECK(f.positions(f.tracks[1]) == std::vector<int64_t>{2000});
}

TEST_CASE("the quantize panel creates and removes warp markers for the audio part editor's selection", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> parts =
		f.app.call("event.toPart", {{"events", f.events}}).at("events").get<std::vector<uint64_t>>();
	REQUIRE(parts.size() == 2);
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioParts").size() == 2; }));
	f.openAudioPartEditor(parts);
	f.selectInEditor({f.events[1]});
	f.openPanel();
	f.click("#quantize-warp");
	REQUIRE(f.app.waitUntil([&] { return f.shown("#quantize-create-markers"); }));
	const auto markers = [&f](size_t clip)
	{
		std::vector<int64_t> found;
		const Json all = f.project();
		for (const Json& each : all.at("clips"))
			if (each.at("id") == f.clips[clip])
				for (const Json& marker : each.at("warp").at("markers"))
					found.push_back(marker.at("position").get<int64_t>());
		return found;
	};
	// Create follows the editor's selection, not the project window's selected parts: the second track's clip only.
	f.click("#quantize-create-markers");
	CHECK(f.app.waitUntil([&] { return markers(1).size() == 4; }));
	CHECK(markers(0).empty());

	// Reset removes the markers of the editor's selected events only; the first clip's stay.
	f.app.call("quantize.createWarpMarkers", {{"events", {f.events[0]}}});
	REQUIRE(f.app.waitUntil([&] { return markers(0).size() == 4; }));
	f.click("#quantize-markers-reset");
	CHECK(f.app.waitUntil([&] { return markers(1).empty(); }));
	CHECK(markers(0).size() == 4);
}
