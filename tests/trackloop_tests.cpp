// SPDX-License-Identifier: GPL-3.0-or-later
// The editors' Independent Track Loop in the engine (#719, docs/features/midi-editors.md): the view's fields, what the
// looped parts play, with and without the project's cycle, and Repeat Loop. tests/listeditor_ui_tests.cpp drives it in
// the app.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/midi/midivalues.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <tuple>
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

		// The control changes that play before quarter 12, in the order they play: the quarter in the project, the
		// controller and the MIDI 1.0 value.
		std::vector<std::tuple<int64_t, int, int>> controls()
		{
			std::vector<std::tuple<int64_t, int, int>> events;
			for (const engine::RenderController& each : engine.renderSnapshots().acquire().channels.at(0).controllers)
				if (each.position < 12 * g_quarterSamples)
					events.emplace_back(each.position / g_quarterSamples, each.number,
						static_cast<int>(engine::midi::controllerToMidi1(each.value)));
			return events;
		}

		// The part's controller events in the order they play: by position, then id.
		std::vector<Json> stored()
		{
			const Json events = midiPart().at("controllers");
			std::vector<Json> sorted(events.begin(), events.end());
			std::sort(sorted.begin(), sorted.end(),
				[](const Json& a, const Json& b)
				{
					return std::make_pair(a.at("position").get<int64_t>(), a.at("id").get<uint64_t>()) <
						std::make_pair(b.at("position").get<int64_t>(), b.at("id").get<uint64_t>());
				});
			return sorted;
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

	// A control change at a quarter of its part.
	Json control(int64_t quarter, int number, int value)
	{
		return {{"position", quarter * g_quarter}, {"number", number}, {"value", value / 127.0}};
	}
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

TEST_CASE("a track loop follows a cycle that moves without a transport command", "[unit]")
{
	const test::TempDir dir;
	const Json loop = {{"trackLoop", true}, {"trackLoopStart", 4 * g_quarter}, {"trackLoopEnd", 7 * g_quarter}};
	Fixture f;
	f.call("transport.set", {{"left", 8 * g_quarterSamples}, {"right", 12 * g_quarterSamples}, {"cycle", true}});
	SECTION("with a new tempo, which keeps the locators at their musical positions")
	{
		f.set(loop);
		f.call("project.set", {{"tempo", 60.0}});
		// Each quarter is two at 120 BPM long.
		CHECK(f.played(16, 28) == Events{{16, 60}, {18, 61}, {20, 62}, {22, 60}, {24, 60}, {26, 61}});
	}
	SECTION("with another project, which brings its own")
	{
		const std::string file = (dir.path() / "cycle.dawproject").u8string();
		f.call("project.save", {{"path", file}});
		f.call("project.new");
		f.call("transport.set", {{"cycle", false}});
		f.call("project.load", {{"path", file}});
		f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
		f.set(loop);
		CHECK(f.played(8, 14) == Events{{8, 60}, {9, 61}, {10, 62}, {11, 60}, {12, 60}, {13, 61}});
	}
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

TEST_CASE("the repeats of a loop keep the order of the events at one position", "[unit]")
{
	Fixture f;
	// CC 1 is 5 before the loop. In it, at one position, an RPN's number and its data, then two values of CC 1.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{control(0, 1, 5), control(2, 101, 0), control(2, 100, 2), control(2, 6, 64), control(2, 1, 40),
					control(2, 1, 80)}}});
	using Controls = std::vector<std::tuple<int64_t, int, int>>;

	SECTION("as they play")
	{
		// The part starts at quarter 4: its quarters 1 to 3.
		f.set({{"trackLoop", true}, {"trackLoopStart", 5 * g_quarter}, {"trackLoopEnd", 7 * g_quarter}});
		Controls expected{{4, 1, 5}};
		for (const int64_t at : {6, 8, 10})
		{
			if (at > 6)
				expected.emplace_back(at - 1, 1, 5);
			for (const auto& [number, value] : {std::pair{101, 0}, {100, 2}, {6, 64}, {1, 40}, {1, 80}})
				expected.emplace_back(at, number, value);
		}
		expected.emplace_back(11, 1, 5);
		CHECK(f.controls() == expected);
	}
	SECTION("as Repeat Loop writes them")
	{
		f.call("midi.repeatLoop", {{"parts", {f.part}}, {"start", 5 * g_quarter}, {"end", 7 * g_quarter}});
		std::vector<std::pair<int64_t, int>> numbers;
		std::vector<double> values;
		for (const Json& event : f.stored())
			if (event.at("position").get<int64_t>() >= 3 * g_quarter &&
				event.at("position").get<int64_t>() < 5 * g_quarter)
			{
				numbers.emplace_back(event.at("position").get<int64_t>() / g_quarter, event.at("number").get<int>());
				values.push_back(event.at("value").get<double>());
			}
		CHECK(numbers == std::vector<std::pair<int64_t, int>>{{3, 1}, {4, 101}, {4, 100}, {4, 6}, {4, 1}, {4, 1}});
		REQUIRE(values.size() == 6);
		CHECK(values[4] < values[5]);
	}
}

TEST_CASE("a loop's repeats start only with what stays in effect and isn't set anew there", "[unit]")
{
	Fixture f;
	const auto at = [](int64_t quarter, const std::string& type, Json fields)
	{
		fields["position"] = quarter * g_quarter;
		fields["type"] = type;
		return fields;
	};
	const auto repeated = [&f] // the part's quarters 1 to 3
	{ f.call("midi.repeatLoop", {{"parts", {f.part}}, {"start", 5 * g_quarter}, {"end", 7 * g_quarter}}); };
	// The quarters of the part's events, with what a field of them has.
	const auto written = [&f](const std::string& field)
	{
		std::vector<std::pair<int64_t, Json>> events;
		for (const Json& event : f.stored())
			events.emplace_back(event.at("position").get<int64_t>() / g_quarter, event.value(field, Json()));
		return events;
	};
	using Written = std::vector<std::pair<int64_t, Json>>;

	SECTION("a SysEx message")
	{
		const Json before = {0xF0, 1, 0xF7};
		const Json inside = {0xF0, 2, 0xF7};
		f.call("controller.add",
			{{"part", f.part},
				{"controllers", {at(0, "sysEx", {{"data", before}}), at(2, "sysEx", {{"data", inside}})}}});
		f.set({{"trackLoop", true}, {"trackLoopStart", 5 * g_quarter}, {"trackLoopEnd", 7 * g_quarter}});
		std::vector<std::pair<int64_t, int>> messages;
		for (const engine::RenderController& each : f.engine.renderSnapshots().acquire().channels.at(0).controllers)
			if (each.position < 12 * g_quarterSamples)
				messages.emplace_back(each.position / g_quarterSamples, each.data.at(1));
		CHECK(messages == std::vector<std::pair<int64_t, int>>{{4, 1}, {6, 2}, {8, 2}, {10, 2}});
		repeated();
		CHECK(written("data") == Written{{0, before}, {2, inside}, {4, inside}, {6, inside}});
	}
	SECTION("a lyric")
	{
		f.call("controller.add",
			{{"part", f.part},
				{"controllers", {at(0, "lyrics", {{"text", "la"}}), at(2, "lyrics", {{"text", "li"}})}}});
		repeated();
		CHECK(written("text") == Written{{0, "la"}, {2, "li"}, {4, "li"}, {6, "li"}});
	}
	SECTION("the last direction of each name, and the last symbol")
	{
		const Json arco = {{"articulation", "Arco"}};
		const Json pizzicato = {{"articulation", "Pizzicato"}};
		f.call("controller.add",
			{{"part", f.part},
				{"controllers",
					{at(0, "articulation", pizzicato), at(0, "articulation", arco), at(0, "articulation", pizzicato),
						at(2, "articulation", arco)}}});
		repeated();
		CHECK(written("articulation") ==
			Written{{0, "Pizzicato"}, {0, "Arco"}, {0, "Pizzicato"}, {2, "Arco"}, {3, "Arco"}, {3, "Pizzicato"},
				{4, "Arco"}, {5, "Arco"}, {5, "Pizzicato"}, {6, "Arco"}, {7, "Arco"}, {7, "Pizzicato"}});
	}
	SECTION("a dynamics symbol")
	{
		f.call("controller.add",
			{{"part", f.part},
				{"controllers", {at(0, "dynamics", {{"dynamics", "p"}}), at(2, "dynamics", {{"dynamics", "f"}})}}});
		repeated();
		CHECK(written("dynamics") == Written{{0, "p"}, {2, "f"}, {3, "p"}, {4, "f"}, {5, "p"}, {6, "f"}, {7, "p"}});
	}
	SECTION("not a controller whose own event lies at the loop's start, even a ramp's end")
	{
		Json ramp = control(1, 1, 100);
		ramp["curve"] = "ramp";
		f.call("controller.add", {{"part", f.part}, {"controllers", {control(0, 1, 0), ramp, control(2, 1, 50)}}});
		repeated();
		const Json step; // not written
		CHECK(written("curve") ==
			Written{{0, step}, {1, "ramp"}, {2, step}, {3, step}, {4, step}, {5, step}, {6, step}, {7, step}});
	}
}

TEST_CASE("a release phase ends with the loop, and with the part", "[unit]")
{
	Fixture f;
	constexpr int64_t eighth = g_quarter / 2;
	const auto note = [](int64_t quarter, int64_t quarters, const std::vector<int64_t>& eighths)
	{
		Json points = Json::array();
		for (const int64_t at : eighths)
			points.push_back({{"type", "volume"}, {"position", at * eighth}, {"value", 0.5}});
		return Json{{"position", quarter * g_quarter}, {"length", quarters * g_quarter}, {"pitch", 72},
			{"velocity", 0.5}, {"releaseLength", 2 * g_quarter}, {"expressions", points}};
	};
	// The project's eighths where expression plays, up to quarter 14.
	const auto expressed = [&f]
	{
		std::vector<int64_t> eighths;
		for (const engine::RenderExpression& each : f.engine.renderSnapshots().acquire().channels.at(0).expressions)
			if (each.position < 14 * g_quarterSamples)
				eighths.push_back(each.position / (g_quarterSamples / 2));
		std::sort(eighths.begin(), eighths.end());
		return eighths;
	};

	SECTION("a note that the loop's end cuts has none")
	{
		f.call("note.add", {{"part", f.part}, {"notes", {note(2, 2, {1, 3})}}});
		f.set({{"trackLoop", true}, {"trackLoopStart", 5 * g_quarter}, {"trackLoopEnd", 7 * g_quarter}});
		CHECK(expressed() == std::vector<int64_t>{13, 17, 21, 25});
	}
	SECTION("a note that ends in the loop has it up to the loop's end")
	{
		f.call("note.add", {{"part", f.part}, {"notes", {note(1, 1, {3, 5})}}});
		f.set({{"trackLoop", true}, {"trackLoopStart", 5 * g_quarter}, {"trackLoopEnd", 7 * g_quarter}});
		CHECK(expressed() == std::vector<int64_t>{13, 17, 21, 25});
	}
	SECTION("the part's end comes before the loop's")
	{
		f.call("note.add", {{"part", f.part}, {"notes", {note(7, 1, {1, 3})}}});
		f.set({{"trackLoop", true}, {"trackLoopStart", 10 * g_quarter}, {"trackLoopEnd", 14 * g_quarter}});
		CHECK(expressed() == std::vector<int64_t>{23});
	}
}

TEST_CASE("the key switches of a track loop's repeats don't move the project's end", "[unit]")
{
	Fixture f;
	const Json map = f.call("articulationMap.add",
		{{"name", "Strings"}, {"groups", {"Length"}},
			{"articulations", {{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Arco"}, {"outputs", {{{"status", "note"}, {"data1", 24}, {"data2", 100}}}}},
					{{"name", "Staccato"}, {"articulations", {"Staccato"}},
						{"outputs",
							{{{"status", "note"}, {"data1", 25}, {"data2", 100}},
								{{"status", "controller"}, {"data1", 32}, {"data2", 64}}}}}}}});
	f.call("track.set", {{"track", f.track}, {"articulationMap", map.at("map").at("id")}});
	const Json second = f.midiPart().at("notes").at(1).at("id");
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", second}, {"articulations", {"Staccato"}}}}}});
	const auto end = [&f]
	{ return f.call("transport.locate", {{"target", "projectEnd"}}).at("position").get<int64_t>(); };
	const int64_t projectEnd = end();
	CHECK(projectEnd == 12 * g_quarterSamples);

	f.set({{"trackLoop", true}, {"trackLoopStart", g_bar}, {"trackLoopEnd", 3 * g_bar}});
	const engine::RenderChannel channel = f.engine.renderSnapshots().acquire().channels.at(0);
	CHECK(std::any_of(channel.notes.begin(), channel.notes.end(),
		[&](const engine::RenderNote& note) { return note.keySwitch && note.start > projectEnd; }));
	CHECK(std::any_of(channel.controllers.begin(), channel.controllers.end(),
		[&](const engine::RenderController& each) { return each.position > projectEnd; }));
	CHECK(end() == projectEnd);
}

TEST_CASE("a track loop repeats no further than the longest project, wherever the right locator is", "[unit]")
{
	Fixture f;
	f.set({{"trackLoop", true}, {"trackLoopStart", g_bar}, {"trackLoopEnd", 3 * g_bar}});
	f.call("transport.set", {{"left", 0}, {"right", time::g_maxPosition}, {"cycle", true}});
	const engine::RenderChannel channel = f.engine.renderSnapshots().acquire().channels.at(0);
	REQUIRE(!channel.notes.empty());
	const auto longest = static_cast<int64_t>(engine::g_maxProjectLength * 48000.0);
	CHECK(channel.notes.back().start < longest);
	CHECK(channel.notes.back().start >= longest - g_quarterSamples);
}

TEST_CASE("Reset Quantize puts what Repeat Loop wrote back where it came from in each repeat", "[unit]")
{
	Fixture f;
	const Json notes = f.midiPart().at("notes");
	const int64_t late = g_quarter / 8;
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", notes.at(0).at("id")}, {"position", late}}}}});
	f.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 2 * late}, {"number", 1}, {"value", 0.5}}}}});
	f.call("quantize.apply", {{"part", f.part}, {"settings", {{"grid", "1/4"}, {"moveControllers", true}}}});
	REQUIRE(f.midiPart().at("notes").at(0).at("position") == 0);
	REQUIRE(f.stored().at(0).at("position") == late);

	f.call("midi.repeatLoop", {{"parts", {f.part}}, {"start", g_bar}, {"end", g_bar + (2 * g_quarter)}});
	f.call("quantize.reset", {{"part", f.part}});
	std::vector<int64_t> positions;
	const Json part = f.midiPart();
	for (const Json& note : part.at("notes"))
		if (note.at("pitch") == 60)
			positions.push_back(note.at("position").get<int64_t>());
	std::sort(positions.begin(), positions.end());
	CHECK(positions ==
		std::vector<int64_t>{late, (2 * g_quarter) + late, (4 * g_quarter) + late, (6 * g_quarter) + late});
	positions.clear();
	for (const Json& event : f.stored())
		positions.push_back(event.at("position").get<int64_t>());
	CHECK(positions ==
		std::vector<int64_t>{
			2 * late, (2 * g_quarter) + (2 * late), (4 * g_quarter) + (2 * late), (6 * g_quarter) + (2 * late)});
}

TEST_CASE("Repeat Loop leaves pattern events as they are, and says so", "[unit]")
{
	Fixture f;
	const Json pattern = f.call("pattern.add", {{"track", f.track}}).at("pattern").at("id");
	f.call("controller.add", {{"part", f.part}, {"controllers", {control(0, 1, 5)}}});
	f.call("midiPart.set", {{"part", f.part}, {"pattern", pattern}});
	const Json before = f.midiPart();
	const Json result = f.call("midi.repeatLoop", {{"parts", {f.part}}, {"start", g_bar}, {"end", 2 * g_bar}});
	CHECK(result.at("parts").empty());
	CHECK(f.midiPart() == before);
	for (const engine::CommandInfo& command : f.engine.commands())
		if (command.name == "midi.repeatLoop")
			CHECK_THAT(command.description, ContainsSubstring("stay as they are"));
}

namespace
{
	constexpr int64_t g_audioSecond = 48000;

	// An audio part on a linear audio track, with its events and a project lasting four seconds.
	struct AudioFixture
	{
		AudioFixture()
		{
			call("project.set", {{"length", 4.0}});
			track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
			const Json media = call("media.add",
				{{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 10 * g_audioSecond}})
								   .at("media");
			clip = call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
			part = call("audioPart.add", {{"track", track}, {"position", 0}, {"length", 2 * g_audioSecond}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
		}

		uint64_t addEvent(int64_t position, int64_t offset, int64_t length, bool inPart = true)
		{
			Json parameters = {
				{"track", track}, {"clip", clip}, {"position", position}, {"offset", offset}, {"length", length}};
			if (inPart)
				parameters["part"] = part;
			return call("audioEvent.add", parameters).at("event").at("id").get<uint64_t>();
		}

		Json call(const std::string& command, Json parameters = Json::object())
		{
			const engine::Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		Json set(Json parameters)
		{
			parameters["editor"] = "window";
			return call("editor.set", std::move(parameters));
		}

		// The audio events that play, by start: where they start and in which clip frame.
		std::vector<std::pair<int64_t, int64_t>> played()
		{
			std::vector<std::pair<int64_t, int64_t>> events;
			for (const engine::RenderAudioEvent& event : engine.renderSnapshots().acquire().channels.at(0).audioEvents)
				events.emplace_back(event.start, event.offset);
			std::sort(events.begin(), events.end());
			return events;
		}

		engine::Engine engine;
		engine::Client client{engine};
		uint64_t track = 0;
		uint64_t clip = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("the audio part editor's track loop takes the active audio part's range", "[unit]")
{
	// Reference manual p. 697: the audio part editor has the loop in its toolbar too, and turning it on without a
	// range takes the active part's, as the MIDI editors do (p. 1142).
	AudioFixture f;
	const uint64_t part = f.call("audioPart.add", {{"track", f.track}, {"position", 48000}, {"length", 96000}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	f.call("editor.open", {{"editor", "window"}, {"parts", {part}}});
	const Json view = f.set({{"trackLoop", true}});
	CHECK(view.at("content") == "audioPart");
	CHECK(view.at("trackLoop") == true);
	CHECK(view.at("trackLoopStart") == 2 * g_quarter); // 48000 samples: one second, two quarters at 120 BPM
	CHECK(view.at("trackLoopEnd") == 6 * g_quarter);   // 144000 samples: three seconds
}

TEST_CASE("a track loop repeats an audio part's events up to the project's length while its editor is open", "[unit]")
{
	// Reference manual pp. 697, 1142: the events of the looped part repeat from the loop's start to its end, up to
	// the project's length, while the part hides what lies after the loop and other parts play as before.
	AudioFixture f;
	const uint64_t inLoop = f.addEvent(0, 0, 24000);
	const uint64_t after = f.addEvent(48000, 96000, 12000);
	const uint64_t inside = f.addEvent(3 * g_audioSecond, 48000, 12000, false);
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	CHECK(f.played() == std::vector<std::pair<int64_t, int64_t>>{{0, 0}, {48000, 96000}, {3 * g_audioSecond, 48000}});
	const auto projectEnd = [&f]
	{ return f.call("transport.locate", {{"target", "projectEnd"}}).at("position").get<int64_t>(); };
	const int64_t plainEnd = projectEnd();
	CHECK(plainEnd == (3 * g_audioSecond) + 12000); // the last event ends at 3.25 s
	f.set({{"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", g_quarter}});
	std::vector<std::pair<int64_t, int64_t>> expected;
	for (int64_t start = 0; start < 4 * g_audioSecond; start += 24000)
		expected.emplace_back(start, 0);
	expected.emplace_back(3 * g_audioSecond, 48000);
	std::sort(expected.begin(), expected.end());
	CHECK(f.played() == expected);
	// The project keeps the events as they are, and the repeats don't make it longer.
	const Json project = f.call("project.get");
	CHECK(project.at("audioEvents").size() == 3);
	CHECK(projectEnd() == plainEnd);
	// The repeats are the event's audio, each the event's own length.
	for (const engine::RenderAudioEvent& event : f.engine.renderSnapshots().acquire().channels.at(0).audioEvents)
		if (event.offset == 0)
			CHECK(event.length == 24000);
	// Turning the loop off and closing the editor put back what plays.
	f.set({{"trackLoop", false}});
	CHECK(f.played() == std::vector<std::pair<int64_t, int64_t>>{{0, 0}, {48000, 96000}, {3 * g_audioSecond, 48000}});
	f.set({{"trackLoop", true}});
	CHECK(f.played() == expected);
	f.call("editor.close", {{"editor", "window"}});
	CHECK(f.played() == std::vector<std::pair<int64_t, int64_t>>{{0, 0}, {48000, 96000}, {3 * g_audioSecond, 48000}});
	CHECK(inLoop != 0);
	CHECK(after != 0);
	CHECK(inside != 0);
}

TEST_CASE("a track loop of an audio part starts anew with the project's cycle", "[unit]")
{
	// Reference manual p. 1142: every time the cycle restarts, the independent track loop starts anew too.
	AudioFixture f;
	f.addEvent(0, 0, 24000);
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	f.set({{"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", g_quarter}});
	// The cycle starts half way through a repeat, and the loop repeats whole from there on.
	f.call("transport.set", {{"left", 36000}, {"right", 60000}, {"cycle", true}});
	std::vector<std::pair<int64_t, int64_t>> expected = {
		{0, 0}, {24000, 0}, {36000, 0}, {60000, 0}, {84000, 0}, {108000, 0}, {132000, 0}, {156000, 0}, {180000, 0}};
	CHECK(f.played() == expected);
	// The repeat the cycle cut short ends at its start.
	std::vector<std::pair<int64_t, int64_t>> lengths;
	for (const engine::RenderAudioEvent& event : f.engine.renderSnapshots().acquire().channels.at(0).audioEvents)
		lengths.emplace_back(event.start, event.length);
	std::sort(lengths.begin(), lengths.end());
	REQUIRE(lengths.size() == 9);
	CHECK(lengths.at(1).first == 24000);
	CHECK(lengths.at(1).second == 12000);
	f.call("transport.set", {{"cycle", false}});
	CHECK(f.played().size() == 8);
}

TEST_CASE("an audio track loop cuts its pieces as an audio part does", "[unit]")
{
	AudioFixture f;
	// The part ends at 0.5 s and cuts the event, which lasts 1 s, there.
	f.call("event.resize", {{"events", {f.part}}, {"edge", "end"}, {"delta", -3 * g_audioSecond / 2}});
	f.addEvent(0, 0, g_audioSecond);
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	f.set({{"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", g_quarter}});
	const engine::RenderChannel channel = f.engine.renderSnapshots().acquire().channels.at(0);
	REQUIRE(channel.audioEvents.size() == 8); // 4 s in pieces of 0.5 s
	for (const engine::RenderAudioEvent& event : channel.audioEvents)
	{
		CHECK(event.length == 24000);
		CHECK(event.cutStart == 0);
		CHECK(event.cutEnd == 24000);
		CHECK(event.partEnd == event.start + 24000);
	}
}

TEST_CASE("an audio track loop keeps an event's long fade in and cuts where the loop starts", "[unit]")
{
	AudioFixture f;
	const uint64_t event = f.addEvent(0, 0, g_audioSecond);
	f.call("audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", g_audioSecond}}}});
	f.call("project.set", {{"length", 2.25}});
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	// The loop lies inside the fade in, from 0.25 s to 0.75 s.
	f.set({{"trackLoop", true}, {"trackLoopStart", g_quarter / 2}, {"trackLoopEnd", 3 * g_quarter / 2}});
	const engine::RenderChannel channel = f.engine.renderSnapshots().acquire().channels.at(0);
	REQUIRE(channel.audioEvents.size() == 5);
	int looped = 0;
	for (const engine::RenderAudioEvent& piece : channel.audioEvents)
	{
		if (piece.start == 0)
		{
			CHECK(piece.length == 12000);
			CHECK(piece.cutEnd == 36000);
			CHECK(piece.fadeIn.length == g_audioSecond);
			continue;
		}
		++looped;
		CHECK(piece.offset == 12000);
		CHECK(piece.length == 24000);
		CHECK(piece.cutStart == 12000);
		CHECK(piece.cutEnd == 12000);
		CHECK(piece.fadeIn.length == g_audioSecond);
		CHECK(!piece.fadedIn);
		CHECK(!piece.fadedOut);
		CHECK(piece.partEnd == piece.start + 24000);
	}
	CHECK(looped == 4);
}

TEST_CASE("an audio track loop keeps the crossfades of its repeats", "[unit]")
{
	AudioFixture f;
	const uint64_t first = f.addEvent(0, 0, 36000);
	const uint64_t second = f.addEvent(24000, 0, 24000);
	f.call("crossfade.set", {{"from", first}, {"to", second}});
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	f.set({{"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", 2 * g_quarter}});
	const engine::RenderChannel channel = f.engine.renderSnapshots().acquire().channels.at(0);
	REQUIRE(channel.audioEvents.size() == 8);
	for (const int64_t at : {int64_t{0}, int64_t{48000}, int64_t{96000}, int64_t{144000}})
	{
		const engine::RenderAudioEvent* out = nullptr;
		const engine::RenderAudioEvent* in = nullptr;
		for (const engine::RenderAudioEvent& event : channel.audioEvents)
		{
			if (event.start == at)
				out = &event;
			if (event.start == at + 24000)
				in = &event;
		}
		REQUIRE(out != nullptr);
		REQUIRE(in != nullptr);
		CHECK(in->crossfade.from == out->id);
		CHECK(out->crossfade.from == 0);
	}
}

TEST_CASE("an audio track loop repeats in ticks when the tempo changes after the loop", "[unit]")
{
	AudioFixture f;
	f.addEvent(0, 0, 24000);
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	f.set({{"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", g_quarter}});
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 2 * g_quarter}, {"bpm", 60.0}, {"ramp", false}});
	// The first two quarters stay at 120 BPM, the rest of the 4 s project at 60 BPM.
	const std::vector<std::pair<int64_t, int64_t>> expected = {{0, 0}, {24000, 0}, {48000, 0}, {96000, 0}, {144000, 0}};
	CHECK(f.played() == expected);
}

TEST_CASE("lane cleanup leaves a track's events as they are while an editor's track loop is on", "[unit]")
{
	AudioFixture f;
	const uint64_t event = f.addEvent(0, 0, 48000);
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	f.set({{"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", g_quarter}});
	const size_t steps = f.call("history.get").at("steps").size();
	const Json cleaned = f.call("track.cleanUpLanes", {{"tracks", {f.track}}});
	CHECK(cleaned.at("removed").empty());
	CHECK(cleaned.at("trimmed").empty());
	CHECK(f.call("history.get").at("steps").size() == steps);
	bool found = false;
	const Json project = f.call("project.get");
	for (const Json& each : project.at("audioEvents"))
		if (each.at("id") == event)
		{
			found = true;
			CHECK(each.at("position") == 0);
			CHECK(each.at("length") == 48000);
		}
	CHECK(found);
}
