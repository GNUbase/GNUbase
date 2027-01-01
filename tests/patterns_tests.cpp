// SPDX-License-Identifier: GPL-3.0-or-later
// Patterns in the engine (#181, docs/features/pattern-editor.md): pattern.add, set and remove with their checks and
// mode switches, pattern events playing their patterns (rendered: steps, ties, repeats, gate, offsets, swing,
// directions, lane lengths and resolutions, mute and solo), continuing them when split, sized and glued, on other
// tracks and in the MIDI functions (#1040), Convert Pattern Event to MIDI Part, pattern presets, the project file and
// the pattern editor content. tests/patterneditor_ui_tests.cpp drives the pattern editor in the app.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/midi/patterns.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;

	struct Fixture
	{
		Fixture()
		{
			track = call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
			pattern = call("pattern.add", {{"track", track}}).at("pattern");
			part = call(
				"midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"pattern", pattern.at("id")}})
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

		Json patterns() { return call("project.get").at("patterns"); }

		Json partJson(uint64_t id)
		{
			const Json project = call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		Json patternJson(const Json& id)
		{
			for (const Json& each : patterns())
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		// The names of a track's patterns.
		std::vector<std::string> namesOn(uint64_t on)
		{
			std::vector<std::string> names;
			for (const Json& each : patterns())
				if (each.at("track") == on)
					names.push_back(each.at("name").get<std::string>());
			return names;
		}

		uint64_t addTrack() { return call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>(); }

		// Sets the pattern's lanes: each {pitch, steps}.
		void lanes(Json lanes, Json more = Json::object())
		{
			more["pattern"] = pattern.at("id");
			more["lanes"] = std::move(lanes);
			pattern = call("pattern.set", more).at("pattern");
		}

		// The notes played, by start.
		std::vector<engine::RenderNote> rendered()
		{
			std::vector<engine::RenderNote> notes = engine.renderSnapshots().acquire().channels.at(0).notes;
			std::stable_sort(notes.begin(), notes.end(),
				[](const engine::RenderNote& a, const engine::RenderNote& b) { return a.start < b.start; });
			return notes;
		}

		size_t playedCount(uint64_t pass = 0)
		{
			size_t count = 0;
			for (const engine::RenderNote& note : rendered())
			{
				uint16_t velocity = 0;
				if (note.playsOn(pass, velocity))
					++count;
			}
			return count;
		}

		// Sixteenths in samples at the project's 120 bpm.
		int64_t at(double sixteenths) const { return std::llround(sixteenths * rate / 8.0); }

		std::vector<int64_t> starts()
		{
			std::vector<int64_t> starts;
			for (const engine::RenderNote& note : rendered())
				starts.push_back(note.start);
			return starts;
		}

		engine::Engine engine;
		engine::Client client{engine};
		uint64_t track = 0;
		Json pattern;
		uint64_t part = 0;
		double rate = call("project.get").at("sampleRate").get<double>();
	};

	Json steps(const std::vector<int>& indexes)
	{
		Json steps = Json::array();
		for (const int index : indexes)
			steps.push_back({{"index", index}});
		return steps;
	}
}

TEST_CASE("patterns are added, duplicated, changed and removed, with their checks and undo", "[unit]")
{
	Fixture f;
	// New Pattern (reference manual p. 899): 16 steps of 1/16 in drum mode, with four drum lanes named after GM.
	const Json pattern = f.pattern;
	CHECK(pattern.at("name") == "Pattern 1");
	CHECK(pattern.at("track") == f.track);
	CHECK(pattern.at("mode") == "drum");
	CHECK(pattern.at("length") == 16);
	CHECK(pattern.at("resolution") == "1/16");
	CHECK(pattern.at("direction") == "forward");
	REQUIRE(pattern.at("lanes").size() == 4);
	CHECK(pattern.at("lanes").at(0) ==
		Json{{"pitch", 36}, {"name", "Bass Drum 1"}, {"mute", false}, {"solo", false}, {"length", 0},
			{"resolution", nullptr}, {"direction", "forward"}, {"swing", 0.0}, {"offset", 0.0},
			{"steps", Json::array()}});
	CHECK(pattern.at("lanes").at(1).at("name") == "Acoustic Snare");
	CHECK(pattern.at("lanes").at(2).at("pitch") == 42);

	// A melodic pattern has no lanes; with part the part plays it.
	const uint64_t other = f.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	const Json melodic = f.call("pattern.add", {{"part", other}, {"mode", "poly"}, {"length", 8}}).at("pattern");
	CHECK(melodic.at("name") == "Pattern 2");
	CHECK(melodic.at("mode") == "poly");
	CHECK(melodic.at("length") == 8);
	CHECK(melodic.at("lanes").empty());
	const Json project = f.call("project.get");
	for (const Json& each : project.at("midiParts"))
		if (each.at("id") == other)
			CHECK(each.at("pattern") == melodic.at("id"));

	// Duplicate Pattern.
	const Json copy = f.call("pattern.add", {{"copy", pattern.at("id")}}).at("pattern");
	CHECK(copy.at("name") == "Pattern 1 Copy");
	CHECK(copy.at("lanes") == pattern.at("lanes"));
	CHECK(f.patterns().size() == 3);

	const uint64_t audio = f.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	CHECK_THAT(f.fails("pattern.add", {{"track", audio}}), ContainsSubstring("MIDI and instrument tracks"));

	// Steps, with their parameters; what isn't given is the default.
	f.lanes({{{"pitch", 36}, {"steps", {{{"index", 0}, {"velocity", 90}, {"repeats", 2}, {"gate", 0.5}}}}},
		{{"pitch", 38}, {"name", "Snare"}, {"steps", steps({4, 12})}}});
	CHECK(f.pattern.at("lanes").at(0).at("steps").at(0) ==
		Json{{"index", 0}, {"length", 1}, {"velocity", 90}, {"repeats", 2}, {"offset", 0.0}, {"probability", 1.0},
			{"velocityVariance", 0.0}, {"gate", 0.5}});

	// What a pattern can't have.
	const Json id = f.pattern.at("id");
	CHECK_THAT(f.fails("pattern.set", {{"pattern", id}, {"length", 129}}), ContainsSubstring("length"));
	CHECK_THAT(f.fails("pattern.set", {{"pattern", id}, {"resolution", "1/128"}}), ContainsSubstring("1/64"));
	CHECK_THAT(f.fails("pattern.set", {{"pattern", id}, {"lanes", {{{"pitch", 36}}, {{"pitch", 36}}}}}),
		ContainsSubstring("has a lane already"));
	CHECK_THAT(f.fails("pattern.set", {{"pattern", id}, {"lanes", {{{"pitch", 36}, {"steps", steps({16})}}}}}),
		ContainsSubstring("must lie on the lane's 16 steps"));
	CHECK_THAT(f.fails("pattern.set", {{"pattern", id}, {"lanes", {{{"pitch", 36}, {"steps", steps({3, 3})}}}}}),
		ContainsSubstring("starts at 3 already"));
	CHECK_THAT(f.fails("pattern.set",
				   {{"pattern", id}, {"lanes", {{{"pitch", 36}, {"steps", {{{"index", 0}, {"repeats", 11}}}}}}}}),
		ContainsSubstring("repeats"));
	CHECK_THAT(f.fails("pattern.add", {{"track", 999999}}), ContainsSubstring("no track"));
	CHECK_THAT(f.fails("midiPart.set", {{"part", f.part}, {"pattern", 999999}}), ContainsSubstring("no pattern"));

	// Changes are undo steps.
	f.call("history.undo");
	CHECK(f.patterns().at(0).at("lanes") == pattern.at("lanes"));
	f.call("history.redo");
	CHECK(f.patterns().at(0).at("lanes").size() == 2);

	// Removing a pattern removes its pattern events.
	f.call("pattern.remove", {{"pattern", id}});
	CHECK(f.patterns().size() == 2);
	const Json removed = f.call("project.get");
	for (const Json& each : removed.at("midiParts"))
		CHECK(each.at("id") != f.part);
	f.call("history.undo");
	CHECK(f.patterns().size() == 3);
	CHECK(f.call("project.get").at("midiParts").size() == 2);
}

TEST_CASE("switching modes clears a pattern between drum and melodic, and keeps the lowest steps in mono", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}});
	// Drum to melodic mode doesn't convert (p. 913).
	f.call("pattern.set", {{"pattern", f.pattern.at("id")}, {"mode", "poly"}});
	f.lanes({{{"pitch", 60}, {"steps", steps({0, 2})}}, {{"pitch", 64}, {"steps", steps({0, 4})}},
				{{"pitch", 67}, {"length", 8}, {"steps", steps({1})}}},
		{{"mode", "poly"}});
	CHECK(f.pattern.at("mode") == "poly");
	REQUIRE(f.pattern.at("lanes").size() == 3);

	// Poly to mono: the lowest step at each position stays, the lane settings go.
	f.pattern = f.call("pattern.set", {{"pattern", f.pattern.at("id")}, {"mode", "mono"}}).at("pattern");
	const Json& lanes = f.pattern.at("lanes");
	CHECK(lanes.at(0).at("steps").size() == 2);
	CHECK(lanes.at(1).at("steps").size() == 1);
	CHECK(lanes.at(1).at("steps").at(0).at("index") == 4);
	CHECK(lanes.at(2).at("length") == 0);
	CHECK(lanes.at(2).at("steps").at(0).at("index") == 1);
	// Mono mode plays one step at a time, ties included.
	CHECK_THAT(f.fails("pattern.set",
				   {{"pattern", f.pattern.at("id")},
					   {"lanes",
						   {{{"pitch", 60}, {"steps", {{{"index", 0}, {"length", 3}}}}},
							   {{"pitch", 62}, {"steps", steps({2})}}}}}),
		ContainsSubstring("one step at a time"));

	f.call("pattern.set", {{"pattern", f.pattern.at("id")}, {"mode", "drum"}});
	CHECK(f.patterns().at(0).at("lanes").empty());
}

TEST_CASE("a pattern event plays its pattern over and over: render", "[unit]")
{
	Fixture f;
	REQUIRE(f.call("project.get").at("fixedTempo") == 120.0);
	// An empty pattern plays nothing, nor do the part's own notes.
	f.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 70}, {"velocity", 0.5}}}}});
	CHECK(f.rendered().empty());

	// Steps on the kick and the snare: each step a sixteenth, and an eight step pattern twice in the bar.
	f.lanes({{{"pitch", 36}, {"steps", {{{"index", 0}, {"velocity", 127}}, {{"index", 4}, {"length", 2}}}}},
				{{"pitch", 38}, {"steps", steps({2})}}},
		{{"length", 8}});
	std::vector<engine::RenderNote> notes = f.rendered();
	REQUIRE(notes.size() == 6);
	CHECK(notes[0].start == f.at(0));
	CHECK(notes[0].end == f.at(1));
	CHECK(notes[0].pitch == 36);
	CHECK(notes[0].velocity == 0xFFFF);
	CHECK(notes[1].start == f.at(2));
	CHECK(notes[1].pitch == 38);
	CHECK(notes[2].start == f.at(4));
	CHECK(notes[2].end == f.at(6)); // tied to the step after it
	CHECK(notes[3].start == f.at(8));
	CHECK(notes[5].start == f.at(12));

	// Repeats split a step into sub-steps, gate shortens them, offsets move them by parts of a step.
	f.lanes(
		{{{"pitch", 36}, {"steps", {{{"index", 0}, {"repeats", 2}, {"gate", 0.5}}, {{"index", 4}, {"offset", 0.5}}}}}},
		{{"length", 16}});
	notes = f.rendered();
	REQUIRE(notes.size() == 3);
	CHECK(notes[0].start == f.at(0));
	CHECK(notes[0].end == f.at(0.25));
	CHECK(notes[1].start == f.at(0.5));
	CHECK(notes[2].start == f.at(4.5));

	// Swing moves every second step by half a step times the swing; the lane's offset moves all of them.
	f.lanes({{{"pitch", 36}, {"offset", 0.25}, {"steps", steps({0, 1})}}}, {{"swing", 0.5}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(0.25), f.at(1.5)});

	// Backward and alternating play directions.
	f.lanes({{{"pitch", 36}, {"steps", {{{"index", 0}, {"length", 2}}, {{"index", 5}}}}}},
		{{"swing", 0.0}, {"length", 8}, {"direction", "backward"}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(2), f.at(6), f.at(10), f.at(14)});
	f.call("pattern.set", {{"pattern", f.pattern.at("id")}, {"direction", "alternating"}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(0), f.at(5), f.at(10), f.at(14)});

	// A lane of its own length and resolution loops on its own: three eighths against the pattern's sixteenths.
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}},
				{{"pitch", 42}, {"length", 3}, {"resolution", "1/8"}, {"steps", steps({0})}}},
		{{"direction", "forward"}, {"length", 16}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(0), f.at(0), f.at(6), f.at(12)});

	// Mute and solo.
	f.lanes({{{"pitch", 36}, {"mute", true}, {"steps", steps({0})}}, {{"pitch", 38}, {"steps", steps({1})}}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(1)});
	f.lanes({{{"pitch", 36}, {"solo", true}, {"steps", steps({0})}}, {{"pitch", 38}, {"steps", steps({1})}}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(0)});

	// A longer event repeats the pattern; an event plays from its own start, and a muted one doesn't.
	f.call("midiPart.set", {{"part", f.part}, {"position", g_bar}, {"length", 2 * g_bar}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(16), f.at(32)});
	f.call("event.set", {{"events", {f.part}}, {"mute", true}});
	CHECK(f.rendered().empty());
}

TEST_CASE("a shorter Number of Steps drops the steps that no longer fit and ends ties at the lanes' end", "[unit]")
{
	Fixture f;
	// A 16-step hi-hat line to 12 steps: the step at 14 goes, the one at 10 ends at the end. A lane of its own
	// length keeps its steps.
	f.lanes({{{"pitch", 42}, {"steps", {{{"index", 0}}, {{"index", 10}, {"length", 6}}, {{"index", 14}}}}},
		{{"pitch", 46}, {"length", 16}, {"steps", steps({14})}}});
	f.pattern = f.call("pattern.set", {{"pattern", f.pattern.at("id")}, {"length", 12}}).at("pattern");
	CHECK(f.pattern.at("length") == 12);
	const Json& hihat = f.pattern.at("lanes").at(0).at("steps");
	REQUIRE(hihat.size() == 2);
	CHECK(hihat.at(1).at("index") == 10);
	CHECK(hihat.at(1).at("length") == 2);
	CHECK(f.pattern.at("lanes").at(1).at("steps").size() == 1);
	std::vector<engine::RenderNote> notes = f.rendered();
	REQUIRE(notes.size() == 4);
	CHECK(notes[1].start == f.at(10));
	CHECK(notes[1].end == f.at(12));
	CHECK(notes[2].start == f.at(12));
	CHECK(notes[3].start == f.at(14));
	CHECK(notes[3].pitch == 46);
	f.call("history.undo");
	CHECK(f.patterns().at(0).at("lanes").at(0).at("steps").size() == 3);
}

TEST_CASE("a split, sized or glued pattern event continues its pattern", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}}, {{"length", 4}});
	const std::vector<int64_t> played{f.at(0), f.at(4), f.at(8), f.at(12)};
	REQUIRE(f.starts() == played);
	// Each piece plays the pattern where the split cut it, not from its own start.
	const auto right =
		f.call("event.split", {{"events", {f.part}}, {"positions", {f.at(6)}}}).at("events").at(0).get<uint64_t>();
	const Json parts = f.call("project.get").at("midiParts");
	REQUIRE(parts.size() == 2);
	for (const Json& part : parts)
		CHECK(part.at("pattern") == f.pattern.at("id"));
	CHECK(f.partJson(right).at("patternOffset") == 6 * g_quarter / 4);
	CHECK(f.starts() == played);
	// Glued again, it is the pattern event it was.
	f.call("event.glue", {{"events", {f.part, right}}});
	REQUIRE(f.call("project.get").at("midiParts").size() == 1);
	CHECK(f.partJson(f.part).at("pattern") == f.pattern.at("id"));
	CHECK(f.starts() == played);

	// Sizing the start later hides the steps before it; earlier, it shows the pattern before its start.
	f.call("event.resize", {{"events", {f.part}}, {"edge", "start"}, {"ticks", g_quarter / 2}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(4), f.at(8), f.at(12)});
	f.call("history.undo");
	f.lanes({{{"pitch", 36}, {"steps", steps({3})}}});
	f.call("midiPart.set", {{"part", f.part}, {"position", g_bar}});
	f.call("event.resize", {{"events", {f.part}}, {"edge", "start"}, {"ticks", -g_quarter / 2}});
	CHECK(f.partJson(f.part).at("patternOffset") == -g_quarter / 2);
	CHECK(f.starts() == std::vector<int64_t>{f.at(15), f.at(19), f.at(23), f.at(27), f.at(31)});
}

TEST_CASE("glued pieces of a pattern event of another transpose keep their pitches", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}}, {{"length", 4}});
	const auto right =
		f.call("event.split", {{"events", {f.part}}, {"positions", {f.at(6)}}}).at("events").at(0).get<uint64_t>();
	f.call("midiPart.set", {{"part", right}, {"transpose", 12}});
	const auto pitches = [&]
	{
		std::vector<int> all;
		for (const engine::RenderNote& note : f.rendered())
			all.push_back(note.pitch);
		return all;
	};
	REQUIRE(pitches() == std::vector<int>{36, 36, 48, 48});
	const auto glued = f.call("event.glue", {{"events", {f.part, right}}}).at("event").get<uint64_t>();
	CHECK(f.partJson(glued).at("pattern") == 0);
	CHECK(f.starts() == std::vector<int64_t>{f.at(0), f.at(4), f.at(8), f.at(12)});
	CHECK(pitches() == std::vector<int>{36, 36, 48, 48});
}

TEST_CASE("glued to ordinary parts, a pattern event's steps become notes", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}}, {{"length", 4}});
	f.call("midiPart.set", {{"part", f.part}, {"position", g_bar}});
	const uint64_t plain = f.call("midiPart.add", {{"track", f.track}, {"position", 0}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	f.call("note.add",
		{{"part", plain}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 70}, {"velocity", 0.5}}}}});
	const std::vector<int64_t> played{f.at(0), f.at(16), f.at(20), f.at(24), f.at(28)};
	REQUIRE(f.starts() == played);
	const auto glued = f.call("event.glue", {{"events", {plain, f.part}}}).at("event").get<uint64_t>();
	const Json part = f.partJson(glued);
	CHECK(part.at("pattern") == 0);
	CHECK(part.at("notes").size() == 5);
	CHECK(f.starts() == played);
}

TEST_CASE("a negative offset plays a step early, before the event's end too, but not before its start", "[unit]")
{
	Fixture f;
	// The first step plays at the start of the pattern, which starts with the event, the later ones early, and the
	// first step of the repeat after the event's end before it.
	f.lanes({{{"pitch", 36}, {"steps", {{{"index", 0}, {"offset", -0.5}}}}}}, {{"length", 4}});
	CHECK(f.starts() == std::vector<int64_t>{f.at(0), f.at(3.5), f.at(7.5), f.at(11.5), f.at(15.5)});
	const Json part = f.call("pattern.convert", {{"part", f.part}}).at("part");
	REQUIRE(part.at("notes").size() == 5);
	for (const Json& note : part.at("notes"))
		CHECK(note.at("position").get<int64_t>() >= 0);
}

TEST_CASE("MIDI functions work on what pattern events play", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}, {{"pitch", 38}, {"steps", steps({2})}}}, {{"length", 4}});
	// Bounce makes the notes it played an ordinary part.
	const Json bounced = f.call("midi.bounce", {{"parts", {f.part}}});
	REQUIRE(bounced.at("parts").size() == 1);
	const Json part = f.partJson(bounced.at("parts").at(0).get<uint64_t>());
	CHECK(part.at("pattern") == 0);
	CHECK(part.at("notes").size() == 8);
	CHECK(f.rendered().size() == 8);
	f.call("history.undo");
	// Dissolve by pitch: a part per drum sound.
	const Json dissolved = f.call("midi.dissolve", {{"parts", {f.part}}, {"by", "pitch"}});
	REQUIRE(dissolved.at("parts").size() == 2);
	for (const Json& id : dissolved.at("parts"))
		CHECK(f.partJson(id.get<uint64_t>()).at("notes").size() == 4);
	f.call("history.undo");
	// Merge.
	const Json merged = f.call("midi.merge", {{"start", 0}, {"end", f.at(16)}, {"tracks", {f.track}}});
	REQUIRE(merged.at("parts").size() == 1);
	CHECK(f.partJson(merged.at("parts").at(0).get<uint64_t>()).at("notes").size() == 8);
	// The functions that change notes leave pattern events, whose steps the pattern editor edits, as they are.
	CHECK(f.call("midi.fixVelocities", {{"parts", {f.part}}, {"velocity", 0.5}}).at("parts").empty());
	// Their own controllers play, so the controller functions change them (#1091).
	f.call("controller.add", {{"part", f.part}, {"controllers", {{{"position", 0}, {"number", 1}, {"value", 0.5}}}}});
	CHECK(f.call("midi.deleteControllers", {{"parts", {f.part}}}).at("parts") == Json::array({f.part}));
	CHECK(f.partJson(f.part).at("controllers").empty());
	CHECK(f.partJson(f.part).at("pattern") == f.pattern.at("id"));
}

TEST_CASE("another pattern plays a part from its start, and results name the pattern of the part's track", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}}, {{"length", 4}});
	const auto right =
		f.call("event.split", {{"events", {f.part}}, {"positions", {f.at(6)}}}).at("events").at(0).get<uint64_t>();
	REQUIRE(f.partJson(right).at("patternOffset") == 6 * g_quarter / 4);
	// The same pattern goes on; another one, a new one for the part and none start again (#1091).
	CHECK(f.call("midiPart.set", {{"part", right}, {"pattern", f.pattern.at("id")}}).at("part").at("patternOffset") ==
		6 * g_quarter / 4);
	const Json fill = f.call("pattern.add", {{"track", f.track}, {"name", "Fill"}}).at("pattern");
	CHECK(f.call("midiPart.set", {{"part", right}, {"pattern", fill.at("id")}}).at("part").at("patternOffset") == 0);
	f.call("history.undo");
	REQUIRE(f.partJson(right).at("patternOffset") == 6 * g_quarter / 4);
	f.call("pattern.add", {{"part", right}});
	CHECK(f.partJson(right).at("patternOffset") == 0);
	f.call("history.undo");
	f.call("midiPart.set", {{"part", right}, {"pattern", 0}});
	CHECK(f.partJson(right).at("patternOffset") == 0);

	// A pattern of another track plays as the copy on the part's track, which the results name.
	const uint64_t other = f.addTrack();
	const Json added =
		f.call("midiPart.add", {{"track", other}, {"position", 0}, {"length", g_bar}, {"pattern", f.pattern.at("id")}})
			.at("part");
	CHECK(added.at("pattern") != f.pattern.at("id"));
	CHECK(added.at("pattern") == f.partJson(added.at("id").get<uint64_t>()).at("pattern"));
	const auto plain = f.call("midiPart.add", {{"track", other}, {"position", g_bar}, {"length", g_bar}})
						   .at("part")
						   .at("id")
						   .get<uint64_t>();
	const Json set = f.call("midiPart.set", {{"part", plain}, {"pattern", f.pattern.at("id")}}).at("part");
	CHECK(set.at("pattern") == added.at("pattern"));
	CHECK(f.partJson(plain).at("pattern") == added.at("pattern"));
}

TEST_CASE("a piece of a pattern event plays the sub-steps of a tie that wraps past the lane's end", "[unit]")
{
	// The last of 4 steps tied over 4, with a sub-step on each: three play at the start of the next lane cycle.
	engine::Pattern pattern;
	pattern.length = 4;
	engine::PatternStep step;
	step.index = 3;
	step.length = 4;
	step.repeats = 4;
	pattern.lanes.emplace_back();
	pattern.lanes.back().steps.push_back(step);
	const int64_t sixteenth = g_quarter / 4;
	const int64_t length = 12 * sixteenth;
	const std::map<engine::ObjectId, engine::Note> whole = engine::midi::patternNotes(pattern, 0, length);
	REQUIRE(whole.size() == 9);
	// Each piece after a split, from there into the pattern, plays what the whole event plays there (#1091).
	for (int64_t from = sixteenth; from < length; from += sixteenth)
	{
		std::vector<int64_t> expected;
		for (const auto& [id, note] : whole)
			if (note.position >= from)
				expected.push_back(note.position - from);
		std::vector<int64_t> played;
		for (const auto& [id, note] : engine::midi::patternNotes(pattern, from, length - from))
			played.push_back(note.position);
		std::sort(expected.begin(), expected.end());
		std::sort(played.begin(), played.end());
		INFO("from " << from);
		CHECK(played == expected);
	}
}

TEST_CASE("pattern events copied or moved to another track play copies of the patterns on it", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}});
	f.call("pattern.add", {{"track", f.track}, {"name", "Fill"}});
	// A track without pattern events of its own gets copies of all the patterns of the event's track (p. 936).
	const uint64_t other = f.addTrack();
	const auto copied =
		f.call("event.copy", {{"events", {f.part}}, {"track", other}}).at("events").at(0).get<uint64_t>();
	CHECK(f.namesOn(other) == std::vector<std::string>{"Pattern 1", "Fill"});
	const Json played = f.patternJson(f.partJson(copied).at("pattern"));
	CHECK(played.at("track") == other);
	CHECK(played.at("lanes") == f.pattern.at("lanes"));
	CHECK(f.partJson(f.part).at("pattern") == f.pattern.at("id"));

	// A track with pattern events of its own gets only the event's pattern (p. 937); moving it is one undo step.
	const uint64_t third = f.addTrack();
	f.call("pattern.add",
		{{"part", f.call("midiPart.add", {{"track", third}, {"position", 0}, {"length", g_bar}}).at("part").at("id")}});
	f.call("event.move", {{"events", {f.part}}, {"track", third}});
	CHECK(f.namesOn(third).size() == 2);
	CHECK(f.namesOn(f.track).size() == 2);
	CHECK(f.patternJson(f.partJson(f.part).at("pattern")).at("track") == third);
	f.call("history.undo");
	CHECK(f.namesOn(third).size() == 1);
	CHECK(f.partJson(f.part).at("pattern") == f.pattern.at("id"));
}

TEST_CASE("a step's probability and velocity variance play as a note's, differently in each repeat", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", {{{"index", 0}, {"probability", 0.5}}}}}}, {{"length", 1}});
	// 16 repeats in a bar: some play, some don't, and the same pass draws the same ones every time.
	const size_t played = f.playedCount();
	CHECK(played > 0);
	CHECK(played < 16);
	CHECK(f.playedCount() == played);
	CHECK(f.rendered().size() == 16);
}

TEST_CASE("a pattern event converts to a MIDI part with the notes it played", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", {{{"index", 0}, {"probability", 0.5}}, {{"index", 8}, {"velocity", 64}}}}}});
	const std::vector<engine::RenderNote> before = f.rendered();
	const Json part = f.call("pattern.convert", {{"part", f.part}}).at("part");
	CHECK(part.at("pattern") == 0);
	REQUIRE(part.at("notes").size() == 2);
	std::vector<Json> notes(part.at("notes").begin(), part.at("notes").end());
	std::sort(notes.begin(), notes.end(),
		[](const Json& a, const Json& b) { return a.at("position").get<int64_t>() < b.at("position").get<int64_t>(); });
	CHECK(notes[0].at("pitch") == 36);
	CHECK(notes[0].at("probability") == 0.5);
	CHECK(notes[1].at("position") == 8 * g_quarter / 4);
	CHECK(std::lround(notes[1].at("velocity").get<double>() * 127) == 64);
	CHECK(f.playedCount() >= 1); // the step without a chance always plays
	CHECK_THAT(f.fails("pattern.convert", {{"part", f.part}}), ContainsSubstring("isn't a pattern event"));
	f.call("history.undo");
	CHECK(f.rendered().size() == before.size());
}

TEST_CASE("pattern presets save a track's patterns and load them into another", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "beat.patternpreset").u8string();
	f.lanes({{{"pitch", 36}, {"name", "Kick"}, {"steps", steps({0, 8})}}}, {{"swing", 0.25}, {"name", "Beat"}});
	f.call("pattern.add", {{"track", f.track}, {"mode", "mono"}, {"lanes", {{{"pitch", 60}, {"steps", steps({1})}}}}});
	f.call("pattern.export", {{"track", f.track}, {"path", file}});
	const uint64_t other = f.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json loaded = f.call("pattern.import", {{"track", other}, {"path", file}}).at("patterns");
	REQUIRE(loaded.size() == 2);
	const Json patterns = f.patterns();
	for (size_t i = 0; i < 2; ++i)
	{
		Json expected = patterns.at(i);
		expected["id"] = loaded.at(i).at("id");
		expected["track"] = other;
		CHECK(loaded.at(i) == expected);
	}
	CHECK(loaded.at(1).at("mode") == "mono");

	CHECK_THAT(f.fails("pattern.import", {{"track", other}, {"path", (dir.path() / "none").u8string()}}),
		ContainsSubstring("can't open"));
	std::ofstream((dir.path() / "bad.patternpreset").u8string()) << "{\"drum\": 1}";
	CHECK_THAT(f.fails("pattern.import", {{"track", other}, {"path", (dir.path() / "bad.patternpreset").u8string()}}),
		ContainsSubstring("isn't a pattern preset"));
	CHECK_THAT(f.fails("pattern.export",
				   {{"track", f.call("track.add", {{"type", "midi"}}).at("track").at("id")}, {"path", file}}),
		ContainsSubstring("no patterns"));
}

TEST_CASE("patterns and pattern events are saved and loaded with the project", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "patterns.dawproject").u8string();
	f.lanes({{{"pitch", 36}, {"resolution", "1/8T"}, {"steps", {{{"index", 1}, {"length", 2}, {"gate", 0.3}}}}}},
		{{"direction", "alternating"}});
	f.call("pattern.add", {{"track", f.track}, {"mode", "mono"}, {"lanes", {{{"pitch", 60}, {"steps", steps({1})}}}}});
	const Json before = f.call("project.get");
	const std::vector<engine::RenderNote> played = f.rendered();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	const Json after = f.call("project.get");
	CHECK(after.at("patterns") == before.at("patterns"));
	CHECK(after.at("midiParts").at(0).at("pattern") == f.pattern.at("id"));
	CHECK(f.rendered().size() == played.size());
}

TEST_CASE("Duplicate Track copies a track's patterns, and removing a track removes them", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "patterns.dawproject").u8string();
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}}, {{"length", 8}});
	const auto copy = f.call("track.duplicate", {{"track", f.track}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.patterns().size() == 2);
	const Json duplicate = f.patterns().at(1);
	CHECK(duplicate.at("track") == copy);
	CHECK(duplicate.at("name") == "Pattern 1");
	CHECK(duplicate.at("lanes") == f.pattern.at("lanes"));
	f.call("track.remove", {{"track", f.track}});
	const Json before = f.call("project.get");
	REQUIRE(before.at("patterns") == Json::array({duplicate}));
	REQUIRE(before.at("midiParts").size() == 1);
	CHECK(before.at("midiParts").at(0).at("pattern") == duplicate.at("id"));
	const std::vector<int64_t> played = f.starts();
	REQUIRE(played == std::vector<int64_t>{f.at(0), f.at(8)});
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	const Json after = f.call("project.get");
	CHECK(after.at("patterns") == before.at("patterns"));
	CHECK(after.at("midiParts").at(0).at("pattern") == duplicate.at("id"));
	CHECK(f.starts() == played);
}

TEST_CASE("Duplicate Track copies patterns no event plays, and a track's copy of a pattern plays its copies", "[unit]")
{
	Fixture f;
	f.call("pattern.add", {{"track", f.track}, {"name", "Fill"}});
	const auto copy = f.call("track.duplicate", {{"track", f.track}}).at("track").at("id").get<uint64_t>();
	CHECK(f.namesOn(copy) == std::vector<std::string>{"Pattern 1", "Fill"});
	CHECK(f.namesOn(f.track) == std::vector<std::string>{"Pattern 1", "Fill"});
	const Json project = f.call("project.get");
	for (const Json& part : project.at("midiParts"))
		CHECK(f.patternJson(part.at("pattern")).at("track") == part.at("track"));

	// Copied again, a pattern event plays the copy of its pattern its new track has (#1091) ...
	const uint64_t other = f.addTrack();
	f.call("event.copy", {{"events", {f.part}}, {"track", other}});
	f.call("event.copy", {{"events", {f.part}}, {"track", other}});
	CHECK(f.namesOn(other) == std::vector<std::string>{"Pattern 1", "Fill"});
	// ... unless that copy changed since.
	Json changed;
	for (const Json& each : f.patterns())
		if (each.at("track") == other && each.at("name") == "Pattern 1")
			changed = each;
	f.call("pattern.set", {{"pattern", changed.at("id")}, {"swing", 0.5}});
	f.call("event.copy", {{"events", {f.part}}, {"track", other}});
	CHECK(f.namesOn(other) == std::vector<std::string>{"Pattern 1", "Fill", "Pattern 1"});
}

TEST_CASE("Duplicate Track gives the pattern events of the track's other versions its copies of the patterns", "[unit]")
{
	Fixture f;
	f.call("trackVersion.duplicate", {{"tracks", Json::array({f.track})}});
	const auto copy = f.call("track.duplicate", {{"track", f.track}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.namesOn(copy).size() == 1);
	Json copied;
	for (const Json& each : f.patterns())
		if (each.at("track") == copy)
			copied = each;
	// The copy's first version plays the copy's pattern as it was duplicated, not the original's as it is (#1202).
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}});
	f.call("trackVersion.activate", {{"tracks", Json::array({copy})}, {"version", 1}});
	CHECK(f.namesOn(copy).size() == 1);
	size_t parts = 0;
	const Json project = f.call("project.get");
	for (const Json& part : project.at("midiParts"))
		if (part.at("track") == copy)
		{
			++parts;
			CHECK(part.at("pattern") == copied.at("id"));
		}
	CHECK(parts == 1);
	CHECK(f.patternJson(copied.at("id")) == copied);
}

TEST_CASE("only a copy made from a pattern counts as the track's copy of it, not an equal pattern", "[unit]")
{
	Fixture f;
	// Equal patterns of the event's track each get a copy of their own (#1202).
	const Json twin = f.call("pattern.add", {{"track", f.track}, {"name", "Pattern 1"}}).at("pattern");
	Json same = twin;
	same["id"] = f.pattern.at("id");
	REQUIRE(same == f.pattern);
	const uint64_t other = f.addTrack();
	f.call("event.copy", {{"events", {f.part}}, {"track", other}});
	CHECK(f.namesOn(other) == std::vector<std::string>{"Pattern 1", "Pattern 1"});

	// A track's own pattern that is equal to the event's doesn't play it.
	const uint64_t third = f.addTrack();
	const auto own = f.call("midiPart.add", {{"track", third}, {"position", 0}, {"length", g_bar}})
						 .at("part")
						 .at("id")
						 .get<uint64_t>();
	const Json mine = f.call("pattern.add", {{"part", own}}).at("pattern");
	const auto copied =
		f.call("event.copy", {{"events", {f.part}}, {"track", third}}).at("events").at(0).get<uint64_t>();
	CHECK(f.namesOn(third).size() == 2);
	CHECK(f.partJson(copied).at("pattern") != mine.at("id"));
	CHECK(f.partJson(own).at("pattern") == mine.at("id"));
	// Copied again, the event plays the copy made the first time.
	const Json played = f.partJson(copied).at("pattern");
	const auto again =
		f.call("event.copy", {{"events", {f.part}}, {"track", third}}).at("events").at(0).get<uint64_t>();
	CHECK(f.namesOn(third).size() == 2);
	CHECK(f.partJson(again).at("pattern") == played);
}

TEST_CASE("a pattern event moved to another track and back plays its pattern again", "[unit]")
{
	Fixture f;
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}});
	f.call("pattern.add", {{"track", f.track}, {"name", "Fill"}});
	const uint64_t other = f.addTrack();
	f.call("event.move", {{"events", {f.part}}, {"track", other}});
	REQUIRE(f.namesOn(other) == std::vector<std::string>{"Pattern 1", "Fill"});
	// Back on its track, which has no other pattern events, the patterns the copies were made from count as the
	// track's copies of them (#1347).
	f.call("event.move", {{"events", {f.part}}, {"track", f.track}});
	CHECK(f.namesOn(f.track) == std::vector<std::string>{"Pattern 1", "Fill"});
	CHECK(f.partJson(f.part).at("pattern") == f.pattern.at("id"));
	// Not once the original changed since.
	f.call("event.move", {{"events", {f.part}}, {"track", other}});
	f.lanes({{{"pitch", 38}, {"steps", steps({4})}}});
	f.call("event.move", {{"events", {f.part}}, {"track", f.track}});
	CHECK(f.namesOn(f.track) == std::vector<std::string>{"Pattern 1", "Fill", "Pattern 1"});
	CHECK(f.partJson(f.part).at("pattern") != f.pattern.at("id"));
}

TEST_CASE("track.export and track.import bring a track's patterns, which its pattern events play", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "beat.dawproject").u8string();
	f.lanes({{{"pitch", 36}, {"steps", steps({0})}}});
	f.call("pattern.add", {{"track", f.track}, {"name", "Fill"}});
	f.call("trackVersion.duplicate", {{"tracks", Json::array({f.track})}});
	f.call("track.export", {{"tracks", {f.track}}, {"path", file}});
	const Json exported = f.pattern.at("lanes");
	// Changed after the export: the imported events play the patterns as exported, not the project's of their ids.
	f.lanes({{{"pitch", 40}, {"steps", steps({2})}}});
	// The pattern events the track plays in each of its versions, each of which plays a pattern of the track as
	// exported (#1347).
	const auto played = [&f, &exported](uint64_t track)
	{
		size_t events = 0;
		Json versions;
		const Json project = f.call("project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == track)
				versions = each.at("versions");
		for (const Json& version : versions)
		{
			f.call("trackVersion.activate", {{"tracks", Json::array({track})}, {"version", version.at("id")}});
			const Json parts = f.call("project.get").at("midiParts");
			for (const Json& part : parts)
				if (part.at("track") == track && part.at("pattern") != 0)
				{
					++events;
					const Json pattern = f.patternJson(part.at("pattern"));
					REQUIRE(pattern.is_object());
					CHECK(pattern.at("track") == track);
					CHECK(pattern.at("lanes") == exported);
				}
		}
		return events;
	};
	const auto imported = f.call("track.import", {{"path", file}}).at("tracks").at(0).get<uint64_t>();
	CHECK(f.namesOn(imported) == std::vector<std::string>{"Pattern 1", "Fill"});
	CHECK(played(imported) == 2);

	// Imported onto a track, as a new version of it.
	const uint64_t onto = f.addTrack();
	const Json sources = f.call("track.importSources", {{"path", file}}).at("tracks");
	f.call("track.import",
		{{"path", file}, {"existing", "version"},
			{"destinations", {{{"source", sources.at(0).at("id")}, {"track", onto}}}}});
	CHECK(f.namesOn(onto) == std::vector<std::string>{"Pattern 1", "Fill"});
	CHECK(played(onto) == 2);
}

TEST_CASE("pattern events open in the pattern editor", "[unit]")
{
	Fixture f;
	const Json view = f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	CHECK(view.at("content") == "pattern");
	f.call("editor.close", {{"editor", "window"}});
	const uint64_t plain = f.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {plain}}}).at("content") == "key");
	CHECK(f.call("editor.set", {{"editor", "window"}, {"content", "pattern"}}).at("content") == "pattern");
}

TEST_CASE("a track's Event Type makes the parts drawn on it pattern events, saved with the project", "[integration]")
{
	// Reference manual pp. 142-149, 173-178, 251, 934 (#1122).
	Fixture f;
	CHECK(f.call("project.get").at("tracks").at(0).at("eventType") == "midiPart");
	const Json added = f.call("track.add", {{"type", "instrument"}, {"eventType", "pattern"}}).at("track");
	CHECK(added.at("eventType") == "pattern");
	const uint64_t track = added.at("id").get<uint64_t>();
	const auto draw = [&](uint64_t on, Json more = Json::object())
	{
		more.update({{"track", on}, {"position", 0}, {"length", g_bar}, {"byEventType", true}});
		return f.call("midiPart.add", std::move(more)).at("part");
	};

	// Without a pattern of its own the track gets a new one, in the same undo step.
	const Json first = draw(track);
	CHECK(first.at("pattern") != 0);
	CHECK(f.namesOn(track) == std::vector<std::string>{"Pattern 1"});
	f.call("history.undo");
	CHECK(f.namesOn(track).empty());
	CHECK(f.call("project.get").at("midiParts").size() == 1);
	f.call("history.redo");
	// The next plays the track's first pattern; a pattern given and a part without byEventType stay as they are.
	f.call("pattern.add", {{"track", track}});
	CHECK(draw(track).at("pattern") == first.at("pattern"));
	const Json other = f.call("pattern.add", {{"track", track}}).at("pattern");
	CHECK(draw(track, {{"pattern", other.at("id")}}).at("pattern") == other.at("id"));
	CHECK(f.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}}).at("part").at("pattern") == 0);
	// A track of MIDI parts draws ordinary ones.
	CHECK(draw(f.track).at("pattern") == 0);

	// track.set switches it, on MIDI and instrument tracks only.
	f.call("track.set", {{"track", track}, {"eventType", "midiPart"}});
	CHECK(draw(track).at("pattern") == 0);
	f.call("history.undo");
	f.call("history.undo");
	CHECK(draw(track).at("pattern") == first.at("pattern"));
	const Json audio = f.call("track.add", {{"type", "audio"}}).at("track");
	CHECK(audio.at("eventType") == "midiPart");
	CHECK_THAT(f.fails("track.set", {{"track", audio.at("id")}, {"eventType", "pattern"}}),
		ContainsSubstring("only MIDI and instrument tracks"));
	CHECK_THAT(f.fails("track.add", {{"type", "audio"}, {"eventType", "pattern"}}),
		ContainsSubstring("only MIDI and instrument tracks"));
	f.call("track.set", {{"track", audio.at("id")}, {"eventType", "midiPart"}});

	// Sampler and drum tracks take it when they are made (the Add Track dialog's Event Type, pp. 144, 146).
	const Json sampler = f.call("sampler.create", {{"eventType", "pattern"}}).at("track");
	CHECK(sampler.at("eventType") == "pattern");
	CHECK(f.call("drum.create", {{"eventType", "pattern"}}).at("track").at("eventType") == "pattern");
	CHECK(f.call("drum.create").at("track").at("eventType") == "midiPart");

	const test::TempDir dir;
	const std::string file = (dir.path() / "event-type.dawproject").u8string();
	const auto eventTypes = [&]
	{
		std::vector<std::string> types;
		const Json project = f.call("project.get");
		for (const Json& each : project.at("tracks"))
			types.push_back(each.at("eventType").get<std::string>());
		return types;
	};
	const std::vector<std::string> before = eventTypes();
	CHECK(std::count(before.begin(), before.end(), "pattern") == 3);
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(eventTypes() == before);
}

namespace
{
	// A pattern's lane of that pitch in pattern.generate's answer, null for none.
	Json laneOf(const Json& pattern, int pitch)
	{
		for (const Json& lane : pattern.at("lanes"))
			if (lane.at("pitch") == pitch)
				return lane;
		return nullptr;
	}

	std::vector<int> indexesOf(const Json& lane)
	{
		std::vector<int> indexes;
		if (lane.is_object())
			for (const Json& step : lane.at("steps"))
				indexes.push_back(step.at("index").get<int>());
		return indexes;
	}

	// The step at that index on a lane, null for none.
	Json stepAt(const Json& lane, int index)
	{
		if (lane.is_object())
			for (const Json& step : lane.at("steps"))
				if (step.at("index") == index)
					return step;
		return nullptr;
	}

	size_t stepCount(const Json& pattern)
	{
		size_t count = 0;
		for (const Json& lane : pattern.at("lanes"))
			count += lane.at("steps").size();
		return count;
	}
}

TEST_CASE("pattern.generate makes drum steps: Add Every, Euclidean, Randomization and Nudge", "[unit]")
{
	// Reference manual pp. 905, 911-912, docs/features/pattern-editor.md.
	Fixture f;
	const uint64_t patternId = f.pattern.at("id").get<uint64_t>();
	const auto generate = [&](Json parameters)
	{
		parameters["pattern"] = patternId;
		return f.call("pattern.generate", std::move(parameters)).at("pattern");
	};

	// Add Every 2nd, 3rd and 4th Step overwrites the selected lane's steps (p. 905). Without lane it's the first lane.
	f.lanes({{{"pitch", 36}, {"steps", steps({0, 1, 2})}}, {{"pitch", 38}, {"steps", Json::array()}},
		{{"pitch", 42}, {"steps", Json::array()}}, {{"pitch", 46}, {"steps", Json::array()}}});
	Json pattern = generate({{"generator", "every"}, {"lane", 36}, {"every", 2}});
	CHECK(indexesOf(laneOf(pattern, 36)) == std::vector<int>{0, 2, 4, 6, 8, 10, 12, 14});
	pattern = generate({{"generator", "every"}, {"every", 3}});
	CHECK(indexesOf(laneOf(pattern, 36)) == std::vector<int>{0, 3, 6, 9, 12, 15});
	pattern = generate({{"generator", "every"}, {"lane", 36}, {"every", 4}});
	CHECK(indexesOf(laneOf(pattern, 36)) == std::vector<int>{0, 4, 8, 12});
	CHECK(indexesOf(laneOf(pattern, 38)).empty());

	// Euclidean distributes pulses evenly over the lane, rotated by rotation (pp. 905, 911).
	pattern = generate({{"generator", "euclidean"}, {"lane", 38}, {"pulses", 5}});
	CHECK(indexesOf(laneOf(pattern, 38)) == std::vector<int>{0, 3, 6, 9, 12});
	pattern = generate({{"generator", "euclidean"}, {"lane", 38}, {"pulses", 5}, {"rotation", 2}});
	CHECK(indexesOf(laneOf(pattern, 38)) == std::vector<int>{2, 5, 8, 11, 14});
	// With steps on the lane and no pulses, rotation rotates them (p. 905), keeping their parameters, backward
	// for a negative rotation; a lane with fewer steps than pulses takes only as many as fit.
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId},
						 {"lanes",
							 {{{"pitch", 38}, {"length", 4},
								 {"steps", {{{"index", 0}, {"velocity", 90}}, {{"index", 1}, {"velocity", 80}}}}}}}})
					.at("pattern");
	pattern = generate({{"generator", "euclidean"}, {"lane", 38}, {"rotation", 1}});
	CHECK(indexesOf(laneOf(pattern, 38)) == std::vector<int>{1, 2});
	CHECK(laneOf(pattern, 38).at("steps").at(0).at("velocity") == 90);
	pattern = generate({{"generator", "euclidean"}, {"lane", 38}, {"rotation", -2}});
	CHECK(indexesOf(laneOf(pattern, 38)) == std::vector<int>{0, 3});
	pattern = generate({{"generator", "euclidean"}, {"lane", 38}, {"pulses", 8}});
	CHECK(indexesOf(laneOf(pattern, 38)) == std::vector<int>{0, 1, 2, 3});
	// Another pitch lane stays as it is.
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId},
						 {"lanes",
							 {{{"pitch", 36}, {"steps", steps({0, 4, 8, 12})}},
								 {{"pitch", 38}, {"steps", steps({0, 3, 6, 9, 12})}}}}})
					.at("pattern");
	pattern = generate({{"generator", "euclidean"}, {"lane", 38}, {"rotation", 1}});
	CHECK(indexesOf(laneOf(pattern, 38)) == std::vector<int>{1, 4, 7, 10, 13});
	CHECK(indexesOf(laneOf(pattern, 36)) == std::vector<int>{0, 4, 8, 12});

	// Nudge moves the selected lane's steps one position left or right, wrapping around (pp. 905, 911).
	f.lanes({{{"pitch", 36}, {"steps", steps({0, 5, 15})}}});
	pattern = generate({{"generator", "nudge"}, {"lane", 36}, {"direction", "left"}});
	CHECK(indexesOf(laneOf(pattern, 36)) == std::vector<int>{4, 14, 15});
	pattern = generate({{"generator", "nudge"}, {"lane", 36}, {"direction", "right"}});
	CHECK(indexesOf(laneOf(pattern, 36)) == std::vector<int>{0, 5, 15});
	pattern = generate({{"generator", "nudge"}, {"lane", 36}, {"direction", "right"}, {"by", 2}});
	CHECK(indexesOf(laneOf(pattern, 36)) == std::vector<int>{1, 2, 7});
	// Each generator call is one undo step.
	f.call("history.undo");
	CHECK(indexesOf(laneOf(f.patternJson(patternId), 36)) == std::vector<int>{0, 5, 15});

	// Randomization creates random steps on the selected lane: density 0 none, density 1 all for a kick (p. 905).
	pattern = generate({{"generator", "randomize"}, {"lane", 36}, {"density", 0.0}, {"seed", 7}});
	CHECK(indexesOf(laneOf(pattern, 36)).empty());
	pattern =
		generate({{"generator", "randomize"}, {"lane", 36}, {"density", 1.0}, {"instrument", "kick"}, {"seed", 7}});
	CHECK(indexesOf(laneOf(pattern, 36)).size() == 16);
	// The same seed gives the same steps, and a cymbal at half density gives fewer than all steps.
	const Json first =
		generate({{"generator", "randomize"}, {"lane", 36}, {"density", 0.5}, {"instrument", "cymbal"}, {"seed", 11}});
	const Json second =
		generate({{"generator", "randomize"}, {"lane", 36}, {"density", 0.5}, {"instrument", "cymbal"}, {"seed", 11}});
	CHECK(first == second);
	CHECK(indexesOf(laneOf(first, 36)).size() < 16);

	// Refusals: an unknown instrument, generator or parameter, and shapes in drum mode.
	CHECK_THAT(
		f.fails("pattern.generate", {{"pattern", patternId}, {"generator", "randomize"}, {"instrument", "gong"}}),
		ContainsSubstring("instrument"));
	CHECK_THAT(
		f.fails("pattern.generate", {{"pattern", patternId}, {"generator", "bogus"}}), ContainsSubstring("generator"));
	CHECK_THAT(f.fails("pattern.generate", {{"pattern", patternId}, {"generator", "shape"}, {"shape", "up"}}),
		ContainsSubstring("melodic"));
}

TEST_CASE("pattern.generate makes melodic shapes, randomizes, varies, voices and thins out", "[unit]")
{
	// Reference manual pp. 908-912, 918-919, docs/features/pattern-editor.md.
	Fixture f;
	const uint64_t patternId = f.pattern.at("id").get<uint64_t>();
	const auto generate = [&](Json parameters)
	{
		parameters["pattern"] = patternId;
		return f.call("pattern.generate", std::move(parameters)).at("pattern");
	};
	f.pattern = f.call("pattern.set", {{"pattern", patternId}, {"mode", "poly"}}).at("pattern");
	f.lanes(Json::array());

	// Shapes (pp. 908-909): a rise of four steps, two semitones apart, from C3.
	Json pattern =
		generate({{"generator", "shape"}, {"shape", "up"}, {"stepAmount", 4}, {"pitchSpread", 2}, {"pitch", 60}});
	for (int i = 0; i < 4; ++i)
		CHECK(indexesOf(laneOf(pattern, 60 + (2 * i))) == std::vector<int>{i});
	CHECK(pattern.at("lanes").size() == 4);
	// Down from C4 with spread 3 starts high and ends low.
	pattern =
		generate({{"generator", "shape"}, {"shape", "down"}, {"stepAmount", 4}, {"pitchSpread", 3}, {"pitch", 72}});
	CHECK(indexesOf(laneOf(pattern, 72)) == std::vector<int>{0});
	CHECK(indexesOf(laneOf(pattern, 63)) == std::vector<int>{3});
	// A selection defines the range the shape applies to (p. 923).
	f.pattern = f.call("pattern.set", {{"pattern", patternId}, {"lanes", {{{"pitch", 60}, {"steps", steps({2, 5})}}}}})
					.at("pattern");
	pattern = generate({{"generator", "shape"}, {"shape", "up"}, {"stepAmount", 4}, {"pitchSpread", 1}, {"pitch", 60},
		{"selection", {{{"pitch", 60}, {"index", 2}}, {{"pitch", 60}, {"index", 5}}}}});
	CHECK(indexesOf(laneOf(pattern, 60)) == std::vector<int>{2});
	CHECK(indexesOf(laneOf(pattern, 61)) == std::vector<int>{3});
	CHECK(indexesOf(laneOf(pattern, 62)) == std::vector<int>{4});
	CHECK(indexesOf(laneOf(pattern, 63)) == std::vector<int>{5});

	// Randomization in melodic mode (pp. 909, 918): with Ties 0 every step has the minimum length, with 100% the
	// maximum; a seed gives the same steps everywhere, and lengths and a range beyond the pattern clamp to what fits.
	pattern = generate({{"generator", "randomize"}, {"ties", 0.0}, {"tieMin", 1}, {"tieMax", 4}, {"jumps", 2},
		{"pitch", 60}, {"seed", 5}});
	CHECK(stepCount(pattern) == 16);
	for (const Json& lane : pattern.at("lanes"))
		for (const Json& step : lane.at("steps"))
			CHECK(step.at("length") == 1);
	CHECK(indexesOf(laneOf(pattern, 62)) == std::vector<int>{0, 1, 8, 11, 12});
	pattern = generate({{"generator", "randomize"}, {"ties", 1.0}, {"tieMin", 1}, {"tieMax", 4}, {"jumps", 2},
		{"pitch", 60}, {"seed", 5}});
	CHECK(stepCount(pattern) == 4);
	std::vector<int> indexes;
	for (const Json& lane : pattern.at("lanes"))
	{
		for (const Json& step : lane.at("steps"))
		{
			indexes.push_back(step.at("index").get<int>());
			CHECK(step.at("length") == 4);
			CHECK(lane.at("pitch").get<int>() >= 58);
			CHECK(lane.at("pitch").get<int>() <= 62);
		}
	}
	std::sort(indexes.begin(), indexes.end());
	CHECK(indexes == std::vector<int>{0, 4, 8, 12});
	// The same seed gives the same pattern.
	const Json first = generate({{"generator", "randomize"}, {"ties", 0.5}, {"tieMin", 2}, {"tieMax", 3},
		{"repeats", 0.5}, {"jumps", 5}, {"pitch", 60}, {"seed", 9}});
	const Json second = generate({{"generator", "randomize"}, {"ties", 0.5}, {"tieMin", 2}, {"tieMax", 3},
		{"repeats", 0.5}, {"jumps", 5}, {"pitch", 60}, {"seed", 9}});
	CHECK(first == second);
	// A minimum tie length above the maximum takes the maximum, and lengths beyond the pattern fit its length.
	pattern = generate(
		{{"generator", "randomize"}, {"ties", 1.0}, {"tieMin", 128}, {"tieMax", 2}, {"pitch", 60}, {"seed", 1}});
	CHECK(stepCount(pattern) == 8);
	for (const Json& lane : pattern.at("lanes"))
		for (const Json& step : lane.at("steps"))
			CHECK(step.at("length") == 2);
	pattern = generate(
		{{"generator", "randomize"}, {"ties", 1.0}, {"tieMin", 128}, {"tieMax", 128}, {"pitch", 60}, {"seed", 1}});
	CHECK(stepCount(pattern) == 1);
	CHECK(pattern.at("lanes").at(0).at("steps").at(0).at("length") == 16);

	// Variation (pp. 912, 923) changes the selected steps' pitches only, keeping their timing and parameters, and
	// reports where they went.
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId},
						 {"lanes",
							 {{{"pitch", 60}, {"steps", {{{"index", 0}, {"velocity", 90}}}}},
								 {{"pitch", 72}, {"steps", {{{"index", 8}}}}}}}})
					.at("pattern");
	const Json varied = f.call("pattern.generate",
		{{"pattern", patternId}, {"generator", "variation"}, {"amount", 1.0}, {"seed", 3},
			{"selection", {{{"pitch", 60}, {"index", 0}}}}});
	pattern = varied.at("pattern");
	CHECK(indexesOf(laneOf(pattern, 72)) == std::vector<int>{8});
	int moved = -1;
	for (const Json& lane : pattern.at("lanes"))
		for (const Json& step : lane.at("steps"))
			if (step.at("index") == 0)
			{
				moved = lane.at("pitch").get<int>();
				CHECK(step.at("velocity") == 90);
			}
	CHECK(moved == 55);
	CHECK(varied.at("selection") == Json(Json::array({{{"pitch", 55}, {"index", 0}}})));

	// Voices (p. 912): harmonic thirds on top of the highest step, inheriting its parameters, up to four.
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId},
						 {"lanes", {{{"pitch", 60}, {"steps", {{{"index", 0}, {"length", 2}, {"velocity", 90}}}}}}}})
					.at("pattern");
	for (int add = 0; add < 5; ++add)
		pattern = generate({{"generator", "voices"}, {"action", "add"}});
	CHECK(indexesOf(laneOf(pattern, 60)) == std::vector<int>{0});
	CHECK(indexesOf(laneOf(pattern, 64)) == std::vector<int>{0});
	CHECK(indexesOf(laneOf(pattern, 67)) == std::vector<int>{0});
	CHECK(indexesOf(laneOf(pattern, 71)) == std::vector<int>{0});
	CHECK(indexesOf(laneOf(pattern, 74)) == std::vector<int>{0});
	CHECK(laneOf(pattern, 74).at("steps").at(0).at("length") == 2);
	CHECK(laneOf(pattern, 74).at("steps").at(0).at("velocity") == 90);
	pattern = generate({{"generator", "voices"}, {"action", "remove"}});
	CHECK(indexesOf(laneOf(pattern, 74)).empty());
	CHECK(indexesOf(laneOf(pattern, 71)) == std::vector<int>{0});
	// A selection limits voices to its steps (p. 923).
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId},
						 {"lanes", {{{"pitch", 60}, {"steps", steps({0})}}, {{"pitch", 62}, {"steps", steps({8})}}}}})
					.at("pattern");
	pattern = generate({{"generator", "voices"}, {"action", "add"}, {"selection", {{{"pitch", 60}, {"index", 0}}}}});
	CHECK(indexesOf(laneOf(pattern, 62)) == std::vector<int>{8});
	CHECK(indexesOf(laneOf(pattern, 64)) == std::vector<int>{0});
	// Voices need poly mode.
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId}, {"mode", "mono"}, {"lanes", {{{"pitch", 60}, {"steps", steps({0})}}}}})
					.at("pattern");
	CHECK_THAT(f.fails("pattern.generate", {{"pattern", patternId}, {"generator", "voices"}, {"action", "add"}}),
		ContainsSubstring("poly"));

	// Density (p. 912) adds steps at free cells or removes steps, keeping the kept steps' parameters.
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId}, {"mode", "poly"},
						 {"lanes",
							 {{{"pitch", 60},
								 {"steps", {{{"index", 0}, {"velocity", 120}}, {{"index", 4}, {"velocity", 80}}}}}}}})
					.at("pattern");
	pattern = generate({{"generator", "density"}, {"density", 1.0}, {"seed", 1}});
	REQUIRE(pattern.is_object());
	REQUIRE(pattern.at("lanes").is_array());
	const Json lane60 = laneOf(pattern, 60);
	REQUIRE(lane60.is_object());
	CHECK(indexesOf(lane60).size() == 16);
	for (const Json& step : lane60.at("steps"))
	{
		if (step.at("index") == 0)
			CHECK(step.at("velocity") == 120);
		if (step.at("index") == 4)
			CHECK(step.at("velocity") == 80);
	}
	pattern = generate({{"generator", "density"}, {"density", -1.0}, {"seed", 1}});
	CHECK(indexesOf(laneOf(pattern, 60)).empty());
	// Each density call is one undo step.
	f.call("history.undo");
	CHECK(indexesOf(laneOf(f.patternJson(patternId), 60)).size() == 16);
	f.call("history.undo");
	CHECK(indexesOf(laneOf(f.patternJson(patternId), 60)) == std::vector<int>{0, 4});
}

TEST_CASE(
	"pattern.generate applies Nudge, Randomize, Density and Variation to the selected steps across lanes", "[unit]")
{
	// Reference manual pp. 912, 923, docs/features/pattern-editor.md.
	Fixture f;
	const uint64_t patternId = f.pattern.at("id").get<uint64_t>();
	const auto generate = [&](Json parameters)
	{
		parameters["pattern"] = patternId;
		return f.call("pattern.generate", std::move(parameters));
	};
	f.pattern =
		f.call("pattern.set",
			 {{"pattern", patternId}, {"mode", "poly"},
				 {"lanes", {{{"pitch", 60}, {"steps", steps({0, 4})}}, {{"pitch", 64}, {"steps", steps({0, 8})}}}}})
			.at("pattern");

	// Nudge with a selection moves only those steps, on every selected lane, and says where they went.
	Json selection = {{{"pitch", 60}, {"index", 0}}, {{"pitch", 64}, {"index", 8}}};
	Json result = generate({{"generator", "nudge"}, {"direction", "right"}, {"selection", selection}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 60)) == std::vector<int>{1, 4});
	CHECK(indexesOf(laneOf(result.at("pattern"), 64)) == std::vector<int>{0, 9});
	CHECK(result.at("selection") == Json(Json::array({{{"pitch", 60}, {"index", 1}}, {{"pitch", 64}, {"index", 9}}})));
	// A second nudge with the answer's selection moves the same steps again.
	result = generate({{"generator", "nudge"}, {"direction", "right"}, {"selection", result.at("selection")}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 60)) == std::vector<int>{2, 4});
	CHECK(indexesOf(laneOf(result.at("pattern"), 64)) == std::vector<int>{0, 10});
	// With a lane given, only that lane's selected steps move.
	result =
		generate({{"generator", "nudge"}, {"direction", "left"}, {"selection", result.at("selection")}, {"lane", 60}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 60)) == std::vector<int>{1, 4});
	CHECK(indexesOf(laneOf(result.at("pattern"), 64)) == std::vector<int>{0, 10});

	// Drum Randomization with a selection replaces or drops only the selected steps.
	f.pattern =
		f.call("pattern.set",
			 {{"pattern", patternId}, {"mode", "drum"},
				 {"lanes", {{{"pitch", 36}, {"steps", steps({0, 4})}}, {{"pitch", 38}, {"steps", steps({0, 8})}}}}})
			.at("pattern");
	selection = {{{"pitch", 36}, {"index", 0}}, {{"pitch", 38}, {"index", 8}}};
	result = generate(
		{{"generator", "randomize"}, {"density", 0.0}, {"instrument", "kick"}, {"seed", 1}, {"selection", selection}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 36)) == std::vector<int>{4});
	CHECK(indexesOf(laneOf(result.at("pattern"), 38)) == std::vector<int>{0});
	result = generate({{"generator", "randomize"}, {"density", 1.0}, {"instrument", "kick"}, {"seed", 1},
		{"selection", {{{"pitch", 36}, {"index", 4}}, {{"pitch", 38}, {"index", 0}}}}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 36)) == std::vector<int>{4});
	CHECK(indexesOf(laneOf(result.at("pattern"), 38)) == std::vector<int>{0});

	// Melodic Randomization with a selection keeps the pattern's other steps and lanes.
	f.pattern =
		f.call("pattern.set",
			 {{"pattern", patternId}, {"mode", "poly"},
				 {"lanes", {{{"pitch", 60}, {"steps", steps({0, 8})}}, {{"pitch", 64}, {"steps", steps({4})}}}}})
			.at("pattern");
	result = generate({{"generator", "randomize"}, {"ties", 0.0}, {"jumps", 0}, {"pitch", 60}, {"seed", 2},
		{"selection", {{{"pitch", 60}, {"index", 0}}, {{"pitch", 64}, {"index", 4}}}}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 60)) == std::vector<int>{0, 4, 8});
	CHECK(indexesOf(laneOf(result.at("pattern"), 64)).empty());
	CHECK(result.at("selection") == Json(Json::array({{{"pitch", 60}, {"index", 0}}, {{"pitch", 60}, {"index", 4}}})));

	// Density with a selection removes only its steps, and adds only on its lanes between its steps.
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId}, {"mode", "poly"},
						 {"lanes",
							 {{{"pitch", 60}, {"steps", steps({0, 4, 8})}}, {{"pitch", 64}, {"steps", steps({0, 8})}},
								 {{"pitch", 67}, {"steps", steps({2})}}}}})
					.at("pattern");
	result = generate({{"generator", "density"}, {"density", -1.0}, {"seed", 1},
		{"selection", {{{"pitch", 60}, {"index", 0}}, {{"pitch", 64}, {"index", 8}}}}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 60)) == std::vector<int>{4, 8});
	CHECK(indexesOf(laneOf(result.at("pattern"), 64)) == std::vector<int>{0});
	CHECK(indexesOf(laneOf(result.at("pattern"), 67)) == std::vector<int>{2});
	result = generate({{"generator", "density"}, {"density", 1.0}, {"seed", 1},
		{"selection", {{{"pitch", 60}, {"index", 0}}, {{"pitch", 64}, {"index", 8}}}}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 60)) == std::vector<int>{0, 4, 8});
	CHECK(indexesOf(laneOf(result.at("pattern"), 64)) == std::vector<int>{0, 8});
	CHECK(indexesOf(laneOf(result.at("pattern"), 67)) == std::vector<int>{2});

	// Variation changes the selected steps on both lanes only and returns their new places.
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId}, {"mode", "poly"},
						 {"lanes",
							 {{{"pitch", 60}, {"steps", steps({0})}}, {{"pitch", 64}, {"steps", steps({4})}},
								 {{"pitch", 72}, {"steps", steps({8})}}}}})
					.at("pattern");
	result = generate({{"generator", "variation"}, {"amount", 1.0}, {"seed", 3},
		{"selection", {{{"pitch", 60}, {"index", 0}}, {{"pitch", 64}, {"index", 4}}}}});
	CHECK(indexesOf(laneOf(result.at("pattern"), 72)) == std::vector<int>{8});
	CHECK(result.at("selection").size() == 2);
	CHECK(result.at("selection").at(0) == Json({{"pitch", 55}, {"index", 0}}));
}

TEST_CASE("pattern.randomizeParameter randomizes a parameter of a lane or its selected steps", "[unit]")
{
	// Reference manual p. 929, docs/features/pattern-editor.md.
	Fixture f;
	const uint64_t patternId = f.pattern.at("id").get<uint64_t>();
	const auto randomize = [&](Json parameters)
	{
		parameters["pattern"] = patternId;
		return f.call("pattern.randomizeParameter", std::move(parameters));
	};
	f.pattern = f.call("pattern.set",
					 {{"pattern", patternId}, {"mode", "poly"},
						 {"lanes",
							 {{{"pitch", 60},
								  {"steps", {{{"index", 0}, {"velocity", 90}}, {{"index", 4}, {"probability", 0.5}}}}},
								 {{"pitch", 64}, {"steps", {{{"index", 0}, {"velocity", 70}}}}}}}})
					.at("pattern");
	// Minimum and maximum of 50 set every step of lane 60 to 50; lane 64 stays.
	Json result = randomize({{"parameter", "velocity"}, {"minimum", 50.0}, {"maximum", 50.0}, {"lane", 60}});
	CHECK(stepAt(laneOf(result.at("pattern"), 60), 0).at("velocity") == 50);
	CHECK(stepAt(laneOf(result.at("pattern"), 60), 4).at("velocity") == 50);
	CHECK(stepAt(laneOf(result.at("pattern"), 64), 0).at("velocity") == 70);
	// A fractional parameter is rounded to two decimals, and a selection randomizes only its steps.
	result = randomize({{"parameter", "probability"}, {"minimum", 0.25}, {"maximum", 0.25},
		{"selection", {{{"pitch", 60}, {"index", 4}}}}});
	CHECK(stepAt(laneOf(result.at("pattern"), 60), 4).at("probability").get<double>() == Approx(0.25));
	CHECK(result.at("selection") == Json(Json::array({{{"pitch", 60}, {"index", 4}}})));
	// A seed makes the values repeatable.
	const Json first =
		randomize({{"parameter", "gate"}, {"minimum", 0.05}, {"maximum", 0.95}, {"lane", 60}, {"seed", 7}});
	const Json second =
		randomize({{"parameter", "gate"}, {"minimum", 0.05}, {"maximum", 0.95}, {"lane", 60}, {"seed", 7}});
	CHECK(first.at("pattern") == second.at("pattern"));
	CHECK(stepAt(laneOf(first.at("pattern"), 60), 0).at("gate").get<double>() >= 0.05);
	// One undo step each, and the checks.
	f.call("history.undo");
	f.call("history.undo");
	CHECK(stepAt(laneOf(f.patternJson(patternId), 60), 4).at("probability").get<double>() == Approx(0.5));
	CHECK_THAT(f.fails("pattern.randomizeParameter",
				   {{"pattern", patternId}, {"parameter", "velocity"}, {"minimum", 100.0}, {"maximum", 50.0}}),
		ContainsSubstring("minimum"));
	CHECK_THAT(f.fails("pattern.randomizeParameter",
				   {{"pattern", patternId}, {"parameter", "velocity"}, {"minimum", 0.0}, {"maximum", 50.0}}),
		ContainsSubstring("velocity"));
	CHECK_THAT(f.fails("pattern.randomizeParameter",
				   {{"pattern", patternId}, {"parameter", "bogus"}, {"minimum", 1.0}, {"maximum", 50.0}}),
		ContainsSubstring("parameter"));
}

TEST_CASE("step input into the pattern editor inserts, ties and moves its cursor on", "[unit]")
{
	// Reference manual p. 920, docs/features/pattern-editor.md.
	Fixture f;
	const uint64_t patternId = f.pattern.at("id").get<uint64_t>();
	f.pattern = f.call("pattern.set", {{"pattern", patternId}, {"mode", "poly"}}).at("pattern");
	f.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.call("editor.get", {{"editor", "window"}}).at("content") == "pattern");
	f.call("editor.set", {{"editor", "window"}, {"stepInput", true}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 0);
	// A note adds a step at the cursor and moves it on; a chord adds a step per pitch.
	const Json added =
		f.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 60}, {"velocity", 0.5}}})}});
	CHECK(added.at("steps") == Json(Json::array({{{"pitch", 60}, {"index", 0}}})));
	CHECK(stepAt(laneOf(added.at("pattern"), 60), 0).at("velocity") == 64);
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 1);
	const Json chord =
		f.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 60}}, {{"pitch", 64}}})}});
	CHECK(chord.at("steps").size() == 2);
	CHECK(indexesOf(laneOf(chord.at("pattern"), 60)) == std::vector<int>{0, 1});
	CHECK(indexesOf(laneOf(chord.at("pattern"), 64)) == std::vector<int>{1});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 2);
	// With steps, the step ties the cells it covers and the cursor moves on by its length.
	f.call("editor.set", {{"editor", "window"}, {"stepPosition", 4}});
	const Json tied =
		f.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 67}}})}, {"steps", 2}});
	CHECK(stepAt(laneOf(tied.at("pattern"), 67), 4).at("length") == 3);
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 7);
	// The arrow keys move the cursor, wrapping around the pattern.
	f.call("editor.set", {{"editor", "window"}, {"stepPosition", 0}});
	CHECK(f.call("editor.step", {{"editor", "window"}, {"steps", -1}}).at("stepPosition") == 15);
	CHECK(f.call("editor.step", {{"editor", "window"}, {"steps", 2}}).at("stepPosition") == 1);
	// In mono mode only the lowest note goes in; drum patterns refuse step input.
	f.call("pattern.set", {{"pattern", patternId}, {"mode", "mono"}, {"lanes", Json::array()}});
	f.call("editor.set", {{"editor", "window"}, {"stepPosition", 8}});
	const Json mono =
		f.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 60}}, {{"pitch", 64}}})}});
	CHECK(indexesOf(laneOf(mono.at("pattern"), 60)) == std::vector<int>{8});
	CHECK(laneOf(mono.at("pattern"), 64).is_null());
	// A shorter Number of Steps can leave the cursor beyond the pattern: editor.input wraps it around the pattern.
	f.call("pattern.set", {{"pattern", patternId}, {"length", 8}});
	f.call("editor.set", {{"editor", "window"}, {"stepPosition", 10}});
	const Json wrapped = f.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 60}}})}});
	CHECK(stepAt(laneOf(wrapped.at("pattern"), 60), 2).is_object());
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 3);
	// The key editor's step cursor is in ticks; a content that becomes the pattern starts at its first step.
	f.call("editor.set", {{"editor", "window"}, {"content", "key"}, {"stepInput", true}});
	f.call("editor.set", {{"editor", "window"}, {"stepPosition", 480}});
	f.call("editor.set", {{"editor", "window"}, {"content", "pattern"}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 0);
	f.call("pattern.set", {{"pattern", patternId}, {"mode", "drum"}, {"length", 16}});
	f.call("editor.set", {{"editor", "window"}, {"stepPosition", 0}});
	CHECK_THAT(f.fails("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 36}}})}}),
		ContainsSubstring("melodic"));
}
