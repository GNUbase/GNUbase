// SPDX-License-Identifier: GPL-3.0-or-later
// The editors' Independent Track Loop in the engine (#719, docs/features/midi-editors.md): the view's fields, what the
// looped parts play, with and without the project's cycle, and Repeat Loop. tests/listeditor_ui_tests.cpp drives it in
// the app.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/midi/midivalues.h"
#include "engine/time/tempomap.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;
	constexpr int64_t g_quarterSamples = 24000; // at 120 BPM and 48 kHz

	using Events = std::vector<std::pair<int64_t, int>>;

	// An instrument track with a part of two bars at the second bar: a note on each quarter, pitches 60 to 67. The
	// project is 16 seconds long, eight bars.
	struct Fixture
	{
		Fixture()
		{
			call("project.set", {{"length", 16.0}});
			track = call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
			part = addPart(g_bar, 2 * g_bar);
			Json notes = Json::array();
			for (int i = 0; i < 8; ++i)
				notes.push_back(
					{{"position", i * g_quarter}, {"length", g_quarter}, {"pitch", 60 + i}, {"velocity", 0.5}});
			call("note.add", {{"part", part}, {"notes", notes}});
			call("editor.open", {{"editor", "window"}, {"parts", {part}}});
		}

		uint64_t addPart(int64_t position, int64_t length)
		{
			return call("midiPart.add", {{"track", track}, {"position", position}, {"length", length}})
				.at("part")
				.at("id")
				.get<uint64_t>();
		}

		Json call(const std::string& command, Json parameters = Json::object())
		{
			const engine::Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, Json parameters)
		{
			const engine::Result result = client.call(command, std::move(parameters));
			INFO(command << " succeeded: " << result.value.dump());
			REQUIRE(!result.ok());
			return result.error;
		}

		Json set(Json parameters)
		{
			parameters["editor"] = "window";
			return call("editor.set", std::move(parameters));
		}

		// The notes that play from quarter to before, by start: the quarter in the project and the pitch.
		Events played(int64_t from = 0, int64_t before = 32)
		{
			Events notes;
			for (const engine::RenderNote& note : engine.renderSnapshots().acquire().channels.at(0).notes)
				if (note.start >= from * g_quarterSamples && note.start < before * g_quarterSamples)
					notes.emplace_back(note.start / g_quarterSamples, note.pitch);
			std::sort(notes.begin(), notes.end());
			return notes;
		}

		Json midiPart()
		{
			const Json project = call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
					return each;
			return nullptr;
		}

		engine::Engine engine;
		engine::Client client{engine};
		uint64_t track = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("an editor's track loop has a range, takes the active part's first and keeps start before end", "[unit]")
{
	Fixture f;
	const auto loop = [](const Json& view)
	{ return std::make_pair(view.at("trackLoopStart").get<int64_t>(), view.at("trackLoopEnd").get<int64_t>()); };
	using Range = std::pair<int64_t, int64_t>;
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("trackLoop") == false);
	const size_t steps = f.call("history.get").at("steps").size();
	Json view = f.set({{"trackLoop", true}});
	CHECK(view.at("trackLoop") == true);
	CHECK(loop(view) == Range{g_bar, 3 * g_bar});
	// One given alone that passes the other moves it along, the loop keeping its length.
	CHECK(loop(f.set({{"trackLoopEnd", 2 * g_bar}})) == Range{g_bar, 2 * g_bar});
	CHECK(loop(f.set({{"trackLoopStart", 2 * g_bar}})) == Range{2 * g_bar, 3 * g_bar});
	CHECK(loop(f.set({{"trackLoopEnd", g_bar}})) == Range{0, g_bar});
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"trackLoopStart", 100}, {"trackLoopEnd", 101}}),
		ContainsSubstring("the track loop must be at least"));
	CHECK(f.call("history.get").at("steps").size() == steps); // view state
}

TEST_CASE("a track loop repeats its part's events up to the project's length while its editor is open", "[unit]")
{
	Fixture f;
	const Events plain = f.played();
	REQUIRE(plain.size() == 8);
	// Another part of the track that no editor shows, in the fifth bar, plays as before.
	const uint64_t other = f.addPart(4 * g_bar, g_bar);
	f.call("note.add",
		{{"part", other}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 40}, {"velocity", 0.5}}}}});
	const auto end = [&f]
	{ return f.call("transport.locate", {{"target", "projectEnd"}}).at("position").get<int64_t>(); };
	const int64_t projectEnd = end();

	// Quarters 5 to 8, pitches 61 to 63: the first note of the part starts before the loop, the others come again.
	f.set({{"trackLoop", true}, {"trackLoopStart", 5 * g_quarter}, {"trackLoopEnd", 8 * g_quarter}});
	CHECK(f.played(0, 16) ==
		Events{{4, 60}, {5, 61}, {6, 62}, {7, 63}, {8, 61}, {9, 62}, {10, 63}, {11, 61}, {12, 62}, {13, 63}, {14, 61},
			{15, 62}});
	CHECK(f.played(16, 17) == Events{{16, 40}, {16, 63}});
	CHECK(f.played().back().first == 31); // the project's length, 32 quarters
	CHECK(f.played(32, 1000).empty());
	CHECK(end() == projectEnd); // the repeats don't make the project longer
	CHECK(f.call("project.get").at("midiParts").at(0).at("notes").size() == 8);

	// A note ends with the loop it plays in.
	f.set({{"trackLoopEnd", (13 * g_quarter) / 2}});
	for (const engine::RenderNote& note : f.engine.renderSnapshots().acquire().channels.at(0).notes)
		if (note.pitch == 62)
			CHECK(note.end - note.start == g_quarterSamples / 2);

	// The button, the pattern editor and closing the editor end it.
	f.set({{"trackLoop", false}});
	CHECK(f.played(0, 16) == plain);
	f.set({{"trackLoop", true}});
	CHECK(f.played(0, 16) != plain);
	f.call("editor.close", {{"editor", "window"}});
	CHECK(f.played(0, 16) == plain);
}

TEST_CASE("a track loop starts anew with the project's cycle", "[unit]")
{
	// Reference manual p. 1142: every time the cycle restarts, the independent track loop also restarts.
	Fixture f;
	f.set({{"trackLoop", true}, {"trackLoopStart", 4 * g_quarter}, {"trackLoopEnd", 7 * g_quarter}});
	const Events free{{8, 61}, {9, 62}, {10, 60}, {11, 61}, {12, 62}, {13, 60}};
	CHECK(f.played(8, 14) == free);
	f.call("transport.set", {{"left", 8 * g_quarterSamples}, {"right", 12 * g_quarterSamples}, {"cycle", true}});
	CHECK(f.played(4, 8) == Events{{4, 60}, {5, 61}, {6, 62}, {7, 60}});
	CHECK(f.played(8, 14) == Events{{8, 60}, {9, 61}, {10, 62}, {11, 60}, {12, 60}, {13, 61}});
	f.call("transport.set", {{"cycle", false}});
	CHECK(f.played(8, 14) == free);
}

TEST_CASE("each repeat of a track loop starts with the controller values that the loop starts with", "[unit]")
{
	Fixture f;
	const auto event = [](int64_t quarter, int number, int value) -> Json
	{ return {{"position", quarter * g_quarter}, {"number", number}, {"value", value / 127.0}}; };
	// In the part's quarters: CC 1 changes in the loop, from quarter 1 to 3, CC 7 only before it.
	f.call("controller.add",
		{{"part", f.part}, {"controllers", {event(0, 1, 10), event(2, 1, 20), event(0, 7, 30), event(5, 1, 99)}}});
	f.set({{"trackLoop", true}, {"trackLoopStart", 5 * g_quarter}, {"trackLoopEnd", 7 * g_quarter}});
	const auto controls = [&f](int number)
	{
		Events events;
		for (const engine::RenderController& each : f.engine.renderSnapshots().acquire().channels.at(0).controllers)
			if (each.number == number && each.position < 11 * g_quarterSamples)
				events.emplace_back(
					each.position / g_quarterSamples, static_cast<int>(engine::midi::controllerToMidi1(each.value)));
		std::sort(events.begin(), events.end());
		return events;
	};
	CHECK(controls(1) == Events{{4, 10}, {6, 20}, {7, 10}, {8, 20}, {9, 10}, {10, 20}});
	CHECK(controls(7) == Events{{4, 30}});
}

TEST_CASE("midi.repeatLoop fills a part up with the events of a loop", "[unit]")
{
	// Reference manual p. 1123: events after the loop are replaced.
	Fixture f;
	const Json before = f.midiPart();
	f.call("midi.repeatLoop", {{"parts", {f.part}}, {"start", 4 * g_quarter}, {"end", 7 * g_quarter}});
	Events notes;
	std::vector<uint64_t> ids;
	const Json filled = f.midiPart();
	for (const Json& note : filled.at("notes"))
	{
		notes.emplace_back(note.at("position").get<int64_t>() / g_quarter, note.at("pitch").get<int>());
		ids.push_back(note.at("id").get<uint64_t>());
	}
	std::sort(notes.begin(), notes.end());
	CHECK(notes == Events{{0, 60}, {1, 61}, {2, 62}, {3, 60}, {4, 61}, {5, 62}, {6, 60}, {7, 61}});
	CHECK(filled.at("length") == before.at("length"));
	CHECK(*std::max_element(ids.begin(), ids.end()) < 1000); // ids of the project's own
	f.call("history.undo");
	CHECK(f.midiPart() == before);
	CHECK_THAT(f.fails("midi.repeatLoop", {{"parts", {f.part}}, {"start", 4 * g_quarter}, {"end", 12 * g_quarter}}),
		ContainsSubstring("ends before the loop does"));
	CHECK_THAT(f.fails("midi.repeatLoop", {{"parts", {f.part}}, {"start", 0}, {"end", 0}}),
		ContainsSubstring("the loop must be at least"));
}
