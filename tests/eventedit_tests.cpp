// SPDX-License-Identifier: GPL-3.0-or-later
// Editing parts and events (#85): the event.* commands on audio events and MIDI parts, shared copies and locks; and
// range editing (#88), the range.* commands on audio, MIDI and automation.
// tests/eventediting_tests.cpp drives the same commands through the event display's gestures.
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using gnubase::engine::Client;
using gnubase::engine::Engine;
using gnubase::engine::Json;

namespace
{
	constexpr int64_t g_quarter = gnubase::time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;
	constexpr int64_t g_second = 48000; // a quarter is half a second at 120 BPM

	struct Fixture
	{
		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const gnubase::engine::Result result = client.call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, const Json& parameters)
		{
			const gnubase::engine::Result result = client.call(command, parameters);
			// Not REQUIRE_FALSE: Catch2's Normal | FalseTest trips clang-analyzer's EnumCastOutOfRange check
			REQUIRE(!result.ok());
			return result.error;
		}

		int64_t track(const char* type, const char* timeBase = "musical")
		{
			return call("track.add", {{"type", type}, {"timeBase", timeBase}}).at("track").at("id").get<int64_t>();
		}

		// An audio event at second 1 playing seconds 2 to 4 of a 10 second clip, on a linear audio track.
		int64_t audioEvent(int64_t onTrack)
		{
			const Json media = call(
				"media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 10 * g_second}})
								   .at("media");
			const Json clip = call("clip.add", {{"media", media.at("id")}}).at("clip");
			return call("audioEvent.add",
				{{"track", onTrack}, {"clip", clip.at("id")}, {"position", g_second}, {"offset", 2 * g_second},
					{"length", 2 * g_second}})
				.at("event")
				.at("id")
				.get<int64_t>();
		}

		// A one-bar part at bar 2 with a note on every quarter.
		int64_t part(int64_t onTrack)
		{
			const int64_t id = call("midiPart.add", {{"track", onTrack}, {"position", g_bar}, {"length", g_bar}})
								   .at("part")
								   .at("id")
								   .get<int64_t>();
			Json notes = Json::array();
			for (int64_t i = 0; i < 4; ++i)
				notes.push_back(
					{{"position", i * g_quarter}, {"length", g_quarter}, {"pitch", 60 + i}, {"velocity", 1.0}});
			call("note.add", {{"part", id}, {"notes", notes}});
			return id;
		}

		Json object(const char* kind, const Json& id)
		{
			const Json project = call("project.get");
			for (const Json& item : project.at(kind))
				if (item.at("id") == id)
					return item;
			FAIL("no " << kind << " " << id);
		}

		Json audio(const Json& id) { return object("audioEvents", id); }
		Json midi(const Json& id) { return object("midiParts", id); }

		size_t count(const char* kind) { return call("project.get").at(kind).size(); }

		// The sample a tick lies in on a musical track: where a part at that tick starts in samples.
		int64_t sampleOf(int64_t track, int64_t tick)
		{
			const Json id =
				call("midiPart.add", {{"track", track}, {"position", tick}, {"length", g_quarter}}).at("part").at("id");
			const auto start = call("event.get", {{"events", {id}}}).at("events").at(0).at("start").get<int64_t>();
			call("event.remove", {{"events", {id}}});
			return start;
		}

		// The first (direction -1) or last (1) tick that lies in the sample a tick lies in, on a musical track.
		int64_t sampleEdge(int64_t track, int64_t tick, int64_t direction)
		{
			const auto startAt = [this, track](int64_t at) { return sampleOf(track, at); };
			const int64_t sample = startAt(tick);
			// Out of the sample by doubling the step, then back to its edge by halving it.
			int64_t inside = 0;
			int64_t outside = 1;
			while (startAt(tick + (direction * outside)) == sample)
			{
				inside = outside;
				outside *= 2;
			}
			while (outside - inside > 1)
			{
				const int64_t middle = (inside + outside) / 2;
				(startAt(tick + (direction * middle)) == sample ? inside : outside) = middle;
			}
			return tick + (direction * inside);
		}

		// The tick nearest to a sample, as a range edge there lies in ticks: where range.split cuts a part there, on
		// an empty musical track.
		int64_t tickAt(int64_t track, int64_t sample)
		{
			const Json id =
				call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 1000 * g_bar}}).at("part").at("id");
			call("range.split", {{"start", sample}, {"end", sample}, {"tracks", {track}}});
			int64_t tick = -1;
			const Json parts = call("project.get").at("midiParts");
			for (const Json& part : parts)
				if (part.at("track") == track && part.at("id") != id)
					tick = part.at("position").get<int64_t>();
			call("history.undo");
			call("event.remove", {{"events", {id}}});
			REQUIRE(tick > 0);
			return tick;
		}

		// An automation lane's points in the order it lists them: position, value and whether it is a terminator.
		std::vector<std::tuple<int64_t, double, bool>> points(int64_t lane)
		{
			std::vector<std::tuple<int64_t, double, bool>> list;
			const Json lanes = call("automationLane.list").at("lanes");
			for (const Json& each : lanes)
				if (each.at("id") == lane)
					for (const Json& point : each.at("points"))
						list.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>(),
							point.value("terminator", false));
			return list;
		}

		// The ids of an automation lane's points.
		std::set<int64_t> pointIds(int64_t lane)
		{
			std::set<int64_t> ids;
			const Json lanes = call("automationLane.list").at("lanes");
			for (const Json& each : lanes)
				if (each.at("id") == lane)
					for (const Json& point : each.at("points"))
						ids.insert(point.at("id").get<int64_t>());
			return ids;
		}

		// Whether an automation lane has a point at a position with a value.
		bool hasPoint(int64_t lane, int64_t position, double value)
		{
			const Json lanes = call("automationLane.list").at("lanes");
			for (const Json& each : lanes)
				if (each.at("id") == lane)
					for (const Json& point : each.at("points"))
						if (point.at("position") == position && point.at("value") == value)
							return true;
			return false;
		}

		Engine engine;
		Client client{engine};
	};
}

TEST_CASE("event.move moves events and parts by samples or ticks, onto tracks of their type", "[unit]")
{
	Fixture f;
	const int64_t audioTrack = f.track("audio", "linear");
	const int64_t otherAudio = f.track("audio");
	const int64_t midiTrack = f.track("midi");
	const int64_t event = f.audioEvent(audioTrack);
	const int64_t part = f.part(midiTrack);

	// Both by half a second: samples on the linear track, the same time in ticks on the musical one.
	f.call("event.move", {{"events", {event, part}}, {"delta", g_second / 2}});
	CHECK(f.audio(event).at("position") == g_second + (g_second / 2));
	CHECK(f.midi(part).at("position") == g_bar + g_quarter);
	CHECK(f.midi(part).at("length") == g_bar);

	// Ticks are exact; a step back undoes the move as one step.
	f.call("event.move", {{"events", {part}}, {"ticks", -g_quarter}});
	CHECK(f.midi(part).at("position") == g_bar);
	f.call("history.undo");
	CHECK(f.midi(part).at("position") == g_bar + g_quarter);

	// Onto another audio track, which counts in ticks.
	f.call("event.move", {{"events", {event}}, {"track", otherAudio}});
	CHECK(f.audio(event).at("track") == otherAudio);
	CHECK(f.audio(event).at("position") == 3 * g_quarter);

	CHECK_THAT(f.fails("event.move", {{"events", {part}}, {"track", audioTrack}}),
		ContainsSubstring("MIDI or instrument track"));
	CHECK_THAT(f.fails("event.move", {{"events", {part}}, {"delta", -10 * g_second}}),
		ContainsSubstring("before the project start"));
	CHECK_THAT(f.fails("event.move", {{"events", {part}}, {"delta", 1}, {"ticks", 1}}), ContainsSubstring("not both"));
	CHECK_THAT(f.fails("event.move", {{"events", {12345}}}), ContainsSubstring("no audio event or part"));

	// Locked events stay where they are, and a failed command changes nothing.
	f.call("event.set", {{"events", {event}}, {"lock", true}});
	CHECK(f.audio(event).at("lock") == true);
	CHECK_THAT(f.fails("event.move", {{"events", {part, event}}, {"delta", g_second}}), ContainsSubstring("locked"));
	CHECK(f.midi(part).at("position") == g_bar + g_quarter);
	// Nor do they go onto another lane (reference manual p. 276), unless the same event.set unlocks them.
	CHECK_THAT(f.fails("event.set", {{"events", {part, event}}, {"lane", 1}}), ContainsSubstring("locked"));
	CHECK(f.midi(part).at("lane") == 0);
	f.call("event.set", {{"events", {event}}, {"lane", 0}}); // the lane they are on
	f.call("event.set", {{"events", {event}}, {"lock", false}, {"lane", 1}});
	CHECK(f.audio(event).at("lane") == 1);
	// An event the same call locks isn't locked yet.
	f.call("event.set", {{"events", {event}}, {"lock", true}, {"lane", 2}});
	CHECK(f.audio(event).at("lane") == 2);
	CHECK(f.audio(event).at("lock") == true);
}

TEST_CASE("event.copy and event.duplicate make real and shared copies", "[unit]")
{
	Fixture f;
	const int64_t audioTrack = f.track("audio", "linear");
	const int64_t midiTrack = f.track("instrument");
	const int64_t event = f.audioEvent(audioTrack);
	const int64_t part = f.part(midiTrack);

	// A copy of the audio event plays the same clip; a real copy of the part has notes of its own.
	const Json copies = f.call("event.copy", {{"events", {event, part}}, {"ticks", 2 * g_bar}}).at("events");
	REQUIRE(copies.size() == 2);
	CHECK(f.audio(copies[0]).at("clip") == f.audio(event).at("clip"));
	CHECK(f.audio(copies[0]).at("position") == g_second + (4 * g_second));
	const Json realCopy = f.midi(copies[1]);
	CHECK(realCopy.at("position") == 3 * g_bar);
	CHECK(realCopy.at("shared") == 0);
	REQUIRE(realCopy.at("notes").size() == 4);
	CHECK(realCopy.at("notes")[0].at("id") != f.midi(part).at("notes")[0].at("id"));

	// Repeating three times: shared copies one bar apart, all in one group.
	const Json repeated = f.call("event.duplicate", {{"events", {part}}, {"count", 3}, {"shared", true}}).at("events");
	REQUIRE(repeated.size() == 3);
	for (int64_t i = 0; i < 3; ++i)
	{
		const Json copy = f.midi(repeated[i]);
		CHECK(copy.at("position") == g_bar * (i + 2));
		CHECK(copy.at("shared") != 0);
		CHECK(copy.at("shared") == f.midi(part).at("shared"));
	}

	// Editing one edits all of them; the real copy keeps its notes.
	const int64_t note = f.midi(repeated[1]).at("notes")[0].at("id").get<int64_t>();
	f.call("note.set", {{"part", repeated[1]}, {"notes", {{{"id", note}, {"pitch", 72}}}}});
	CHECK(f.midi(part).at("notes")[0].at("pitch") == 72);
	CHECK(f.midi(repeated[2]).at("notes")[0].at("pitch") == 72);
	CHECK(f.midi(copies[1]).at("notes")[0].at("pitch") == 60);
	f.call(
		"note.add", {{"part", part}, {"notes", {{{"position", 0}, {"length", 10}, {"pitch", 30}, {"velocity", 1.0}}}}});
	CHECK(f.midi(repeated[0]).at("notes").size() == 5);
	f.call("history.undo");
	CHECK(f.midi(repeated[0]).at("notes").size() == 4);

	// A real copy goes its own way; a last copy alone is a part like any other.
	f.call("event.toRealCopy", {{"events", {repeated[0], repeated[1]}}});
	CHECK(f.midi(repeated[0]).at("shared") == 0);
	f.call("event.remove", {{"events", {repeated[2]}}});
	CHECK(f.midi(part).at("shared") == 0);

	// An audio event's real copy plays a clip of its own.
	const size_t clips = f.count("clips");
	f.call("event.toRealCopy", {{"events", {copies[0]}}});
	CHECK(f.count("clips") == clips + 1);
	CHECK(f.audio(copies[0]).at("clip") != f.audio(event).at("clip"));

	// One frame of a 192 kHz clip is no samples long at 48 kHz: its copies would all lie on top of it.
	const Json media =
		f.call("media.add", {{"path", "fast.wav"}, {"sampleRate", 192000}, {"channels", 1}, {"length", 192000}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json tiny =
		f.call("audioEvent.add", {{"track", audioTrack}, {"clip", clip.at("id")}, {"position", 0}, {"length", 1}})
			.at("event")
			.at("id");
	const size_t events = f.count("audioEvents");
	CHECK_THAT(f.fails("event.duplicate", {{"events", {tiny}}, {"count", 3}}), ContainsSubstring("too short"));
	CHECK(f.count("audioEvents") == events);
}

TEST_CASE("A transaction keeps every shared copy's edit, as one undo step", "[unit]")
{
	Fixture f;
	const int64_t original = f.part(f.track("midi"));
	const int64_t copy = f.call("event.copy", {{"events", {original}}, {"ticks", g_bar}, {"shared", true}})
							 .at("events")[0]
							 .get<int64_t>();
	const Json notes = f.midi(original).at("notes");
	const Json added = {{"position", 0}, {"length", 10}, {"pitch", 30}, {"velocity", 1.0}};
	const auto edit = [](const char* command, int64_t part, const Json& changes)
	{ return Json{{"command", command}, {"parameters", {{"part", part}, {"notes", changes}}}}; };

	// Different notes in each copy, then a note added to one copy that the next command edits in the other.
	const Json result = f.call("history.transaction",
		{{"description", "Edit both"},
			{"commands",
				{edit("note.set", original, {{{"id", notes[0].at("id")}, {"pitch", 72}}}),
					edit("note.set", copy, {{{"id", notes[1].at("id")}, {"pitch", 73}}}),
					edit("note.add", copy, Json::array({added})),
					{{"command", "midi.fixVelocities"}, {"parameters", {{"parts", {original}}, {"velocity", 0.5}}}}}}});
	const Json newNote = result.at("results")[2].at("notes")[0].at("id");

	for (const int64_t part : {original, copy})
	{
		const Json now = f.midi(part).at("notes");
		REQUIRE(now.size() == 5);
		CHECK(now[0].at("pitch") == 72);
		CHECK(now[1].at("pitch") == 73);
		CHECK(now[4].at("id") == newNote);
		for (const Json& note : now)
			CHECK(note.at("velocity").get<double>() < 0.6);
	}
	CHECK(f.midi(original).at("notes") == f.midi(copy).at("notes"));

	// One step undoes both copies' edits.
	f.call("history.undo");
	CHECK(f.midi(original).at("notes") == notes);
	CHECK(f.midi(copy).at("notes") == notes);
}

TEST_CASE("A transaction syncs parts that become or stop being shared in it, and leaves other parts alone", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("midi");
	const int64_t otherTrack = f.track("midi");
	const int64_t original = f.part(track);
	const int64_t alone =
		f.call("event.copy", {{"events", {original}}, {"ticks", 2 * g_bar}}).at("events")[0].get<int64_t>();
	const int64_t leaving = f.part(otherTrack);
	const int64_t staying = f.call("event.copy", {{"events", {leaving}}, {"ticks", 2 * g_bar}, {"shared", true}})
								.at("events")[0]
								.get<int64_t>();
	const Json notes = f.midi(original).at("notes");
	const Json aloneNotes = f.midi(alone).at("notes");
	const Json stayingNotes = f.midi(staying).at("notes");
	const auto setPitch = [](int64_t part, const Json& note, int pitch)
	{
		return Json{{"command", "note.set"},
			{"parameters", {{"part", part}, {"notes", {{{"id", note.at("id")}, {"pitch", pitch}}}}}}};
	};
	const auto pitches = [&f](int64_t part)
	{
		const Json midiPart = f.midi(part);
		std::vector<int> result;
		result.reserve(midiPart.at("notes").size());
		for (const Json& note : midiPart.at("notes"))
			result.push_back(note.at("pitch").get<int>());
		return result;
	};
	const Json before = f.call("project.get").at("midiParts");

	// The original's first edit is its own; it becomes shared, and its next edit reaches the new copy. Its real copy
	// keeps its notes and edits only itself. Once one of two copies is a real copy, the other edits only itself too.
	const Json result = f.call("history.transaction",
		{{"description", "Edit"},
			{"commands",
				{setPitch(original, notes[0], 70),
					{{"command", "event.copy"},
						{"parameters", {{"events", {original}}, {"ticks", 4 * g_bar}, {"shared", true}}}},
					setPitch(original, notes[1], 71), setPitch(alone, aloneNotes[2], 50),
					{{"command", "event.toRealCopy"}, {"parameters", {{"events", {leaving}}}}},
					setPitch(staying, stayingNotes[3], 40)}}});
	const int64_t copy = result.at("results")[1].at("events")[0].get<int64_t>();
	CHECK(f.midi(original).at("shared") != 0);
	CHECK(f.midi(copy).at("shared") == f.midi(original).at("shared"));
	CHECK(pitches(original) == std::vector<int>{70, 71, 62, 63});
	CHECK(f.midi(copy).at("notes") == f.midi(original).at("notes"));
	CHECK(f.midi(alone).at("shared") == 0);
	CHECK(pitches(alone) == std::vector<int>{60, 61, 50, 63});
	CHECK(f.midi(leaving).at("shared") == 0);
	CHECK(f.midi(staying).at("shared") == 0);
	CHECK(pitches(leaving) == std::vector<int>{60, 61, 62, 63});
	CHECK(pitches(staying) == std::vector<int>{60, 61, 62, 40});

	// The copy, which shares the original's note ids, edits the original in a transaction of its own.
	f.call("history.transaction", {{"description", "Edit the copy"}, {"commands", {setPitch(copy, notes[2], 72)}}});
	CHECK(pitches(original) == std::vector<int>{70, 71, 72, 63});
	CHECK(f.midi(copy).at("notes") == f.midi(original).at("notes"));
	CHECK(pitches(alone) == std::vector<int>{60, 61, 50, 63});

	// Each transaction is one undo step, and redo brings back the same parts and notes.
	const Json after = f.call("project.get").at("midiParts");
	f.call("history.undo");
	const Json afterFirst = f.call("project.get").at("midiParts");
	CHECK(pitches(original) == std::vector<int>{70, 71, 62, 63});
	CHECK(f.midi(copy).at("notes") == f.midi(original).at("notes"));
	f.call("history.undo");
	CHECK(f.call("project.get").at("midiParts") == before);
	f.call("history.redo");
	CHECK(f.call("project.get").at("midiParts") == afterFirst);
	f.call("history.redo");
	CHECK(f.call("project.get").at("midiParts") == after);
}

TEST_CASE("A shared copy left alone by a removal in a transaction edits only itself", "[unit]")
{
	Fixture f;
	const int64_t original = f.part(f.track("midi"));
	const int64_t copy = f.call("event.copy", {{"events", {original}}, {"ticks", g_bar}, {"shared", true}})
							 .at("events")[0]
							 .get<int64_t>();
	const Json notes = f.midi(original).at("notes");
	const Json before = f.call("project.get").at("midiParts");

	f.call("history.transaction",
		{{"description", "Remove and edit"},
			{"commands",
				{{{"command", "event.remove"}, {"parameters", {{"events", {original}}}}},
					{{"command", "note.set"},
						{"parameters", {{"part", copy}, {"notes", {{{"id", notes[0].at("id")}, {"pitch", 70}}}}}}}}}});
	CHECK(f.count("midiParts") == 1);
	CHECK(f.midi(copy).at("shared") == 0);
	CHECK(f.midi(copy).at("notes")[0].at("pitch") == 70);

	f.call("history.undo");
	CHECK(f.call("project.get").at("midiParts") == before);
}

TEST_CASE("Only shared parts are copied for comparing shared copies", "[unit]")
{
	using gnubase::engine::MidiPart;
	using gnubase::engine::ObjectId;

	// A dense part that isn't shared, beside a group of two copies.
	gnubase::engine::Project project;
	std::map<ObjectId, MidiPart>& parts = project.midiParts;
	MidiPart dense;
	dense.id = 1;
	for (ObjectId note = 1; note <= 1000; ++note)
		dense.notes[note].id = note;
	parts[dense.id] = dense;
	for (const ObjectId id : {ObjectId{2}, ObjectId{3}})
	{
		MidiPart copy;
		copy.id = id;
		copy.shared = 7;
		copy.notes[1].id = 1;
		parts[id] = copy;
	}

	// Of audio parts, the shared ones with their events.
	project.audioParts[4].id = 4;
	project.audioParts[5].id = 5;
	project.audioParts[5].shared = 8;
	project.audioEvents[6].part = 4;
	project.audioEvents[9].part = 5;

	const gnubase::engine::SharedParts snapshot = gnubase::engine::sharedPartsOf(project);
	REQUIRE(snapshot.midiParts.size() == 2);
	CHECK(snapshot.midiParts.count(1) == 0);
	CHECK(snapshot.midiParts.at(2).shared == 7);
	CHECK(snapshot.midiParts.at(3).notes.size() == 1);
	CHECK(snapshot.audioParts.size() == 1);
	CHECK(snapshot.audioParts.count(5) == 1);
	CHECK(snapshot.audioEvents.size() == 1);
	CHECK(snapshot.audioEvents.count(9) == 1);
	CHECK(gnubase::engine::sharedPartsOf(gnubase::engine::Project()).midiParts.empty());
}

TEST_CASE("event.resize moves the start or the end, revealing content or moving it", "[unit]")
{
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	const int64_t part = f.part(f.track("midi"));

	// Normal sizing: the start half a second earlier reveals half a second more of the clip.
	f.call("event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", -g_second / 2}});
	Json audio = f.audio(event);
	CHECK(audio.at("position") == g_second / 2);
	CHECK(audio.at("offset") == (2 * g_second) - (g_second / 2));
	CHECK(audio.at("length") == (2 * g_second) + (g_second / 2));

	// The end stops at the clip's end, the start at its beginning.
	f.call("event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 100 * g_second}});
	CHECK(f.audio(event).at("offset").get<int64_t>() + f.audio(event).at("length").get<int64_t>() == 10 * g_second);
	f.call("event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", -100 * g_second}});
	CHECK(f.audio(event).at("position") == 0);
	CHECK(f.audio(event).at("offset") == (2 * g_second) - g_second);

	// Sizing moves contents: the offset stays at the start.
	const Json before = f.audio(event);
	f.call("event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", g_second}, {"mode", "moveContents"}});
	CHECK(f.audio(event).at("offset") == before.at("offset"));
	CHECK(f.audio(event).at("position") == g_second);
	CHECK(f.audio(event).at("length") == before.at("length").get<int64_t>() - g_second);

	// A part's start a quarter later: its notes keep their time, the first one is outside and hidden.
	f.call("event.resize", {{"events", {part}}, {"edge", "start"}, {"ticks", g_quarter}});
	Json midi = f.midi(part);
	CHECK(midi.at("position") == g_bar + g_quarter);
	CHECK(midi.at("length") == 3 * g_quarter);
	REQUIRE(midi.at("notes").size() == 3);
	CHECK(midi.at("notes")[0].at("position") == 0);
	CHECK(midi.at("notes")[0].at("pitch") == 61);

	// Its end a quarter later with the contents: the notes move with it.
	f.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"ticks", g_quarter}, {"mode", "moveContents"}});
	midi = f.midi(part);
	CHECK(midi.at("length") == g_bar);
	REQUIRE(midi.at("notes").size() == 4); // and the hidden one shows again
	CHECK(midi.at("notes")[0].at("position") == 0);
	CHECK(midi.at("notes")[1].at("position") == g_quarter);
}

TEST_CASE("event.resize from the start hides a MIDI part's notes and controllers and shows them again", "[integration]")
{
	// #2958. A bar at bar 2 with a note on every quarter, the second one long, and a controller on every quarter.
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t track = f.track("midi");
	const int64_t part = f.part(track);
	f.call("note.set",
		{{"part", part}, {"notes", {{{"id", f.midi(part).at("notes")[1].at("id")}, {"length", 2 * g_quarter}}}}});
	Json controllers = Json::array();
	for (int64_t i = 0; i < 4; ++i)
		controllers.push_back({{"position", i * g_quarter}, {"type", "controller"}, {"number", 1}, {"value", 0.5}});
	f.call("controller.add", {{"part", part}, {"controllers", controllers}});
	const Json before = f.midi(part);
	const auto size = [&f](int64_t id, const char* edge, int64_t by)
	{ f.call("event.resize", {{"events", {id}}, {"edge", edge}, {"ticks", by}}); };
	const std::string file = (dir.path() / "hidden.dawproject").u8string();

	size(part, "start", 3 * g_quarter / 2);
	const Json sized = f.midi(part);
	// The long note started before the new start: it is hidden whole, as the reference doesn't play it either.
	REQUIRE(sized.at("notes").size() == 2);
	CHECK(sized.at("notes")[0].at("position") == g_quarter / 2);
	CHECK(sized.at("controllers").size() == 2);
	REQUIRE(sized.at("hiddenNotes").size() == 2);
	CHECK(sized.at("hiddenNotes")[0].at("position") == -3 * g_quarter / 2);
	CHECK(sized.at("hiddenNotes")[1].at("length") == 2 * g_quarter);
	CHECK(sized.at("hiddenControllers").size() == 2);

	SECTION("sized back, also in steps, after undo and redo and after a save and a load")
	{
		size(part, "start", -g_quarter);
		CHECK(f.midi(part).at("notes").size() == 3);
		f.call("history.undo");
		CHECK(f.midi(part) == sized);
		f.call("history.undo");
		CHECK(f.midi(part) == before);
		f.call("history.redo");
		CHECK(f.midi(part) == sized);
		f.call("project.save", {{"path", file}});
		f.call("project.new");
		f.call("project.load", {{"path", file}});
		CHECK(f.midi(part) == sized);
		size(part, "start", -3 * g_quarter / 2);
		CHECK(f.midi(part) == before);
	}
	SECTION("they don't play")
	{
		const gnubase::engine::RenderSnapshot& snapshot = f.engine.renderSnapshots().acquire();
		REQUIRE(snapshot.channels.size() == 1);
		REQUIRE(snapshot.channels[0].notes.size() == 2);
		CHECK(snapshot.channels[0].notes[0].pitch == 62);
		CHECK(snapshot.channels[0].controllers.size() == 2);
	}
	SECTION("they aren't exported")
	{
		f.call("project.save", {{"path", file}});
		const std::string xml = gnubase::test::readZip(file).at("project.xml");
		size_t notes = 0;
		for (size_t at = xml.find("<Note "); at != std::string::npos; at = xml.find("<Note ", at + 1))
			++notes;
		CHECK(notes == 2);
		const std::string midi = (dir.path() / "hidden.mid").u8string();
		f.call("midiFile.export", {{"path", midi}});
		f.call("project.new");
		f.call("midiFile.import", {{"path", midi}});
		REQUIRE(f.count("midiParts") == 1);
		CHECK(f.call("project.get").at("midiParts")[0].at("notes").size() == 2);
	}
	SECTION("no command edits them")
	{
		CHECK_THAT(f.fails("note.set",
					   {{"part", part}, {"notes", {{{"id", sized.at("hiddenNotes")[0].at("id")}, {"pitch", 1}}}}}),
			ContainsSubstring("no note"));
		f.call("midi.transpose", {{"parts", {part}}, {"semitones", 12}});
		size(part, "start", -3 * g_quarter / 2);
		const Json notes = f.midi(part).at("notes");
		REQUIRE(notes.size() == 4);
		CHECK(notes[0].at("pitch") == 60);
		CHECK(notes[1].at("pitch") == 61);
		CHECK(notes[2].at("pitch") == 74);
	}
	SECTION("copies, also shared ones, a split and a glue keep them")
	{
		const Json shared =
			f.call("event.copy", {{"events", {part}}, {"ticks", 2 * g_bar}, {"shared", true}}).at("events")[0];
		CHECK(f.midi(shared).at("hiddenNotes") == sized.at("hiddenNotes"));
		const Json copy = f.call("event.copy", {{"events", {part}}, {"ticks", 4 * g_bar}}).at("events")[0];
		CHECK(f.midi(copy).at("hiddenNotes")[0].at("id") != sized.at("hiddenNotes")[0].at("id"));
		size(copy.get<int64_t>(), "start", -3 * g_quarter / 2);
		CHECK(f.midi(copy).at("notes").size() == 4);

		const Json right = f.call("event.split", {{"events", {copy}}, {"positions", {11 * g_second}}}).at("events")[0];
		CHECK(!f.midi(right).contains("hiddenNotes"));
		f.call("history.undo");
		// Sized for its own sake, a shared copy leaves its group and shows its own.
		size(shared.get<int64_t>(), "start", -3 * g_quarter / 2);
		CHECK(f.midi(shared).at("notes").size() == 4);
		CHECK(f.midi(part).at("notes") == sized.at("notes"));

		// The glued part keeps what the first part hides; what a later one hides doesn't play in it either.
		const Json last = f.call("event.copy", {{"events", {part}}, {"ticks", 8 * g_bar}}).at("events")[0];
		f.call("event.glue", {{"events", {part, last}}});
		CHECK(f.midi(part).at("notes").size() == 4);
		CHECK(f.midi(part).at("hiddenNotes").size() == 2);
		size(part, "start", -3 * g_quarter / 2);
		CHECK(f.midi(part).at("notes").size() == 6);
	}
	SECTION("sizing with time stretch stretches them too")
	{
		f.call("event.resize",
			{{"events", {part}}, {"edge", "end"}, {"ticks", 5 * g_quarter / 2}, {"mode", "timeStretch"}});
		const Json longer = f.midi(part);
		CHECK(longer.at("hiddenNotes")[0].at("position") == -3 * g_quarter);
		CHECK(longer.at("hiddenControllers")[1].at("position") == -g_quarter);
	}
}

// Sizing Applies Time Stretch (#2872).
TEST_CASE("event.resize with time stretch moves and stretches a MIDI part's contents", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("midi");
	const int64_t part = f.part(track); // a bar at bar 2, a note on every quarter
	const Json notes = f.midi(part).at("notes");
	f.call("note.set",
		{{"part", part},
			{"notes",
				{{{"id", notes[1].at("id")},
					{"expressions", {{{"type", "volume"}, {"position", g_quarter / 2}, {"value", 0.5}}}}}}}});
	const auto controller = [](int64_t position) -> Json
	{ return {{"position", position}, {"type", "controller"}, {"number", 1}, {"value", 0.5}}; };
	f.call("controller.add", {{"part", part}, {"controllers", {controller(3 * g_quarter), controller(5 * g_quarter)}}});
	const int64_t copy = f.call("event.copy", {{"events", {part}}, {"ticks", 4 * g_bar}, {"shared", true}})
							 .at("events")[0]
							 .get<int64_t>();
	const Json before = f.midi(part);

	// To two bars: everything at twice its distance from the start, twice as long; hidden controllers too.
	f.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"ticks", g_bar}, {"mode", "timeStretch"}});
	const Json longer = f.midi(part);
	CHECK(longer.at("position") == g_bar);
	CHECK(longer.at("length") == 2 * g_bar);
	REQUIRE(longer.at("notes").size() == 4);
	for (int64_t i = 0; i < 4; ++i)
	{
		CHECK(longer.at("notes")[static_cast<size_t>(i)].at("position") == 2 * i * g_quarter);
		CHECK(longer.at("notes")[static_cast<size_t>(i)].at("length") == 2 * g_quarter);
	}
	CHECK(longer.at("notes")[1].at("expressions")[0].at("position") == g_quarter);
	CHECK(longer.at("controllers")[0].at("position") == 6 * g_quarter);
	CHECK(longer.at("controllers")[1].at("position") == 10 * g_quarter);
	// The shared copy keeps its own.
	CHECK(f.midi(copy).at("notes")[1].at("position") == g_quarter);
	CHECK(longer.at("shared") == 0);
	f.call("history.undo");
	CHECK(f.midi(part) == before);

	// The start, half a bar later: the contents squeezed towards the end.
	f.call("event.resize", {{"events", {part}}, {"edge", "start"}, {"ticks", g_bar / 2}, {"mode", "timeStretch"}});
	CHECK(f.midi(part).at("position") == g_bar + (g_bar / 2));
	CHECK(f.midi(part).at("length") == g_bar / 2);
	CHECK(f.midi(part).at("notes")[3].at("position") == 3 * g_quarter / 2);
	CHECK(f.midi(part).at("notes")[3].at("length") == g_quarter / 2);
}

TEST_CASE("event.resize with time stretch stretches audio events, on a copy of a clip others play", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio", GENERATE("linear", "musical"));
	const int64_t event = f.audioEvent(track); // from 1 to 3 seconds on a linear track
	const Json first = f.audio(event);
	const int64_t other =
		f.call("event.copy", {{"events", {event}}, {"delta", 20 * g_second}}).at("events")[0].get<int64_t>();
	f.call("audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 1000}}}, {"fadeOut", {{"length", 2000}}}});
	const Json untouched = f.audio(other);
	const Json clips = f.call("project.get").at("clips");
	const Json before = f.audio(event);
	const auto start = [&f, event] { return f.call("event.get", {{"events", {event}}}).at("events")[0].at("start"); };
	const auto stretch = [&f](const Json& clip) { return f.object("clips", clip).at("warp").at("stretch"); };
	const auto startWas = start().get<int64_t>();

	// Its end to twice its length: the same section, half as fast, by a clip of its own.
	f.call("event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 2 * g_second}, {"mode", "timeStretch"}});
	const Json longer = f.audio(event);
	CHECK(longer.at("clip") != before.at("clip"));
	CHECK(stretch(longer.at("clip")) == 2.0);
	CHECK(longer.at("position") == before.at("position"));
	CHECK(longer.at("offset") == before.at("offset"));
	CHECK(longer.at("length") == before.at("length"));
	CHECK(longer.at("playedLength") == 4 * g_second);
	CHECK(longer.at("fadeIn").at("length") == 2000);
	CHECK(longer.at("fadeOut").at("length") == 4000);
	CHECK(f.audio(other) == untouched);
	CHECK(f.object("clips", before.at("clip")) == clips[0]);

	// Again, now on its own clip: back to the length it had, from the start, whose end stays.
	f.call("event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", 2 * g_second}, {"mode", "timeStretch"}});
	CHECK(f.audio(event).at("clip") == longer.at("clip"));
	CHECK(stretch(longer.at("clip")) == 1.0);
	CHECK(start() == startWas + (2 * g_second));
	CHECK(f.audio(event).at("fadeIn").at("length") == 1000);
	CHECK(f.count("clips") == 2);
	f.call("history.undo");
	CHECK(f.audio(event) == longer);

	// The stretcher's range stops the edge: 4 times as long, a quarter as long.
	f.call("event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 100 * g_second}, {"mode", "timeStretch"}});
	CHECK(f.audio(event).at("playedLength") == 8 * g_second);
	f.call(
		"event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", 100 * g_second}, {"mode", "timeStretch"}});
	CHECK(f.audio(event).at("playedLength") == g_second / 2);
	CHECK(start() == startWas + (8 * g_second) - (g_second / 2));

	f.call("history.undo");
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.audio(event) == before);
	CHECK(f.call("project.get").at("clips") == clips);
	// Both events at once: the clip has no other, and one stretch.
	f.call("event.resize",
		{{"events", {event, other}}, {"edge", "end"}, {"delta", 2 * g_second}, {"mode", "timeStretch"}});
	CHECK(f.count("clips") == 1);
	CHECK(f.audio(event).at("playedLength") == 4 * g_second);
	CHECK(f.audio(other).at("playedLength") == 4 * g_second);
	CHECK(first.at("clip") == f.audio(other).at("clip"));
}

TEST_CASE("event.resize with time stretch stretches an audio part's events with it", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio", "linear");
	const int64_t event = f.audioEvent(track); // from 1 to 3 seconds
	const int64_t second =
		f.call("event.split", {{"events", {event}}, {"positions", {2 * g_second}}}).at("events")[0].get<int64_t>();
	f.call("event.move", {{"events", {second}}, {"delta", g_second}}); // from 3 to 4 seconds
	const int64_t part = f.call("event.toPart", {{"events", {event, second}}}).at("events")[0].get<int64_t>();
	const Json before = f.call("project.get");

	// From 1-4 seconds to 1-7.
	f.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", 3 * g_second}, {"mode", "timeStretch"}});
	CHECK(f.object("audioParts", part).at("position") == g_second);
	CHECK(f.object("audioParts", part).at("length") == 6 * g_second);
	CHECK(f.audio(event).at("position") == g_second);
	CHECK(f.audio(event).at("playedLength") == 2 * g_second);
	CHECK(f.audio(second).at("position") == 5 * g_second);
	CHECK(f.audio(second).at("playedLength") == 2 * g_second);
	CHECK(f.count("clips") == 1); // both play it, stretched alike
	f.call("history.undo");
	CHECK(f.call("project.get") == before);

	// The start, from 1 to 2.5 seconds: half as long.
	f.call(
		"event.resize", {{"events", {part}}, {"edge", "start"}, {"delta", 3 * g_second / 2}, {"mode", "timeStretch"}});
	CHECK(f.audio(event).at("position") == 5 * g_second / 2);
	CHECK(f.audio(event).at("playedLength") == g_second / 2);
	CHECK(f.audio(second).at("position") == 7 * g_second / 2);
	f.call("history.undo");

	// Audio hidden before the part's start goes no further than the project start.
	f.call("event.resize", {{"events", {part}}, {"edge", "start"}, {"delta", g_second / 2}});
	f.call(
		"event.resize", {{"events", {part}}, {"edge", "start"}, {"delta", -3 * g_second / 2}, {"mode", "timeStretch"}});
	CHECK(f.object("audioParts", part).at("position") == 0);
	CHECK(f.audio(event).at("position") == 0);
	CHECK(f.audio(event).at("offset") == 5 * g_second / 2);
	CHECK(f.audio(second).at("position") == (3 * g_second / 2) * 8 / 5);

	CHECK_THAT(f.fails("event.resize",
				   {{"events", {part, second}}, {"edge", "end"}, {"delta", g_second}, {"mode", "timeStretch"}}),
		ContainsSubstring("with its part"));
}

TEST_CASE("event.resize with time stretch leaves a clip as it is when the edge ends up where it was", "[unit]")
{
	Fixture f;
	// 100000 frames at 44.1 kHz play for 108843.54 samples and end on the 108844th.
	const bool linear = GENERATE(true, false);
	const int64_t track = f.track("audio", linear ? "linear" : "musical");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 44100}, {"channels", 1}, {"length", 441000}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const Json event = f.call("audioEvent.add",
							{{"track", track}, {"clip", clip}, {"position", linear ? 2 * g_second : g_bar},
								{"offset", 0}, {"length", 100000}})
						   .at("event")
						   .at("id");
	const bool shared = GENERATE(false, true);
	if (shared)
		f.call("event.copy", {{"events", {event}}, {"delta", 20 * g_second}});
	const std::string edge = GENERATE("start", "end");
	CAPTURE(linear, shared, edge);
	const auto resize = [&](int64_t delta)
	{ f.call("event.resize", {{"events", {event}}, {"edge", edge}, {"delta", delta}, {"mode", "timeStretch"}}); };
	const auto stretch = [&] { return f.object("clips", f.audio(event).at("clip")).at("warp").at("stretch"); };
	const Json before = f.call("project.get");

	resize(0);
	CHECK(f.call("project.get") == before);

	const int64_t out = edge == "start" ? -20001 : 108844;
	resize(out);
	const Json stretched = f.call("project.get");
	CHECK(stretch() > 1.1);
	resize(0);
	CHECK(f.call("project.get") == stretched);
	resize(-out);
	CHECK(stretch() == 1.0);
	CHECK(f.audio(event).at("position") == before.at("audioEvents")[0].at("position"));
	if (!shared)
		CHECK(f.call("project.get") == before);
	// A single sample is a change.
	resize(1);
	CHECK(stretch() != 1.0);
}

TEST_CASE("event.resize with time stretch keeps an audio part's events in musical mode on one clip", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio", GENERATE("linear", "musical"));
	const Json media =
		f.call("media.add", {{"path", "loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 10 * g_second}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	f.call("clip.setWarp", {{"clip", clip}, {"musical", true}, {"tempo", 130.0}});
	const auto add = [&](int64_t position, int64_t length)
	{
		return f
			.call("audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", position}, {"offset", 0}, {"length", length}})
			.at("event")
			.at("id");
	};
	const Json first = add(1000, 88615);
	const Json second = add(100001, 40000);
	const Json part = f.call("event.toPart", {{"events", {first, second}}}).at("events")[0];
	const Json spans = f.call("event.get", {{"events", {part}}}).at("events")[0];
	const int64_t length = spans.at("end").get<int64_t>() - spans.at("start").get<int64_t>();
	const auto resize = [&](int64_t delta)
	{ f.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", delta}, {"mode", "timeStretch"}}); };
	const auto stretch = [&] { return f.object("clips", clip).at("warp").at("stretch").get<double>(); };

	const int64_t longer = GENERATE_COPY(length, length / 3);
	resize(longer);
	CHECK(f.count("clips") == 1);
	CHECK(f.audio(first).at("clip") == clip);
	CHECK(f.audio(second).at("clip") == clip);
	CHECK_THAT(stretch(), WithinAbs(1.0 + (static_cast<double>(longer) / static_cast<double>(length)), 1e-4));
	resize(-longer);
	CHECK(f.count("clips") == 1);
	CHECK(stretch() == 1.0);
}

namespace
{
	// Bars that don't start on whole samples.
	struct Tempo
	{
		double bpm;
		int64_t rate;
		int64_t linearStart;
	};

	void checkTimeStretchKeepsOneClip(const Tempo& tempo)
	{
		Fixture f;
		const auto [bpm, rate, linearStart] = tempo;
		const bool musicalTrack = GENERATE(true, false);
		const bool musicalClip = GENERATE(true, false);
		const std::string edge = GENERATE("start", "end");
		// The last beyond the stretcher's range.
		const int64_t longer = GENERATE(g_bar, -g_quarter, 20 * g_bar);
		CAPTURE(bpm, rate, musicalTrack, musicalClip, edge, longer);
		f.call("project.set", {{"tempoTrackActive", true}, {"sampleRate", rate}});
		f.call("tempo.add", {{"position", 0}, {"bpm", bpm}, {"ramp", false}});
		const int64_t track = f.track("audio", musicalTrack ? "musical" : "linear");
		const auto frames = static_cast<int64_t>(4 * 60 * static_cast<double>(rate) / bpm); // a bar
		const Json media =
			f.call("media.add", {{"path", "loop.wav"}, {"sampleRate", rate}, {"channels", 1}, {"length", frames}})
				.at("media");
		const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
		f.call("clip.setWarp", {{"clip", clip}, {"musical", musicalClip}, {"tempo", bpm}});
		Json events = Json::array();
		events.push_back(
			f.call("audioEvent.add",
				 {{"track", track}, {"clip", clip}, {"position", musicalTrack ? 25 * g_bar : linearStart},
					 {"offset", 0}, {"length", frames}})
				.at("event")
				.at("id"));
		for (int64_t bar = 1; bar < 8; ++bar)
			events.push_back(f.call("event.copy", {{"events", {events[0]}}, {"ticks", bar * g_bar}}).at("events")[0]);
		const auto resize = [&](const char* unit, int64_t by)
		{ f.call("event.resize", {{"events", events}, {"edge", edge}, {unit, by}, {"mode", "timeStretch"}}); };
		const auto oneClip = [&]
		{
			CHECK(f.count("clips") == 1);
			return std::all_of(
				events.begin(), events.end(), [&](const Json& event) { return f.audio(event).at("clip") == clip; });
		};
		const auto stretch = [&] { return f.object("clips", clip).at("warp").at("stretch").get<double>(); };

		const int64_t out = edge == "start" ? -longer : longer;
		resize("ticks", out);
		CHECK(oneClip());
		const double wanted = 1.0 + (static_cast<double>(longer) / static_cast<double>(g_bar));
		CHECK_THAT(stretch(), WithinAbs(std::min(wanted, 4.0), 1e-4));
		if (wanted <= 4.0)
		{
			resize("ticks", -out);
			CHECK(oneClip());
			CHECK(stretch() == 1.0);
		}
		else
		{
			f.call("history.undo");
		}
		// In samples too.
		const int64_t delta = edge == "start" ? -50001 : 50001;
		const auto edges = [&]
		{
			std::vector<int64_t> at;
			const Json got = f.call("event.get", {{"events", events}});
			for (const Json& event : got.at("events"))
				at.push_back(event.at(edge).get<int64_t>());
			return at;
		};
		const std::vector<int64_t> before = edges();
		resize("delta", delta);
		CHECK(oneClip());
		const std::vector<int64_t> after = edges();
		for (size_t i = 0; i < before.size(); ++i)
			CHECK(std::abs(after.at(i) - before.at(i) - delta) <= 2);
		CHECK(stretch() > 1.5);
		resize("delta", -delta);
		CHECK(oneClip());
		CHECK(stretch() == 1.0);
	}
}

// One test for each tempo, as one for all of them takes minutes under the sanitizers.
TEST_CASE("event.resize with time stretch keeps events of a clip sized alike on one clip at 130 BPM", "[unit]")
{
	checkTimeStretchKeepsOneClip({130.0, 48000, 2500001});
}

TEST_CASE("event.resize with time stretch keeps events of a clip sized alike on one clip at 140 BPM", "[unit]")
{
	checkTimeStretchKeepsOneClip({140.0, 48000, 2500001});
}

TEST_CASE(
	"event.resize with time stretch keeps events of a clip sized alike on one clip at 128 BPM and 44.1 kHz", "[unit]")
{
	checkTimeStretchKeepsOneClip({128.0, 44100, 2500004}); // a bar is half a sample off a whole one
}

TEST_CASE("event.resize with time stretch sized back in ticks plays unstretched", "[unit]")
{
	Fixture f;
	// A bar is 82687.5 samples.
	f.call("project.set", {{"tempoTrackActive", true}, {"sampleRate", 44100}});
	f.call("tempo.add", {{"position", 0}, {"bpm", 128.0}, {"ramp", false}});
	const Json media =
		f.call("media.add", {{"path", "loop.wav"}, {"sampleRate", 44100}, {"channels", 1}, {"length", 82687}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const int64_t bar = GENERATE(1, 2);
	const Json event = f.call("audioEvent.add",
							{{"track", f.track("audio", "musical")}, {"clip", clip}, {"position", bar * g_bar},
								{"offset", 0}, {"length", 82687}})
						   .at("event")
						   .at("id");
	const std::string edge = GENERATE("start", "end");
	CAPTURE(bar, edge);
	const int64_t out = edge == "start" ? -g_bar : g_bar;
	const auto resize = [&](int64_t by)
	{ f.call("event.resize", {{"events", {event}}, {"edge", edge}, {"ticks", by}, {"mode", "timeStretch"}}); };
	const auto stretch = [&] { return f.object("clips", clip).at("warp").at("stretch").get<double>(); };

	resize(out);
	CHECK_THAT(stretch(), WithinAbs(2.0, 1e-4));
	resize(-out);
	CHECK(stretch() == 1.0);
}

TEST_CASE("event.resize with time stretch takes an audio part out of its shared copies", "[unit]")
{
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	const Json part = f.call("event.toPart", {{"events", {event}}}).at("events")[0];
	const Json copies = f.call("event.duplicate", {{"events", {part}}, {"count", 2}, {"shared", true}}).at("events");
	REQUIRE(copies.size() == 2);
	REQUIRE(f.object("audioParts", part).at("shared") != 0);
	const Json before = f.call("project.get");

	f.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", 2 * g_second}, {"mode", "timeStretch"}});
	CHECK(f.object("audioParts", part).at("shared") == 0);
	CHECK(f.audio(event).at("playedLength") == 4 * g_second);
	const Json after = f.call("project.get");
	const auto same = [&](const char* kind, const char* key, const Json& value)
	{
		size_t found = 0;
		for (const Json& was : before.at(kind))
			if (was.at(key) == value)
			{
				++found;
				CHECK(f.object(kind, was.at("id")) == was);
			}
		return found;
	};
	for (const Json& copy : copies)
	{
		CHECK(same("audioParts", "id", copy) == 1);
		CHECK(same("audioEvents", "part", copy) == 1);
	}
	CHECK(after.at("clips")[0] == before.at("clips")[0]);
}

TEST_CASE("event.resize with time stretch sizes a pattern event normally", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("instrument");
	const Json pattern = f.call("pattern.add", {{"track", track}}).at("pattern").at("id");
	const Json part =
		f.call("midiPart.add", {{"track", track}, {"position", g_bar}, {"length", g_bar}, {"pattern", pattern}})
			.at("part")
			.at("id");
	const std::string edge = GENERATE("start", "end");
	CAPTURE(edge);
	const auto sized = [&](const char* mode)
	{
		f.call("event.resize", {{"events", {part}}, {"edge", edge}, {"ticks", g_quarter}, {"mode", mode}});
		Json result = f.midi(part);
		f.call("history.undo");
		return result;
	};
	const Json normal = sized("normal");
	// The pattern keeps its time when the start moves.
	CHECK(normal.at("patternOffset") == (edge == "start" ? g_quarter : 0));
	CHECK(sized("timeStretch") == normal);
}

TEST_CASE("event.resize with time stretch copies a clip that a sampler plays", "[unit]")
{
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	const Json clip = f.audio(event).at("clip");
	f.call("sampler.create", {{"clip", clip}});
	const Json before = f.object("clips", clip);
	f.call("event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 2 * g_second}, {"mode", "timeStretch"}});
	CHECK(f.count("clips") == 2);
	CHECK(f.audio(event).at("clip") != clip);
	CHECK(f.audio(event).at("playedLength") == 4 * g_second);
	CHECK(f.object("clips", clip) == before);
}

TEST_CASE("event.resize with time stretch keeps crossfades on the audio they fade", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio", "linear");
	const int64_t from = f.audioEvent(track); // from 1 to 3 seconds
	const int64_t to = f.audioEvent(track);
	f.call("event.move", {{"events", {to}}, {"delta", g_second}}); // from 2 to 4 seconds
	f.call("crossfade.set", {{"from", from}, {"to", to}, {"length", 4800}, {"outLength", 9600}});
	const int64_t part = f.call("event.toPart", {{"events", {from, to}}}).at("events")[0].get<int64_t>();
	f.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", 3 * g_second}, {"mode", "timeStretch"}});
	CHECK(f.audio(to).at("position") == 3 * g_second);
	CHECK(f.audio(to).at("crossfade").at("from") == from);
	CHECK(f.audio(to).at("crossfade").at("length") == 9600);
	CHECK(f.audio(to).at("crossfade").at("outLength") == 19200);
}

TEST_CASE("event.previewResize tells what event.resize would make of the events and changes nothing", "[unit]")
{
	Fixture f;
	const int64_t audioTrack = f.track("audio", "linear");
	const int64_t event = f.audioEvent(audioTrack);
	const int64_t part = f.part(f.track("midi"));
	const int64_t inPart = f.audioEvent(audioTrack);
	f.call("event.move", {{"events", {inPart}}, {"delta", 4 * g_second}}); // from 5 to 7 seconds
	const int64_t audioPart = f.call("event.toPart", {{"events", {inPart}}}).at("events").at(0).get<int64_t>();
	std::mutex mutex;
	std::vector<std::string> announced;
	const gnubase::engine::Listener listener(f.engine,
		[&](const gnubase::engine::Event& change)
		{
			const std::scoped_lock lock(mutex);
			announced.push_back(change.name);
		});

	// What event.resize makes of each event, as project.get lists it; the preview first, then the resize itself.
	const auto agrees = [&f](const Json& resize)
	{
		const Json preview = f.call("event.previewResize", resize);
		f.call("event.resize", resize);
		const Json now = f.call("project.get");
		size_t count = 0;
		for (const char* kind : {"audioEvents", "audioParts", "midiParts"})
			for (const Json& item : preview.at(kind))
			{
				++count;
				const auto found = std::find_if(now.at(kind).begin(), now.at(kind).end(),
					[&item](const Json& other) { return other.at("id") == item.at("id"); });
				REQUIRE(found != now.at(kind).end());
				CHECK(*found == item);
			}
		f.call("history.undo");
		return count;
	};
	// The end past the clip's stops at it, the start before it at its beginning, as event.resize does.
	CHECK(agrees({{"events", {event}}, {"edge", "end"}, {"delta", 100 * g_second}}) == 1);
	CHECK(agrees({{"events", {event}}, {"edge", "start"}, {"delta", -100 * g_second}}) == 1);
	CHECK(
		agrees({{"events", {event, part}}, {"edge", "start"}, {"delta", g_second / 2}, {"mode", "moveContents"}}) == 2);
	CHECK(agrees({{"events", {part}}, {"edge", "start"}, {"ticks", g_quarter}}) == 1);
	// An audio part comes with its events.
	CHECK(agrees({{"events", {audioPart}}, {"edge", "end"}, {"delta", -g_second}}) == 2);
	const Json stretched = {
		{"events", {event, part, audioPart}}, {"edge", "end"}, {"delta", g_second}, {"mode", "timeStretch"}};
	CHECK(agrees(stretched) == 4);
	// The clip that a stretch would copy isn't there yet: the event names the one it plays.
	f.call("event.copy", {{"events", {event}}, {"delta", 20 * g_second}});
	const Json shared = f.call("event.previewResize", stretched).at("audioEvents")[0];
	CHECK(shared.at("clip") == f.audio(event).at("clip"));
	CHECK(shared.at("playedLength") == 3 * g_second);
	f.call("history.undo");

	// The preview itself changed nothing, announced nothing and left no undo step.
	const Json project = f.call("project.get");
	const Json history = f.call("history.get");
	{
		const std::scoped_lock lock(mutex);
		announced.clear();
	}
	const Json preview =
		f.call("event.previewResize", {{"events", {event}}, {"edge", "end"}, {"delta", -g_second / 2}});
	REQUIRE(preview.at("audioEvents").size() == 1);
	CHECK(preview.at("audioEvents")[0].at("length") == (2 * g_second) - (g_second / 2));
	CHECK(preview.at("audioParts").empty());
	CHECK(preview.at("midiParts").empty());
	CHECK(f.call("project.get") == project);
	CHECK(f.call("history.get").at("position") == history.at("position"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(announced.empty());
	}

	// It fails where event.resize does: unknown and locked events.
	CHECK_THAT(f.fails("event.previewResize", {{"events", {12345}}, {"edge", "end"}, {"delta", 1}}),
		ContainsSubstring("12345"));
	f.call("event.set", {{"events", {part}}, {"lock", true}});
	CHECK_THAT(f.fails("event.previewResize", {{"events", {part}}, {"edge", "end"}, {"delta", 1}}),
		ContainsSubstring("locked"));

	// A warped event comes with what follows its warp, as project.get gives it (#965): at 60 BPM in musical mode
	// its clip plays twice as fast at the project's 120.
	const Json clip = f.audio(event).at("clip");
	f.call("clip.setWarp", {{"clip", clip}, {"musical", true}});
	f.call("clip.setWarp", {{"clip", clip}, {"tempo", 60.0}});
	const Json warped = f.call("event.previewResize", {{"events", {event}}, {"edge", "end"}, {"delta", -g_second / 2}});
	REQUIRE(warped.at("audioEvents").size() == 1);
	CHECK(warped.at("audioEvents")[0].contains("playedLength"));
	CHECK(warped.at("audioEvents")[0].contains("fadeRoom"));
	CHECK(agrees({{"events", {event}}, {"edge", "end"}, {"delta", -g_second / 2}}) == 1);
}

TEST_CASE("event.split splits events and parts at positions", "[unit]")
{
	Fixture f;
	const int64_t audioTrack = f.track("audio", "linear");
	const int64_t event = f.audioEvent(audioTrack);
	const int64_t part = f.part(f.track("midi"));
	f.call("audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 100}}}, {"fadeOut", {{"length", 200}}}});

	// At the cursor, at 2.25 seconds: everything there is cut (the part from 2 to 4 seconds, the event from 1 to 3).
	const Json added = f.call("event.split", {{"positions", {(9 * g_second) / 4}}}).at("events");
	REQUIRE(added.size() == 2);
	const Json left = f.audio(event);
	const Json right = f.audio(added[0]);
	CHECK(left.at("length") == (5 * g_second) / 4);
	CHECK(left.at("fadeIn").at("length") == 100);
	CHECK(left.at("fadeOut").at("length") == 0);
	CHECK(right.at("position") == (9 * g_second) / 4);
	CHECK(right.at("offset") == (2 * g_second) + ((5 * g_second) / 4));
	CHECK(right.at("length") == (3 * g_second) / 4);
	CHECK(right.at("fadeOut").at("length") == 200);

	// The part's note across the split stays in the first part; the others go by where they start.
	Json first = f.midi(part);
	const Json second = f.midi(added[1]);
	CHECK(first.at("length") == g_quarter / 2);
	CHECK(first.at("notes").size() == 1);
	CHECK(second.at("position") == g_bar + (g_quarter / 2));
	REQUIRE(second.at("notes").size() == 3);
	CHECK(second.at("notes")[0].at("position") == g_quarter / 2);
	f.call("history.undo");

	// With splitNotes the note is cut in two; split loop is a split at both locators.
	f.call(
		"event.split", {{"events", {part}}, {"positions", {(9 * g_second) / 4, 3 * g_second}}, {"splitNotes", true}});
	REQUIRE(f.count("midiParts") == 3);
	first = f.midi(part);
	REQUIRE(first.at("notes").size() == 1);
	CHECK(first.at("notes")[0].at("length") == g_quarter / 2);

	// Locked events aren't split unless named, and then refuse.
	f.call("event.set", {{"events", {event}}, {"lock", true}});
	CHECK(f.call("event.split", {{"positions", {(3 * g_second) / 2}}}).at("events").empty());
	CHECK_THAT(f.fails("event.split", {{"events", {event}}, {"positions", {(3 * g_second) / 2}}}),
		ContainsSubstring("locked"));
}

TEST_CASE("event.glue joins split audio events and MIDI parts", "[unit]")
{
	Fixture f;
	const int64_t audioTrack = f.track("audio", "linear");
	const int64_t event = f.audioEvent(audioTrack);
	const Json pieces = f.call("event.split", {{"positions", {(3 * g_second) / 2, 2 * g_second}}}).at("events");
	REQUIRE(pieces.size() == 2);

	f.call("event.glue", {{"events", {pieces[1], event, pieces[0]}}});
	CHECK(f.count("audioEvents") == 1);
	CHECK(f.audio(event).at("length") == 2 * g_second);
	CHECK(f.audio(event).at("offset") == 2 * g_second);

	// Audio events that don't continue each other glue into an audio part (tests/audiopart_tests.cpp).
	const Json copy = f.call("event.copy", {{"events", {event}}, {"delta", 3 * g_second}}).at("events");
	const Json audioPart = f.call("event.glue", {{"events", {event, copy[0]}}}).at("event");
	CHECK(f.audio(event).at("part") == audioPart);
	CHECK(f.audio(copy[0]).at("part") == audioPart);

	// Parts become one from the first start to the last end, with every note.
	const int64_t midiTrack = f.track("midi");
	const int64_t part = f.part(midiTrack);
	const Json later = f.call("event.copy", {{"events", {part}}, {"ticks", 2 * g_bar}}).at("events");
	f.call("event.glue", {{"events", {part, later[0]}}});
	const Json glued = f.midi(part);
	CHECK(glued.at("length") == 3 * g_bar);
	REQUIRE(glued.at("notes").size() == 8);
	CHECK(f.count("midiParts") == 1);
	CHECK_THAT(f.fails("event.glue", {{"events", {part, event}}}), ContainsSubstring("same track"));
}

TEST_CASE("event.set mutes and locks, event.remove deletes unlocked events", "[unit]")
{
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	const int64_t part = f.part(f.track("midi"));

	f.call("event.set", {{"events", {event, part}}, {"mute", true}});
	CHECK(f.audio(event).at("mute") == true);
	CHECK(f.midi(part).at("mute") == true);
	f.call("history.undo");
	CHECK(f.midi(part).at("mute") == false);
	CHECK(f.audio(event).at("mute") == false);
	f.call("history.redo");
	CHECK(f.midi(part).at("mute") == true);

	f.call("event.set", {{"events", {part}}, {"lock", true}});
	CHECK_THAT(f.fails("event.remove", {{"events", {part}}}), ContainsSubstring("locked"));
	CHECK_THAT(
		f.fails("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", 1}}), ContainsSubstring("locked"));
	f.call("event.set", {{"events", {part}}, {"lock", false}, {"mute", false}});
	CHECK(f.midi(part).at("mute") == false);

	f.call("event.remove", {{"events", {event, part}}});
	CHECK(f.count("audioEvents") == 0);
	CHECK(f.count("midiParts") == 0);
	f.call("history.undo");
	CHECK(f.count("midiParts") == 1);
}

TEST_CASE("event.set puts events on lanes, which splits, undo and the project file keep", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	const int64_t part = f.part(f.track("midi"));
	CHECK(f.midi(part).at("lane") == 0);

	f.call("event.set", {{"events", {event, part}}, {"lane", 2}});
	CHECK(f.audio(event).at("lane") == 2);
	CHECK(f.midi(part).at("lane") == 2);
	CHECK(f.call("event.get", {{"events", {part}}}).at("events").at(0).at("lane") == 2);
	f.call("history.undo");
	CHECK(f.midi(part).at("lane") == 0);
	CHECK(f.audio(event).at("lane") == 0);
	f.call("history.redo");
	CHECK(f.midi(part).at("lane") == 2);

	f.call("event.split", {{"events", {part}}, {"positions", {3 * g_second}}});
	REQUIRE(f.count("midiParts") == 2);
	const Json project = f.call("project.get");
	for (const Json& item : project.at("midiParts"))
		CHECK(item.at("lane") == 2);
	CHECK_THAT(f.fails("event.set", {{"events", {event}}, {"lane", -1}}), ContainsSubstring("lane"));

	const std::string file = (dir.path() / "lanes.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(f.audio(event).at("lane") == 2);
	CHECK(f.midi(part).at("lane") == 2);
}

TEST_CASE("event.fillLoop fills the locators with copies, cutting the last one", "[unit]")
{
	Fixture f;
	const int64_t part = f.part(f.track("midi"));
	// Locators from bar 2 to the middle of bar 5: copies at bars 3 and 4, and half a bar at bar 5.
	f.call("transport.set", {{"left", 2 * g_second}, {"right", 9 * g_second}});
	const Json copies = f.call("event.fillLoop", {{"events", {part}}}).at("events");
	REQUIRE(copies.size() == 3);
	CHECK(f.midi(copies[0]).at("position") == 2 * g_bar);
	CHECK(f.midi(copies[1]).at("position") == 3 * g_bar);
	CHECK(f.midi(copies[2]).at("position") == 4 * g_bar);
	CHECK(f.midi(copies[2]).at("length") == g_bar / 2);
	CHECK(f.midi(copies[2]).at("notes").size() == 4); // cut by the part's end, not removed

	// A range of its own, with shared copies.
	const Json shared =
		f.call("event.fillLoop", {{"events", {part}}, {"start", 0}, {"end", 2 * g_second}, {"shared", true}})
			.at("events");
	REQUIRE(shared.size() == 1);
	CHECK(f.midi(shared[0]).at("position") == 0);
	CHECK(f.midi(shared[0]).at("shared") == f.midi(part).at("shared"));

	// One frame of a 192 kHz clip is no samples long at 48 kHz: nothing to fill the range with.
	const Json media =
		f.call("media.add", {{"path", "fast.wav"}, {"sampleRate", 192000}, {"channels", 1}, {"length", 192000}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json tiny =
		f.call("audioEvent.add",
			 {{"track", f.track("audio", "linear")}, {"clip", clip.at("id")}, {"position", 0}, {"length", 1}})
			.at("event")
			.at("id");
	CHECK(f.fails("event.fillLoop", {{"events", {tiny}}, {"start", 0}, {"end", g_second}}).find("too short") !=
		std::string::npos);
}

TEST_CASE("event.fillLoop returns only the copies made in a partial last round", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("midi");
	// Two parts in a one-bar block, the second starting on beat 3; the range ends on beat 1 of bar 4: in the second
	// round the first part's copy starts before the end and the second's after it.
	const int64_t first = f.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
							  .at("part")
							  .at("id")
							  .get<int64_t>();
	const int64_t second =
		f.call("midiPart.add", {{"track", track}, {"position", 2 * g_quarter}, {"length", 2 * g_quarter}})
			.at("part")
			.at("id")
			.get<int64_t>();
	// 9 quarters is 4.5 seconds: 216000 samples.
	const Json copies =
		f.call("event.fillLoop", {{"events", {first, second}}, {"start", 0}, {"end", (9 * g_second) / 2}}).at("events");
	REQUIRE(copies.size() == 3);
	CHECK(f.midi(copies[0]).at("position") == 4 * g_quarter);
	CHECK(f.midi(copies[0]).at("length") == g_bar);
	CHECK(f.midi(copies[1]).at("position") == 6 * g_quarter);
	CHECK(f.midi(copies[1]).at("length") == 2 * g_quarter);
	CHECK(f.midi(copies[2]).at("position") == 8 * g_quarter);
	CHECK(f.midi(copies[2]).at("length") == g_quarter);
}

TEST_CASE("event.get tells where events and parts are, in samples and ticks", "[unit]")
{
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	const int64_t part = f.part(f.track("midi"));
	f.call("event.set", {{"events", {part}}, {"mute", true}});

	const Json info = f.call("event.get", {{"events", {event, part}}}).at("events");
	REQUIRE(info.size() == 2);
	CHECK(info[0].at("kind") == "audio");
	CHECK(info[0].at("name") == "take");
	CHECK(info[0].at("start") == g_second);
	CHECK(info[0].at("end") == 3 * g_second);
	CHECK(info[0].at("startTicks") == 2 * g_quarter);
	CHECK(info[1].at("kind") == "midi");
	CHECK(info[1].at("length") == 2 * g_second);
	CHECK(info[1].at("endTicks") == 2 * g_bar);
	CHECK(info[1].at("mute") == true);
	CHECK(info[1].at("lock") == false);
}

TEST_CASE("event.set gives audio events names of their own, and an empty name their clip's again", "[unit]")
{
	// Event names for Append Clip Name to Event Name (reference manual p. 1604, #1313).
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	const int64_t part = f.part(f.track("midi"));
	const auto name = [&f](int64_t id)
	{ return f.call("event.get", {{"events", {id}}}).at("events").at(0).at("name"); };
	CHECK(f.object("audioEvents", event).at("name") == "");

	f.call("event.set", {{"events", {event, part}}, {"name", "Lead"}});
	CHECK(f.object("audioEvents", event).at("name") == "Lead");
	CHECK(name(event) == "Lead");
	CHECK(f.object("midiParts", part).at("name") == "Lead");
	// A copy has it too.
	const Json copy = f.call("event.copy", {{"events", {event}}, {"delta", 4 * g_second}}).at("events").at(0);
	CHECK(name(copy.get<int64_t>()) == "Lead");

	f.call("event.set", {{"events", {event}}, {"name", ""}});
	CHECK(name(event) == "take");
	f.call("history.undo");
	CHECK(name(event) == "Lead");
}

namespace
{
	using Spans = std::vector<std::pair<int64_t, int64_t>>;
	using Points = std::vector<std::pair<int64_t, double>>;
	constexpr int64_t g_start = (5 * g_second) / 2; // the range's start and end
	constexpr int64_t g_end = (7 * g_second) / 2;

	// Range editing (#88): an audio event from 1 to 3 seconds on a linear audio track with pan automation (-1 at 0,
	// 0.5 at 3 seconds and 1 at 4 seconds), and a part from 2 to 4 seconds with a note on every quarter on a MIDI track
	// with modulation automation (0 at the start, 1 at bar 3). The range is 2.5 to 3.5 seconds on both tracks.
	struct RangeFixture : Fixture
	{
		RangeFixture()
			: audioTrack(track("audio", "linear")), midiTrack(track("midi")), event(audioEvent(audioTrack)),
			  midiPart(part(midiTrack)),
			  pan(lane(audioTrack, {{"type", "pan"}}, {{0, -1.0}, {3 * g_second, 0.5}, {4 * g_second, 1.0}})),
			  modulation(lane(midiTrack, {{"type", "controller"}, {"number", 1}}, {{0, 0.0}, {2 * g_bar, 1.0}}))
		{
		}

		int64_t lane(int64_t onTrack, const Json& target, const Points& points)
		{
			const auto id =
				call("automationLane.add", {{"track", onTrack}, {"target", target}}).at("lane").at("id").get<int64_t>();
			Json list = Json::array();
			for (const auto& [position, value] : points)
				list.push_back({{"position", position}, {"value", value}});
			call("automationPoint.add", {{"lane", id}, {"points", list}});
			return id;
		}

		// A lane's points as position and value, in order.
		void checkPoints(int64_t laneId, const Points& expected)
		{
			Points actual;
			const Json lanes = call("automationLane.list");
			for (const Json& lane : lanes.at("lanes"))
				if (lane.at("id") == laneId)
					for (const Json& point : lane.at("points"))
						actual.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>());
			REQUIRE(actual.size() == expected.size());
			for (size_t i = 0; i < expected.size(); ++i)
			{
				INFO("point " << i);
				CHECK(actual[i].first == expected[i].first);
				CHECK_THAT(actual[i].second, WithinAbs(expected[i].second, 1e-9));
			}
		}

		// The events and parts on a track as start and end in project samples, by start.
		Spans spans(int64_t onTrack)
		{
			Json ids = Json::array();
			const Json project = call("project.get");
			for (const char* kind : {"audioEvents", "midiParts"})
				for (const Json& item : project.at(kind))
					if (item.at("track") == onTrack)
						ids.push_back(item.at("id"));
			Spans result;
			if (ids.empty())
				return result;
			const Json info = call("event.get", {{"events", ids}});
			for (const Json& each : info.at("events"))
				result.emplace_back(each.at("start").get<int64_t>(), each.at("end").get<int64_t>());
			std::sort(result.begin(), result.end());
			return result;
		}

		Json range(const Json& more = Json::object()) const
		{
			Json parameters = {{"start", g_start}, {"end", g_end}, {"tracks", {audioTrack, midiTrack}}};
			parameters.update(more);
			return parameters;
		}

		size_t steps() { return call("history.get").at("steps").size(); }

		int64_t audioTrack;
		int64_t midiTrack;
		int64_t event;
		int64_t midiPart;
		int64_t pan;
		int64_t modulation;
	};
}

TEST_CASE("range.split cuts the events and parts on the range's tracks at its edges", "[unit]")
{
	RangeFixture f;
	const int64_t other = f.audioEvent(f.track("audio", "linear")); // on a track outside the range
	const Json added = f.call("range.split", f.range()).at("events");
	CHECK(added.size() == 3); // the event at the start, the part at both edges
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}, {g_start, 3 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_start, g_end}, {g_end, 4 * g_second}});
	CHECK(f.audio(other).at("length") == 2 * g_second);

	// A range of no length splits at its start; locked events stay whole.
	f.call("history.undo");
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	CHECK(f.call("range.split", f.range({{"end", g_start}})).at("events").size() == 1);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
}

TEST_CASE("range.set splits the events and parts at the range's edges and mutes or unmutes those in it", "[unit]")
{
	// Range Tool Splits Partly Selected Events (reference manual pp. 277, 293, 1595).
	RangeFixture f;
	// The events and parts on a track as start and whether they are muted, by start.
	const auto muted = [&f](int64_t onTrack)
	{
		std::vector<std::pair<int64_t, bool>> result;
		const Json project = f.call("project.get");
		for (const char* kind : {"audioEvents", "midiParts"})
			for (const Json& item : project.at(kind))
				if (item.at("track") == onTrack)
				{
					const Json info = f.call("event.get", {{"events", {item.at("id")}}}).at("events").at(0);
					result.emplace_back(info.at("start").get<int64_t>(), item.value("mute", false));
				}
		std::sort(result.begin(), result.end());
		return result;
	};
	const size_t before = f.steps();
	CHECK(f.call("range.set", f.range({{"mute", true}})).at("events").size() == 2);
	CHECK(f.steps() == before + 1);
	CHECK(muted(f.audioTrack) == std::vector<std::pair<int64_t, bool>>{{g_second, false}, {g_start, true}});
	CHECK(muted(f.midiTrack) ==
		std::vector<std::pair<int64_t, bool>>{{2 * g_second, false}, {g_start, true}, {g_end, false}});
	f.call("range.set", f.range({{"mute", false}}));
	CHECK(muted(f.midiTrack) ==
		std::vector<std::pair<int64_t, bool>>{{2 * g_second, false}, {g_start, false}, {g_end, false}});

	// One undo step each, which takes the cuts back too.
	f.call("history.undo");
	f.call("history.undo");
	CHECK(muted(f.audioTrack) == std::vector<std::pair<int64_t, bool>>{{g_second, false}});
	CHECK(muted(f.midiTrack) == std::vector<std::pair<int64_t, bool>>{{2 * g_second, false}});

	// A locked event across an edge stays whole and as it is; one wholly in the range is muted.
	const int64_t inside = f.audioEvent(f.track("audio", "linear"));
	f.call("event.move", {{"events", {inside}}, {"delta", 2 * g_second}}); // 3 to 5 seconds
	f.call("event.set", {{"events", {f.event, inside}}, {"lock", true}});
	const Json tracks = {f.audioTrack, f.audio(inside).at("track")};
	CHECK(f.call("range.set", f.range({{"end", 6 * g_second}, {"tracks", tracks}, {"mute", true}})).at("events") ==
		Json::array({inside}));
	CHECK(muted(f.audioTrack) == std::vector<std::pair<int64_t, bool>>{{g_second, false}});
	CHECK(f.audio(inside).at("mute") == true);

	// A range needs a length, and mute or invertPhase.
	f.fails("range.set", f.range({{"end", g_start}, {"mute", true}}));
	f.fails("range.set", f.range());
}

TEST_CASE(
	"event.set inverts the phase of audio events, and range.set cuts the partly selected ones out first", "[unit]")
{
	// Invert Phase (reference manual pp. 276-277); Range Tool Splits Partly Selected Events (pp. 276, 1595, #2178).
	RangeFixture f;
	// The audio events on a track as start and whether their phase is inverted, by start.
	const auto inverted = [&f](int64_t onTrack)
	{
		std::vector<std::pair<int64_t, bool>> result;
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
			if (event.at("track") == onTrack)
			{
				Json ids = Json::array({event.at("id")});
				const Json info = f.call("event.get", {{"events", ids}}).at("events").at(0);
				result.emplace_back(info.at("start").get<int64_t>(), info.at("invertPhase").get<bool>());
			}
		std::sort(result.begin(), result.end());
		return result;
	};
	const Json part = f.midi(f.midiPart);
	const size_t before = f.steps();

	// The audio event's phase is inverted, in one undo step; a MIDI part has no phase of its own and stays as it is.
	CHECK(f.call("event.set", {{"events", {f.event, f.midiPart}}, {"invertPhase", true}}).at("events").size() == 2);
	CHECK(f.steps() == before + 1);
	CHECK(inverted(f.audioTrack) == std::vector<std::pair<int64_t, bool>>{{g_second, true}});
	CHECK(f.audio(f.event).at("invertPhase") == true);
	CHECK(f.midi(f.midiPart) == part);
	CHECK(f.call("event.get", {{"events", {f.midiPart}}}).at("events").at(0).at("invertPhase") == false);
	f.call("event.set", {{"events", {f.event}}, {"invertPhase", false}});
	CHECK(f.audio(f.event).at("invertPhase") == false);
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	CHECK(f.audio(f.event).value("invertPhase", false) == false);

	// On a range, the event that reaches out of it is cut at its edge first, and only the piece in it is inverted;
	// the part is cut too, but has no phase.
	CHECK(f.call("range.set", f.range({{"invertPhase", true}})).at("events").size() == 2);
	CHECK(f.steps() == before + 1);
	CHECK(inverted(f.audioTrack) == std::vector<std::pair<int64_t, bool>>{{g_second, false}, {g_start, true}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_start, g_end}, {g_end, 4 * g_second}});

	// With whole, nothing is cut and the events the range reaches into are inverted whole.
	f.call("history.undo");
	CHECK(f.call("range.set", f.range({{"invertPhase", true}, {"whole", true}})).at("events").size() == 2);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	CHECK(inverted(f.audioTrack) == std::vector<std::pair<int64_t, bool>>{{g_second, true}});
	f.call("history.undo");

	// A range needs mute or invertPhase, and a length.
	f.fails("range.set", f.range());
	f.fails("range.set", f.range({{"end", g_start}, {"invertPhase", true}}));
}

TEST_CASE("glue refuses audio events whose phase is inverted differently", "[unit]")
{
	// Invert Phase on a range leaves pieces of one event that continue each other with different phases, which the
	// glued event keeps from the first one (reference manual pp. 268-269, 276-277, #2178).
	RangeFixture f;
	const auto pieces = [&f]
	{
		std::vector<int64_t> ids;
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
			if (event.at("track") == f.audioTrack)
				ids.push_back(event.at("id").get<int64_t>());
		std::sort(ids.begin(), ids.end());
		return ids;
	};
	// The pieces as start and whether their phase is inverted, by start.
	const auto phases = [&f]
	{
		std::vector<std::pair<int64_t, bool>> result;
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
			if (event.at("track") == f.audioTrack)
			{
				const Json info = f.call("event.get", {{"events", {event.at("id")}}}).at("events").at(0);
				result.emplace_back(info.at("start").get<int64_t>(), event.at("invertPhase").get<bool>());
			}
		std::sort(result.begin(), result.end());
		return result;
	};
	const size_t before = f.steps();
	// The range from 1.5 to 2.5 seconds lies inside the event from 1 to 3: it is cut into three continuous pieces,
	// the middle one inverted.
	f.call("range.set",
		f.range({{"start", 3 * g_second / 2}, {"end", 5 * g_second / 2}, {"tracks", {f.audioTrack}},
			{"invertPhase", true}}));
	CHECK(f.spans(f.audioTrack) ==
		Spans{{g_second, 3 * g_second / 2}, {3 * g_second / 2, 5 * g_second / 2}, {5 * g_second / 2, 3 * g_second}});
	REQUIRE(pieces().size() == 3);
	CHECK(phases() ==
		std::vector<std::pair<int64_t, bool>>{{g_second, false}, {3 * g_second / 2, true}, {5 * g_second / 2, false}});

	// The glued event would keep the first piece's phase, so the glue is refused, changing nothing.
	const std::string refused = f.fails("event.glue", {{"events", pieces()}});
	CHECK(refused.find("phase") != std::string::npos);
	CHECK(f.steps() == before + 1);
	CHECK(f.spans(f.audioTrack).size() == 3);

	// The same three pieces with one phase glue into the event again.
	f.call("history.undo");
	f.call(
		"range.split", f.range({{"start", 3 * g_second / 2}, {"end", 5 * g_second / 2}, {"tracks", {f.audioTrack}}}));
	REQUIRE(pieces().size() == 3);
	CHECK(phases() ==
		std::vector<std::pair<int64_t, bool>>{{g_second, false}, {3 * g_second / 2, false}, {5 * g_second / 2, false}});
	f.call("event.glue", {{"events", pieces()}});
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
}

TEST_CASE("range.set with whole sets every event and part the range reaches into, whole (#760)", "[unit]")
{
	// Mute Source Events of a range with Range Tool Splits Partly Selected Events off (reference manual p. 1476).
	RangeFixture f;
	const int64_t other = f.track("audio", "linear");
	const int64_t before = f.audioEvent(other);
	f.call("event.move", {{"events", {before}}, {"delta", -g_second / 2}}); // 0.5 to 2.5 seconds: ends at the start
	const int64_t after = f.audioEvent(other);
	f.call("event.move", {{"events", {after}}, {"delta", 3 * g_second}}); // 4 to 6 seconds, after the range
	std::vector<int64_t> set =
		f.call("range.set", f.range({{"tracks", {f.audioTrack, f.midiTrack, other}}, {"mute", true}, {"whole", true}}))
			.at("events")
			.get<std::vector<int64_t>>();
	std::sort(set.begin(), set.end());
	std::vector<int64_t> crossing{f.event, f.midiPart};
	std::sort(crossing.begin(), crossing.end());
	CHECK(set == crossing);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}});
	CHECK(f.audio(f.event).at("mute") == true);
	CHECK(f.midi(f.midiPart).at("mute") == true);
	CHECK_FALSE(f.audio(before).value("mute", false));
	CHECK_FALSE(f.audio(after).value("mute", false));
}

TEST_CASE("range.delete removes what is in the range, and with time closes the gap", "[unit]")
{
	RangeFixture f;
	f.call("range.delete", f.range());
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_end, 4 * g_second}});
	// The automation outside the range keeps its curve: the value at the start holds until the end, where the curve
	// goes on from its value there. The modulation has no point in the range, but its ramp goes across it, which is
	// automation too (#724): its value holds there as well.
	f.checkPoints(f.pan, {{0, -1.0}, {g_start, 0.25}, {g_end, 0.75}, {4 * g_second, 1.0}});
	f.checkPoints(
		f.modulation, {{0, 0.0}, {g_bar + g_quarter, 0.625}, {g_bar + (3 * g_quarter), 0.875}, {2 * g_bar, 1.0}});
	f.call("history.undo");
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}});

	// Delete Time: what comes after moves back by the range's length, in ticks on the musical track.
	f.call("range.delete", f.range({{"time", true}}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_start, 3 * g_second}});
	f.checkPoints(f.pan, {{0, -1.0}, {g_start, 0.25}, {g_start, 0.75}, {3 * g_second, 1.0}});
	f.checkPoints(f.modulation,
		{{0, 0.0}, {g_bar + g_quarter, 0.625}, {g_bar + g_quarter, 0.875}, {(2 * g_bar) - (2 * g_quarter), 1.0}});
	// The part after the range kept its last note.
	const Json parts = f.call("project.get").at("midiParts");
	REQUIRE(parts.size() == 2);
	CHECK(parts[1].at("position") == g_bar + g_quarter);
	REQUIRE(parts[1].at("notes").size() == 1);
	CHECK(parts[1].at("notes")[0].at("pitch") == 63);

	CHECK_THAT(f.fails("range.delete", f.range({{"end", g_start}})), ContainsSubstring("empty"));
	CHECK_THAT(f.fails("range.delete", f.range({{"tracks", {12345}}})), ContainsSubstring("no track"));
}

TEST_CASE("range.insertSilence makes room at the range's start as long as the range", "[unit]")
{
	RangeFixture f;
	f.call("range.insertSilence", f.range());
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}, {g_end, 4 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_end, 5 * g_second}});
	// The value at the start holds over the silence, and the curve goes on after it.
	f.checkPoints(f.pan, {{0, -1.0}, {g_start, 0.25}, {g_end, 0.25}, {4 * g_second, 0.5}, {5 * g_second, 1.0}});
	f.checkPoints(f.modulation,
		{{0, 0.0}, {g_bar + g_quarter, 0.625}, {g_bar + (3 * g_quarter), 0.625}, {(2 * g_bar) + (2 * g_quarter), 1.0}});
}

TEST_CASE("range.crop cuts the events that cross the range's edges to it", "[unit]")
{
	RangeFixture f;
	const int64_t inside = f.call("midiPart.add", {{"track", f.midiTrack}, {"position", 5 * g_bar}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<int64_t>();
	const Json cropped = f.call("range.crop", f.range({{"end", 12 * g_second}})).at("events");
	REQUIRE(cropped.size() == 2);
	CHECK(f.spans(f.audioTrack) == Spans{{g_start, 3 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{g_start, 4 * g_second}, {10 * g_second, 12 * g_second}});
	CHECK(f.midi(inside).at("length") == g_bar); // inside the range: unaffected
	// The cropped audio plays on from where it was cut.
	CHECK(f.audio(cropped[0]).at("offset") == (2 * g_second) + ((3 * g_second) / 2));

	// With splitNotes, notes across an edge are cut instead of left out.
	f.call("history.undo");
	f.call("range.crop", f.range({{"start", (9 * g_second) / 4}, {"splitNotes", true}}));
	const Json parts = f.call("project.get").at("midiParts");
	const auto first = std::find_if(
		parts.begin(), parts.end(), [](const Json& part) { return part.at("position") == g_bar + (g_quarter / 2); });
	REQUIRE(first != parts.end());
	REQUIRE(first->at("notes").size() == 3);
	CHECK(first->at("notes")[0].at("length") == g_quarter / 2);
}

TEST_CASE("range.cutHead and range.cutTail delete everything before or after a position on the tracks", "[unit]")
{
	RangeFixture f;
	const int64_t other = f.audioEvent(f.track("audio", "linear")); // on a track that isn't named
	const auto lane = f.track("marker", "linear");
	const auto addMarker = [&f, lane](int64_t position)
	{ f.call("marker.add", {{"track", lane}, {"position", position}}); };
	addMarker(g_second);
	addMarker(5 * g_second);
	const Json tracks = {f.audioTrack, f.midiTrack, lane};
	const size_t steps = f.steps();

	const Json head = f.call("range.cutHead", {{"position", g_start}, {"tracks", tracks}}).at("events");
	CHECK(head.size() == 2);
	CHECK(f.steps() == steps + 1);
	CHECK(f.spans(f.audioTrack) == Spans{{g_start, 3 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{g_start, 4 * g_second}});
	CHECK(f.audio(other).at("length") == 2 * g_second);
	// The audio plays on from the cut, and the automation outside keeps its curve.
	CHECK(f.audio(head.at(0)).at("offset") == (2 * g_second) + ((3 * g_second) / 2));
	f.checkPoints(f.pan, {{0, -1.0}, {g_start, 0.25}, {3 * g_second, 0.5}, {4 * g_second, 1.0}});
	REQUIRE(f.count("markers") == 1);
	CHECK(f.call("project.get").at("markers").at(0).at("position") != g_second);
	f.call("history.undo");
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}});
	CHECK(f.count("markers") == 2);

	// The tail keeps the ids; the curve ends at the cut with its value there.
	const Json tail = f.call("range.cutTail", {{"position", g_end}, {"tracks", tracks}}).at("events");
	CHECK(tail == Json({f.event, f.midiPart}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_end}});
	f.checkPoints(f.pan, {{0, -1.0}, {3 * g_second, 0.5}, {g_end, 0.75}});
	f.checkPoints(f.modulation, {{0, 0.0}, {g_bar + (3 * g_quarter), 0.875}});
	CHECK(f.count("markers") == 1);
	f.call("history.undo");

	// By default at the project cursor and on every track; what lies wholly on that side goes, and locked events stay.
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	f.call("transport.locate", {{"position", 4 * g_second}});
	f.call("range.cutHead");
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	CHECK(f.spans(f.midiTrack).empty());
	CHECK(f.count("audioEvents") == 1); // the locked one
}

TEST_CASE("range.cutTail ends the automation in a gap with virgin territory, and takes that of the busses", "[unit]")
{
	RangeFixture f;
	using Listed = std::vector<std::tuple<int64_t, double, bool>>;
	const Json bus = f.call("project.get").at("busses").at(0).at("id");
	const auto lane = f.call("automationLane.add", {{"bus", bus}, {"target", {{"type", "strip"}, {"parameter", 0}}}})
						  .at("lane")
						  .at("id")
						  .get<int64_t>();
	// A bus has a musical time base: from the start to 4 seconds.
	f.call("automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}, {{"position", 2 * g_bar}, {"value", -12.0}}}}});
	const auto points = [&f, &bus]
	{
		Listed list;
		const Json lanes = f.call("automationLane.list", {{"bus", bus}}).at("lanes");
		for (const Json& point : lanes.at(0).at("points"))
			list.emplace_back(
				point.at("position").get<int64_t>(), point.at("value").get<double>(), point.value("terminator", false));
		return list;
	};
	const Listed whole = points();
	REQUIRE(whole.size() == 2);
	const Listed pan = f.points(f.pan);
	// The pre gain lane plays as a gain, so the edge at halfway a 0 dB to -12 dB ramp gets the gain's value there,
	// not -6 dB (#3065).
	const double atCut = 20.0 * std::log10((1.0 + ((std::pow(10.0, -12.0 / 20.0) - 1.0) * 0.5)));

	// A track named: its curve only. A bus named: that alone, and no events.
	f.call("range.cutTail", {{"position", g_end}, {"tracks", {f.audioTrack}}});
	CHECK(points() == whole);
	CHECK(f.points(f.pan) == Listed{{0, -1.0, false}, {3 * g_second, 0.5, false}, {g_end, 0.75, false}});
	f.call("history.undo");
	f.call("range.cutTail", {{"position", 2 * g_second}, {"tracks", {bus}}});
	CHECK(points() == Listed{{0, 0.0, false}, {g_bar, atCut, false}});
	CHECK(f.points(f.pan) == pan);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	f.call("history.undo");

	// With virgin territory what lies after the cut is a gap, on every track and bus by default.
	f.call("automation.set", {{"virginTerritory", true}});
	f.call("range.cutTail", {{"position", 2 * g_second}});
	CHECK(points() == Listed{{0, 0.0, false}, {g_bar, atCut, true}});
	CHECK(f.points(f.pan) == Listed{{0, -1.0, false}, {2 * g_second, 0.0, true}});
}

TEST_CASE("range.cutHead and range.cutTail with events cut only those, and leave locked ones as they are", "[unit]")
{
	RangeFixture f;
	const int64_t other = f.audioEvent(f.audioTrack);
	const size_t steps = f.steps();
	const Json head = f.call("range.cutHead", {{"position", g_start}, {"events", {f.event, f.midiPart}}}).at("events");
	REQUIRE(head.size() == 2);
	CHECK(f.steps() == steps + 1);
	CHECK(f.audio(head.at(0)).at("position") == g_start);
	CHECK(f.midi(head.at(1)).at("length") == 3 * g_quarter);
	CHECK(f.audio(other).at("position") == g_second);
	f.checkPoints(f.pan, {{0, -1.0}, {3 * g_second, 0.5}, {4 * g_second, 1.0}}); // no automation
	f.call("history.undo");

	f.call("event.set", {{"events", {f.midiPart}}, {"lock", true}});
	const Json tail =
		f.call("range.cutTail", {{"position", 2 * g_second}, {"events", {f.event, f.midiPart}}}).at("events");
	CHECK(tail == Json({f.event, f.midiPart}));
	CHECK(f.audio(f.event).at("length") == g_second);
	CHECK(f.midi(f.midiPart).at("length") == g_bar);

	// One wholly on the side cut goes. Nothing to cut leaves no undo step.
	CHECK(f.call("range.cutTail", {{"position", g_second}, {"events", {f.event}}}).at("events").empty());
	const size_t before = f.steps();
	CHECK(f.call("range.cutHead", {{"position", 0}, {"events", {other}}}).at("events") == Json({other}));
	CHECK(f.steps() == before);
	CHECK_THAT(f.fails("range.cutHead", {{"events", {other}}, {"tracks", {f.audioTrack}}}), ContainsSubstring("both"));
}

TEST_CASE("range.fill fills a range with copies of the clipboard, cutting the last one at its end", "[unit]")
{
	RangeFixture f;
	CHECK_THAT(f.fails("range.fill", {{"start", 0}, {"end", g_second}}), ContainsSubstring("nothing"));
	f.call("range.copy", f.range());
	const size_t steps = f.steps();
	const int64_t end = (25 * g_second) / 4;
	CHECK(f.call("range.fill", {{"start", 4 * g_second}, {"end", end}}).at("events").size() == 6);
	CHECK(f.steps() == steps + 1);
	CHECK(f.spans(f.audioTrack) ==
		Spans{{g_second, 3 * g_second}, {4 * g_second, (9 * g_second) / 2}, {5 * g_second, (11 * g_second) / 2},
			{6 * g_second, end}});
	CHECK(f.spans(f.midiTrack) ==
		Spans{{2 * g_second, 4 * g_second}, {4 * g_second, 5 * g_second}, {5 * g_second, 6 * g_second},
			{6 * g_second, end}});
	// The automation of each copy, the last one's cut at the range's end, where the curve goes on as it was.
	f.checkPoints(f.pan,
		{{0, -1.0}, {3 * g_second, 0.5}, {4 * g_second, 1.0}, {4 * g_second, 0.25}, {(9 * g_second) / 2, 0.5},
			{5 * g_second, 0.75}, {5 * g_second, 0.25}, {(11 * g_second) / 2, 0.5}, {6 * g_second, 0.75},
			{6 * g_second, 0.25}, {end, 0.375}, {end, 1.0}});
	f.call("history.undo");
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});

	// A range shorter than the clipboard holds the first part of one copy; onto other tracks as range.paste.
	const int64_t audio2 = f.track("audio", "linear");
	const int64_t midi2 = f.track("midi");
	f.call("range.fill", {{"start", 0}, {"end", g_second / 4}, {"track", audio2}});
	CHECK(f.spans(audio2) == Spans{{0, g_second / 4}});
	CHECK(f.spans(midi2) == Spans{{0, g_second / 4}});
	CHECK_THAT(f.fails("range.fill", {{"start", 0}, {"end", g_second}, {"track", midi2}}), ContainsSubstring("tracks"));
	CHECK_THAT(f.fails("range.fill", {{"start", 0}, {"end", 1001 * g_second}}), ContainsSubstring("1000"));
	CHECK_THAT(f.fails("range.fill", {{"start", g_second}, {"end", g_second}}), ContainsSubstring("after its start"));
}

TEST_CASE("range.fill keeps copies of a bar on the bars at a tempo whose bars lie between samples", "[unit]")
{
	Fixture f;
	f.call("project.set", {{"tempo", 133.7}});
	const int64_t track = f.track("midi");
	const int64_t part = f.part(track);
	const auto sample = [&f, track](int64_t bar) { return f.sampleOf(track, bar * g_bar); };
	// Copied as an event and as a range.
	const bool ranged = GENERATE(false, true);
	if (ranged)
		f.call("range.copy", {{"start", sample(1)}, {"end", sample(2)}, {"tracks", {track}}});
	else
		f.call("range.copy", {{"events", {part}}});
	const Json filled = f.call("range.fill", {{"start", sample(4)}, {"end", sample(40)}}).at("events");
	REQUIRE(filled.size() == 36);
	for (size_t i = 0; i < filled.size(); ++i)
	{
		const Json copy = f.midi(filled.at(i));
		CHECK(copy.at("position") == static_cast<int64_t>(4 + i) * g_bar);
		CHECK(copy.at("length") == g_bar);
	}
}

TEST_CASE("range.copy and range.cut keep the range for range.paste, which can paste time", "[unit]")
{
	RangeFixture f;
	CHECK_THAT(f.fails("range.paste", Json::object()), ContainsSubstring("nothing"));

	// Copying changes nothing and records no undo step.
	const size_t steps = f.steps();
	const Json copied = f.call("range.copy", f.range());
	CHECK(copied.at("events") == 2);
	CHECK(copied.at("lanes") == 2);
	CHECK(f.steps() == steps);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});

	// Pasted at 4 seconds onto the tracks it came from: the piece of the event plays the same audio, the piece of the
	// part has its notes, the automation in the range replaces the curve there.
	const Json pasted = f.call("range.paste", {{"position", 4 * g_second}}).at("events");
	REQUIRE(pasted.size() == 2);
	CHECK(f.audio(pasted[0]).at("position") == 4 * g_second);
	CHECK(f.audio(pasted[0]).at("offset") == (2 * g_second) + ((3 * g_second) / 2));
	CHECK(f.audio(pasted[0]).at("length") == g_second / 2);
	const Json part = f.midi(pasted[1]);
	CHECK(part.at("position") == 2 * g_bar);
	CHECK(part.at("length") == 2 * g_quarter);
	REQUIRE(part.at("notes").size() == 2);
	CHECK(part.at("notes")[0].at("pitch") == 61);
	f.checkPoints(f.pan,
		{{0, -1.0}, {3 * g_second, 0.5}, {4 * g_second, 1.0}, {4 * g_second, 0.25}, {(9 * g_second) / 2, 0.5},
			{5 * g_second, 0.75}, {5 * g_second, 1.0}});

	// Cut Time takes the range out and closes the gap; Paste Time at the range's start puts it back.
	f.call("history.undo");
	f.call("range.cut", f.range({{"time", true}}));
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_start, 3 * g_second}});
	f.call("range.paste", {{"position", g_start}, {"time", true}});
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}, {g_start, 3 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_start, g_end}, {g_end, 4 * g_second}});

	// Onto other tracks: the first copied track goes to track, the next to the track below it. The types must fit.
	const int64_t audio2 = f.track("audio", "linear");
	const int64_t midi2 = f.track("instrument");
	f.call("range.paste", {{"position", 0}, {"track", audio2}});
	CHECK(f.spans(audio2) == Spans{{0, g_second / 2}});
	CHECK(f.spans(midi2) == Spans{{0, g_second}});
	CHECK_THAT(f.fails("range.paste", {{"track", f.midiTrack}}), ContainsSubstring("audio track"));
	CHECK_THAT(f.fails("range.paste", {{"track", midi2}}), ContainsSubstring("enough tracks"));
}

TEST_CASE("range.move moves what is in the range, or copies it, in one undo step and without the clipboard", "[unit]")
{
	RangeFixture f;
	const size_t steps = f.steps();

	// Moved to 5 seconds: the pieces in the range go there, cut at its edges, and the rest stays.
	const Json moved = f.call("range.move", f.range({{"position", 5 * g_second}})).at("events");
	CHECK(moved.size() == 2);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}, {5 * g_second, (11 * g_second) / 2}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_end, 4 * g_second}, {5 * g_second, 6 * g_second}});
	CHECK(f.steps() == steps + 1);
	CHECK_THAT(f.fails("range.paste", Json::object()), ContainsSubstring("nothing"));
	// The automation in the range goes with it: the value at the range's start holds where it was, up to its end, and
	// the curve from 2.5 to 3.5 seconds, with the curve's values at the edges, plays from 5 to 6 seconds, where the
	// curve before and after it goes on. The modulation has no point in the range, but its ramp goes across it.
	f.checkPoints(f.pan,
		{{0, -1.0}, {g_start, 0.25}, {g_end, 0.75}, {4 * g_second, 1.0}, {5 * g_second, 1.0}, {5 * g_second, 0.25},
			{(11 * g_second) / 2, 0.5}, {6 * g_second, 0.75}, {6 * g_second, 1.0}});
	f.checkPoints(f.modulation,
		{{0, 0.0}, {g_bar + g_quarter, 0.625}, {g_bar + (3 * g_quarter), 0.875}, {2 * g_bar, 1.0},
			{(2 * g_bar) + (2 * g_quarter), 1.0}, {(2 * g_bar) + (2 * g_quarter), 0.625}, {3 * g_bar, 0.875},
			{3 * g_bar, 1.0}});
	// The automation in the range moves as range.cut and range.paste move it, on both tracks.
	using LanePoints = std::vector<std::tuple<int64_t, int64_t, double, bool>>; // lane, position, value, terminator
	const auto points = [&f]()
	{
		LanePoints result;
		const Json lanes = f.call("automationLane.list");
		for (const Json& lane : lanes.at("lanes"))
			for (const Json& point : lane.at("points"))
				result.emplace_back(lane.at("id").get<int64_t>(), point.at("position").get<int64_t>(),
					point.at("value").get<double>(), point.value("terminator", false));
		return result;
	};
	const LanePoints movedPoints = points();
	f.call("history.undo");
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	const LanePoints before = points();
	CHECK(movedPoints != before);
	f.call("range.cut", f.range());
	f.call("range.paste", {{"position", 5 * g_second}});
	CHECK(points() == movedPoints);
	f.call("history.undo");
	f.call("history.undo");
	REQUIRE(points() == before);

	// With copy, a copy goes there and the range stays as it was.
	f.call("range.move", f.range({{"position", 5 * g_second}, {"copy", true}}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}, {5 * g_second, (11 * g_second) / 2}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}, {5 * g_second, 6 * g_second}});
	f.call("history.undo");

	// A locked event stays where it is, as range.delete leaves it, and isn't copied either.
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	f.call("range.move", f.range({{"position", 5 * g_second}}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	CHECK(f.spans(f.midiTrack).size() == 3);

	CHECK_THAT(f.fails("range.move", f.range()), ContainsSubstring("position"));
	CHECK_THAT(f.fails("range.move", f.range({{"position", -1}})), ContainsSubstring("before the project start"));
}

TEST_CASE("range.move onto other tracks moves each of the range's tracks by as many tracks as its top one, or copies "
		  "it there",
	"[unit]")
{
	RangeFixture f;
	const int64_t audio2 = f.track("audio", "linear");
	const int64_t hidden = f.track("audio", "linear"); // which the move skips, as the project window does
	f.call("trackVisibility.set", {{"hidden", Json::array({hidden})}});
	const int64_t midi2 = f.track("instrument");
	const int64_t pan2 = f.lane(audio2, {{"type", "pan"}}, {{0, 0.0}});
	const auto points = [&f](int64_t laneId)
	{
		Points result;
		const Json lanes = f.call("automationLane.list");
		for (const Json& lane : lanes.at("lanes"))
			if (lane.at("id") == laneId)
				for (const Json& point : lane.at("points"))
					result.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>());
		return result;
	};
	const auto state = [&]
	{
		return std::make_tuple(
			f.spans(f.audioTrack), f.spans(f.midiTrack), f.spans(audio2), f.spans(midi2), points(f.pan), points(pan2));
	};
	const auto before = state();

	// Onto the two tracks below: what lies in the range goes there as range.cut and range.paste onto track put it,
	// the automation too, and keeps its ids, in one undo step.
	const size_t steps = f.steps();
	const Json moved = f.call("range.move", f.range({{"position", 5 * g_second}, {"track", audio2}})).at("events");
	REQUIRE(moved.size() == 2);
	CHECK(f.audio(moved[0]).at("track") == audio2);
	CHECK(f.midi(moved[1]).at("track") == midi2);
	CHECK(f.spans(audio2) == Spans{{5 * g_second, (11 * g_second) / 2}});
	CHECK(f.spans(midi2) == Spans{{5 * g_second, 6 * g_second}});
	CHECK(f.steps() == steps + 1);
	const auto movedState = state();
	f.call("history.undo");
	REQUIRE(state() == before);
	f.call("range.cut", f.range());
	f.call("range.paste", {{"position", 5 * g_second}, {"track", audio2}});
	CHECK(state() == movedState);
	f.call("history.undo");
	f.call("history.undo");
	REQUIRE(state() == before);

	// With copy the range stays and a copy goes there.
	f.call("range.move", f.range({{"position", 0}, {"track", audio2}, {"copy", true}}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	CHECK(f.spans(audio2) == Spans{{0, g_second / 2}});
	CHECK(f.spans(midi2) == Spans{{0, g_second}});
	f.call("history.undo");

	// The tracks there must take the events, and there must be as many: a refused move changes nothing.
	CHECK_THAT(
		f.fails("range.move", f.range({{"position", 0}, {"track", f.midiTrack}})), ContainsSubstring("audio track"));
	CHECK_THAT(f.fails("range.move", f.range({{"position", 0}, {"track", midi2}})), ContainsSubstring("enough tracks"));
	CHECK_THAT(f.fails("range.move", f.range({{"position", 0}, {"track", 999}})), ContainsSubstring("no track"));
	CHECK(state() == before);

	// Shown, the track below audio2 is that audio track.
	f.call("trackVisibility.set", {{"hidden", Json::array()}});
	CHECK_THAT(f.fails("range.move", f.range({{"position", 0}, {"track", audio2}})), ContainsSubstring("MIDI parts"));
}

TEST_CASE("range.move and range.paste onto other tracks count a folded folder's lane once, as the event display does",
	"[unit]")
{
	// A folded folder's lane shows the events of the tracks inside it (#1978): a range's tracks land as many lanes on
	// as its top one, past such a lane, and the tracks of a range in that lane land in the lane it goes to.
	Fixture f;
	const int64_t top = f.track("midi");
	const int64_t second = f.track("midi");
	const int64_t folder = f.track("folder");
	const int64_t inside = f.track("midi");
	f.call("track.move", {{"track", inside}, {"parent", folder}, {"index", 0}});
	const int64_t below = f.track("midi");
	const int64_t other = f.track("folder");
	const int64_t otherInside = f.track("midi");
	f.call("track.move", {{"track", otherInside}, {"parent", other}, {"index", 0}});
	f.call("trackLayout.set", {{"folded", {folder, other}}});
	const int64_t part = f.part(second);
	// The part, from 2 to 4 seconds.
	const Json range = {{"start", 2 * g_second}, {"end", 4 * g_second}, {"tracks", {top, second}}};
	const auto onto = [&range](int64_t track)
	{
		Json parameters = range;
		parameters["position"] = 2 * g_second;
		parameters["track"] = track;
		return parameters;
	};

	// The range's top track onto the folder's lane: its second track onto the track after it, not into the folder.
	f.call("range.move", onto(folder));
	CHECK(f.midi(part).at("track") == below);
	f.call("history.undo");
	f.call("range.copy", range);
	const Json pasted = f.call("range.paste", {{"position", 2 * g_second}, {"track", folder}}).at("events");
	REQUIRE(pasted.size() == 1);
	CHECK(f.midi(pasted[0]).at("track") == below);
	f.call("history.undo");

	// Unfolded, the folder's track is the one after it.
	f.call("trackLayout.set", {{"folded", {other}}});
	f.call("range.move", onto(folder));
	CHECK(f.midi(part).at("track") == inside);
	f.call("history.undo");
	f.call("trackLayout.set", {{"folded", {folder, other}}});

	// Onto a track inside a folded folder, the top track goes there. A range in the folder's lane goes into the
	// tracks of the lane it lands on, in their order, and a lane without as many refuses it.
	f.call("range.move",
		{{"start", 2 * g_second}, {"end", 4 * g_second}, {"tracks", {second}}, {"position", 2 * g_second},
			{"track", inside}});
	REQUIRE(f.midi(part).at("track") == inside);
	const Json folded = {{"start", 2 * g_second}, {"end", 4 * g_second}, {"tracks", {folder}}};
	Json move = folded;
	move["position"] = 2 * g_second;
	move["track"] = other;
	f.call("range.move", move);
	CHECK(f.midi(part).at("track") == otherInside);
	f.call("history.undo");
	f.call("range.copy", folded);
	const Json copied = f.call("range.paste", {{"position", 2 * g_second}, {"track", other}}).at("events");
	REQUIRE(copied.size() == 1);
	CHECK(f.midi(copied[0]).at("track") == otherInside);
	f.call("history.undo");
	move["track"] = below;
	CHECK_THAT(f.fails("range.move", move), ContainsSubstring("enough tracks"));
	CHECK_THAT(
		f.fails("range.paste", {{"position", 2 * g_second}, {"track", below}}), ContainsSubstring("enough tracks"));
	CHECK(f.midi(part).at("track") == inside);
}

TEST_CASE("range.move onto its own range takes the automation out before it puts it back", "[unit]")
{
	RangeFixture f;
	// Moved half a second later, onto the second half of where it was: the events' pieces and the curve in the range
	// play from 3 to 4 seconds, and from 2.5 to 3 seconds the value at the range's start holds.
	f.call("range.move", f.range({{"position", 3 * g_second}}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}, {3 * g_second, g_end}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {3 * g_second, 4 * g_second}, {g_end, 4 * g_second}});
	f.checkPoints(f.pan,
		{{0, -1.0}, {g_start, 0.25}, {3 * g_second, 0.25}, {3 * g_second, 0.25}, {g_end, 0.5}, {4 * g_second, 0.75},
			{4 * g_second, 1.0}});
	f.checkPoints(f.modulation,
		{{0, 0.0}, {g_bar + g_quarter, 0.625}, {g_bar + (2 * g_quarter), 0.625}, {g_bar + (2 * g_quarter), 0.625},
			{2 * g_bar, 0.875}, {2 * g_bar, 1.0}});

	// Moved half a second earlier, onto the first half of where it was.
	f.call("history.undo");
	f.call("range.move", f.range({{"position", 2 * g_second}}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}, {2 * g_second, (5 * g_second) / 2}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {2 * g_second, 3 * g_second}, {g_end, 4 * g_second}});
	f.checkPoints(f.pan,
		{{0, -1.0}, {2 * g_second, 0.0}, {2 * g_second, 0.25}, {g_start, 0.5}, {3 * g_second, 0.75},
			{3 * g_second, 0.25}, {g_end, 0.75}, {4 * g_second, 1.0}});
	f.checkPoints(f.modulation,
		{{0, 0.0}, {g_bar, 0.5}, {g_bar, 0.625}, {g_bar + (2 * g_quarter), 0.875}, {g_bar + (2 * g_quarter), 0.625},
			{g_bar + (3 * g_quarter), 0.875}, {2 * g_bar, 1.0}});
	f.call("history.undo");
	f.checkPoints(f.pan, {{0, -1.0}, {3 * g_second, 0.5}, {4 * g_second, 1.0}});
	f.checkPoints(f.modulation, {{0, 0.0}, {2 * g_bar, 1.0}});
}

TEST_CASE("range.move keeps the ids of what it moves, the crossfades between moved events and shared copies", "[unit]")
{
	RangeFixture f;
	// On another audio track, event a from 6 to 8 seconds and b from 7.5 to 9 seconds, which crossfades from a; on
	// another MIDI track a part and a shared copy of it, at bars 4 and 5 (6 and 8 seconds). The range is 5.5 to 10
	// seconds on these two tracks.
	const int64_t audio = f.track("audio", "linear");
	const auto add = [&f, audio](int64_t position, int64_t length)
	{
		return f
			.call("audioEvent.add",
				{{"track", audio}, {"clip", f.audio(f.event).at("clip")}, {"position", position}, {"offset", 0},
					{"length", length}})
			.at("event")
			.at("id")
			.get<int64_t>();
	};
	const int64_t a = add(6 * g_second, 2 * g_second);
	const int64_t b = add((15 * g_second) / 2, (3 * g_second) / 2);
	f.call("event.crossfade", {{"events", {a, b}}});
	// Where they land, event c from 12 to 13 seconds, newer and so in front of them before the move.
	const int64_t c = add(12 * g_second, g_second);
	// Where an event is in the stack: front, or its id while it was never brought to the front.
	const auto front = [&f](int64_t event)
	{
		const auto set = f.audio(event).at("front").get<int64_t>();
		return set != 0 ? set : event;
	};
	REQUIRE(front(c) > front(b));
	REQUIRE(front(b) > front(a));
	REQUIRE(f.audio(b).at("crossfade").at("from") == a);
	const int64_t midi = f.track("midi");
	const int64_t original = f.part(midi);
	f.call("event.move", {{"events", {original}}, {"ticks", 2 * g_bar}});
	const int64_t shared =
		f.call("event.duplicate", {{"events", {original}}, {"shared", true}}).at("events")[0].get<int64_t>();
	REQUIRE(f.midi(shared).at("position") == 4 * g_bar);
	REQUIRE(f.midi(shared).at("shared") != 0);
	const Json moved = {{"start", (11 * g_second) / 2}, {"end", 10 * g_second}, {"tracks", {audio, midi}},
		{"position", (23 * g_second) / 2}};

	// Moved by 6 seconds, everything in the range keeps its id: a, b, the part and the shared copy, which stays one.
	const Json events = f.call("range.move", moved).at("events");
	CHECK(std::set<int64_t>(events.begin(), events.end()) == std::set<int64_t>{a, b, original, shared});
	CHECK(f.audio(a).at("position") == 12 * g_second);
	CHECK(f.audio(b).at("position") == (27 * g_second) / 2);
	CHECK(f.audio(b).at("crossfade").at("from") == a);
	CHECK(f.midi(original).at("position") == 6 * g_bar);
	CHECK(f.midi(shared).at("position") == 7 * g_bar);
	CHECK(f.midi(shared).at("shared") == f.midi(original).at("shared"));
	CHECK(f.midi(shared).at("shared") != 0);
	// The moved audio comes in front of c, in the order it was stacked: b in front of a.
	CHECK(front(a) > front(c));
	CHECK(front(b) > front(a));

	// Undo puts it all back, and redo moves it again with the same ids.
	f.call("history.undo");
	CHECK(f.audio(a).at("position") == 6 * g_second);
	CHECK(f.midi(original).at("position") == 3 * g_bar);
	CHECK(front(c) > front(b));
	f.call("history.redo");
	CHECK(f.audio(a).at("position") == 12 * g_second);
	CHECK(f.audio(b).at("crossfade").at("from") == a);
	CHECK(f.midi(shared).at("position") == 7 * g_bar);
	CHECK(f.midi(shared).at("shared") == f.midi(original).at("shared"));
	CHECK(front(a) > front(c));
	f.call("history.undo");

	// A crossfade between an event that moves and one that stays ends: a locked a stays, b moves; or a locked b stays
	// and a moves.
	f.call("event.set", {{"events", {a}}, {"lock", true}});
	f.call("range.move", moved);
	CHECK(f.audio(a).at("position") == 6 * g_second);
	CHECK(f.audio(b).at("position") == (27 * g_second) / 2);
	CHECK(!f.audio(b).at("crossfade").is_object());
	f.call("history.undo");
	f.call("history.undo");
	REQUIRE(f.audio(b).at("crossfade").at("from") == a);
	f.call("event.set", {{"events", {b}}, {"lock", true}});
	f.call("range.move", moved);
	CHECK(f.audio(a).at("position") == 12 * g_second);
	CHECK(f.audio(b).at("position") == (15 * g_second) / 2);
	CHECK(!f.audio(b).at("crossfade").is_object());
}

TEST_CASE("range.move gives a new id to the piece after a cut: the moved one of what starts before the range, the one "
		  "that stays of what crosses its end",
	"[unit]")
{
	RangeFixture f;
	// The audio event (1 to 3 seconds) and the part (2 to 4 seconds) start before the range from 2.5 to 3.5 seconds:
	// the pieces in it are new, and the events keep their ids where they were.
	Json events = f.call("range.move", f.range({{"position", 5 * g_second}})).at("events");
	REQUIRE(events.size() == 2);
	for (const Json& id : events)
		CHECK((id != f.event && id != f.midiPart));
	CHECK(f.audio(f.event).at("position") == g_second);
	CHECK(f.audio(f.event).at("length") == (3 * g_second) / 2);
	CHECK(f.midi(f.midiPart).at("position") == g_bar);
	CHECK(f.midi(f.midiPart).at("length") == g_quarter);
	f.call("history.undo");

	// They start in the range from 0.5 to 2.5 seconds and cross its end: the moved pieces keep their ids, and the
	// pieces that stay are new.
	events = f.call("range.move", f.range({{"start", g_second / 2}, {"end", g_start}, {"position", 6 * g_second}}))
				 .at("events");
	CHECK(std::set<int64_t>(events.begin(), events.end()) == std::set<int64_t>{f.event, f.midiPart});
	CHECK(f.audio(f.event).at("position") == (13 * g_second) / 2);
	CHECK(f.audio(f.event).at("length") == (3 * g_second) / 2);
	CHECK(f.midi(f.midiPart).at("position") == (3 * g_bar) + (3 * g_quarter));
	CHECK(f.midi(f.midiPart).at("length") == g_quarter);
	CHECK(f.spans(f.audioTrack) == Spans{{g_start, 3 * g_second}, {(13 * g_second) / 2, 8 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{g_start, 4 * g_second}, {(15 * g_second) / 2, 8 * g_second}});
}

TEST_CASE("range.move keeps a crossfade across an audio part's edge when both events move, and ends it when one stays",
	"[unit]")
{
	RangeFixture f;
	// On another audio track, event a from 6 to 8 seconds in an audio part, and b from 7.5 to 9 seconds outside it,
	// which crossfades from a. The range is 5.5 to 10 seconds on that track, moved by 6 seconds.
	const int64_t audio = f.track("audio", "linear");
	const auto add = [&f, audio](int64_t position, int64_t length)
	{
		return f
			.call("audioEvent.add",
				{{"track", audio}, {"clip", f.audio(f.event).at("clip")}, {"position", position}, {"offset", 0},
					{"length", length}})
			.at("event")
			.at("id")
			.get<int64_t>();
	};
	const int64_t a = add(6 * g_second, 2 * g_second);
	const int64_t b = add((15 * g_second) / 2, (3 * g_second) / 2);
	const int64_t part = f.call("event.toPart", {{"events", {a}}}).at("events").at(0).get<int64_t>();
	f.call("event.crossfade", {{"events", {a, b}}});
	REQUIRE(f.audio(a).at("part") == part);
	REQUIRE(f.audio(b).at("part") == 0);
	REQUIRE(f.audio(b).at("crossfade").at("from") == a);
	const Json moved = {
		{"start", (11 * g_second) / 2}, {"end", 10 * g_second}, {"tracks", {audio}}, {"position", (23 * g_second) / 2}};

	// The part and b move: the part's event counts as moved, so the crossfade stays.
	const Json events = f.call("range.move", moved).at("events");
	CHECK(std::set<int64_t>(events.begin(), events.end()) == std::set<int64_t>{part, b});
	CHECK(f.audio(a).at("position") == 12 * g_second);
	CHECK(f.audio(b).at("position") == (27 * g_second) / 2);
	CHECK(f.audio(b).at("crossfade").at("from") == a);
	f.call("history.undo");
	REQUIRE(f.audio(b).at("crossfade").at("from") == a);

	// b locked stays and the part moves, or the part locked stays and b moves: the crossfade ends either way.
	f.call("event.set", {{"events", {b}}, {"lock", true}});
	f.call("range.move", moved);
	CHECK(f.audio(a).at("position") == 12 * g_second);
	CHECK(f.audio(b).at("position") == (15 * g_second) / 2);
	CHECK(!f.audio(b).at("crossfade").is_object());
	f.call("history.undo");
	f.call("history.undo");
	REQUIRE(f.audio(b).at("crossfade").at("from") == a);
	f.call("event.set", {{"events", {part}}, {"lock", true}});
	f.call("range.move", moved);
	CHECK(f.audio(a).at("position") == 6 * g_second);
	CHECK(f.audio(b).at("position") == (27 * g_second) / 2);
	CHECK(!f.audio(b).at("crossfade").is_object());
}

TEST_CASE("range.move keeps the shared copies that it holds whole, and one that it cuts at an edge becomes a real copy",
	"[unit]")
{
	RangeFixture f;
	// On another MIDI track a part at bar 4 (6 to 8 seconds) and two shared copies of it after it, at bars 5 and 6.
	// The range from 5.5 to 11 seconds holds the part and the first copy whole and cuts the second one at 11 seconds.
	const int64_t midi = f.track("midi");
	const int64_t original = f.part(midi);
	f.call("event.move", {{"events", {original}}, {"ticks", 2 * g_bar}});
	const int64_t first =
		f.call("event.duplicate", {{"events", {original}}, {"shared", true}}).at("events")[0].get<int64_t>();
	const int64_t second =
		f.call("event.duplicate", {{"events", {first}}, {"shared", true}}).at("events")[0].get<int64_t>();
	REQUIRE(f.midi(second).at("position") == 5 * g_bar);
	const Json group = f.midi(original).at("shared");
	REQUIRE(group != 0);
	REQUIRE(f.midi(second).at("shared") == group);

	const Json events = f.call("range.move",
							 {{"start", (11 * g_second) / 2}, {"end", 11 * g_second}, {"tracks", {midi}},
								 {"position", (31 * g_second) / 2}})
							.at("events");
	CHECK(std::set<int64_t>(events.begin(), events.end()) == std::set<int64_t>{original, first, second});
	// The part and the first copy moved by 10 seconds, 5 bars, and are still shared copies of each other.
	CHECK(f.midi(original).at("position") == 8 * g_bar);
	CHECK(f.midi(first).at("position") == 9 * g_bar);
	CHECK(f.midi(original).at("shared") == group);
	CHECK(f.midi(first).at("shared") == group);
	// The second copy's piece in the range moved with its first two notes, and it and the piece after the cut are
	// real copies, with notes of their own.
	CHECK(f.midi(second).at("position") == 10 * g_bar);
	CHECK(f.midi(second).at("length") == 2 * g_quarter);
	CHECK(f.midi(second).at("shared") == 0);
	CHECK(f.midi(second).at("notes").size() == 2);
	const Json parts = f.call("project.get").at("midiParts");
	const auto after = std::find_if(parts.begin(), parts.end(),
		[](const Json& part) { return part.at("position") == (5 * g_bar) + (2 * g_quarter); });
	REQUIRE(after != parts.end());
	CHECK(after->at("shared") == 0);
	CHECK(after->at("notes").size() == 2);
	CHECK(f.midi(original).at("notes").size() == 4);
}

TEST_CASE("range.move keeps the stacking order of every moved audio event, in audio parts or not", "[unit]")
{
	RangeFixture f;
	const int64_t audio = f.track("audio", "linear");
	const auto add = [&f, audio](int64_t position)
	{
		return f
			.call("audioEvent.add",
				{{"track", audio}, {"clip", f.audio(f.event).at("clip")}, {"position", position}, {"offset", 0},
					{"length", 2 * g_second}})
			.at("event")
			.at("id")
			.get<int64_t>();
	};
	const auto toPart = [&f](const std::vector<int64_t>& events)
	{ return f.call("event.toPart", {{"events", events}}).at("events").at(0).get<int64_t>(); };
	// Where an event is in the stack: front, or its id while it was never brought to the front.
	const auto front = [&f](int64_t event)
	{
		const auto set = f.audio(event).at("front").get<int64_t>();
		return set != 0 ? set : event;
	};
	// The range is 5.5 to 10 seconds on the track; moved by 6 seconds, it lands on event c from 12 to 14 seconds,
	// which is added last and so is in front of everything before the move.
	const Json moved = {
		{"start", (11 * g_second) / 2}, {"end", 10 * g_second}, {"tracks", {audio}}, {"position", (23 * g_second) / 2}};
	const auto checkStack = [&front](const std::vector<int64_t>& order, int64_t c)
	{
		for (size_t i = 1; i < order.size(); ++i)
		{
			INFO("event " << i << " of the stack");
			CHECK(front(order[i]) > front(order[i - 1]));
		}
		CHECK(front(order[0]) > front(c));
	};

	SECTION("an event between two of an audio part's")
	{
		// a, e and b overlap, added in that order; a and b go into a part, e stays loose between them in the stack.
		const int64_t a = add(6 * g_second);
		const int64_t e = add((13 * g_second) / 2);
		const int64_t b = add(7 * g_second);
		const int64_t part = toPart({a, b});
		const int64_t c = add(12 * g_second);
		REQUIRE(f.audio(e).at("part") == 0);
		REQUIRE(front(a) < front(e));
		REQUIRE(front(e) < front(b));

		const Json events = f.call("range.move", moved).at("events");
		CHECK(std::set<int64_t>(events.begin(), events.end()) == std::set<int64_t>{part, e});
		CHECK(f.audio(a).at("position") == 12 * g_second);
		CHECK(f.audio(e).at("position") == (25 * g_second) / 2);
		checkStack({a, e, b}, c);
		f.call("history.undo");
		CHECK(f.audio(a).at("position") == 6 * g_second);
		CHECK(front(e) < front(b));
		CHECK(front(c) > front(b));
		f.call("history.redo");
		checkStack({a, e, b}, c);
	}

	SECTION("two audio parts whose events interleave")
	{
		// p1, q1, p2 and q2 overlap, added in that order; p1 and p2 go into one part, q1 and q2 into another.
		const int64_t p1 = add(6 * g_second);
		const int64_t q1 = add((13 * g_second) / 2);
		const int64_t p2 = add(7 * g_second);
		const int64_t q2 = add((15 * g_second) / 2);
		const int64_t p = toPart({p1, p2});
		const int64_t q = toPart({q1, q2});
		const int64_t c = add(12 * g_second);

		const Json events = f.call("range.move", moved).at("events");
		CHECK(std::set<int64_t>(events.begin(), events.end()) == std::set<int64_t>{p, q});
		CHECK(f.audio(p1).at("position") == 12 * g_second);
		checkStack({p1, q1, p2, q2}, c);
	}
}

TEST_CASE(
	"range edits leave automation gaps without values, and with virgin territory range.delete makes one", "[unit]")
{
	using GapPoints = std::vector<std::tuple<int64_t, double, bool>>; // position, value, terminator
	Fixture f;
	const int64_t track = f.track("audio", "linear");
	const auto lane = f.call("automationLane.add", {{"track", track}, {"target", {{"type", "pan"}}}})
						  .at("lane")
						  .at("id")
						  .get<int64_t>();
	const auto points = [&]()
	{
		GapPoints result;
		const Json lanes = f.call("automationLane.list");
		for (const Json& point : lanes.at("lanes")[0].at("points"))
			result.emplace_back(
				point.at("position").get<int64_t>(), point.at("value").get<double>(), point.value("terminator", false));
		return result;
	};
	const auto range = [track](int64_t start, int64_t end)
	{ return Json{{"start", start}, {"end", end}, {"tracks", {track}}}; };

	SECTION("across a terminator")
	{
		// A ramp from -1 at 0 to 0 at the terminator at 1000, a gap up to 2000, then 1.
		f.call("automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", -1.0}}, {{"position", 1000}, {"value", 0.0}, {"terminator", true}},
						{{"position", 2000}, {"value", 1.0}}}}});
		// From the gap on: the gap goes on up to the range's end, where the curve goes on.
		f.call("range.delete", range(1500, 2500));
		CHECK(points() == GapPoints{{0, -1.0, false}, {1000, 0.0, true}, {2500, 1.0, false}});
		f.call("history.undo");
		// Into the gap: the value at the range's start holds up to its end, where the gap goes on up to 2000.
		f.call("range.delete", range(500, 1500));
		CHECK(points() == GapPoints{{0, -1.0, false}, {500, -0.5, false}, {1500, -0.5, true}, {2000, 1.0, false}});
		f.call("history.undo");
		// Insert Silence in the gap makes the gap longer.
		f.call("range.insertSilence", range(1500, 2000));
		CHECK(points() == GapPoints{{0, -1.0, false}, {1000, 0.0, true}, {2500, 1.0, false}});
		f.call("history.undo");
		// Pasted, the gap comes along and ends where the copy ends; the curve after it goes on there.
		f.call("range.copy", range(500, 1500));
		f.call("range.paste", {{"position", 3000}});
		CHECK(points() ==
			GapPoints{{0, -1.0, false}, {1000, 0.0, true}, {2000, 1.0, false}, {3000, 1.0, false}, {3000, -0.5, false},
				{3500, 0.0, true}, {4000, 0.5, true}, {4000, 1.0, false}});
	}
	SECTION("virgin territory")
	{
		f.call("automation.set", {{"virginTerritory", true}});
		f.call("automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", -1.0}}, {{"position", 1000}, {"value", 0.0}},
						{{"position", 2000}, {"value", 1.0}}}}});
		// The range becomes a gap: the curve to its left ends at a terminator at its start.
		f.call("range.delete", range(500, 1500));
		CHECK(points() == GapPoints{{0, -1.0, false}, {500, -0.5, true}, {1500, 0.5, false}, {2000, 1.0, false}});
		f.call("history.undo");
		// Across the lane's last point the curve ends at the range's start, not its end.
		f.call("range.delete", range(1500, 2500));
		CHECK(points() == GapPoints{{0, -1.0, false}, {1000, 0.0, false}, {1500, 0.5, true}});
		f.call("history.undo");
		// Delete Time closes the range: no gap is left.
		Json closed = range(500, 1500);
		closed["time"] = true;
		f.call("range.delete", closed);
		CHECK(points() == GapPoints{{0, -1.0, false}, {500, -0.5, false}, {500, 0.5, false}, {1000, 1.0, false}});
	}
	SECTION("a range on a segment of the curve, without points in it")
	{
		// A ramp from -1 at 1000 to 1 at 3000 with a terminator at 4000 and a gap to the last point at 5000. A range in
		// the ramp is automation data too (#724): it gets its edge points like a range with points in it.
		f.call("automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 1000}, {"value", -1.0}}, {{"position", 3000}, {"value", 1.0}},
						{{"position", 4000}, {"value", 1.0}, {"terminator", true}},
						{{"position", 5000}, {"value", 0.0}}}}});
		const GapPoints before = points();
		const GapPoints held{{1000, -1.0, false}, {1500, -0.5, false}, {2500, 0.5, false}, {3000, 1.0, false},
			{4000, 1.0, true}, {5000, 0.0, false}};
		// With initial values the value at the range's start holds up to its end, where the ramp goes on.
		f.call("range.delete", range(1500, 2500));
		CHECK(points() == held);
		CHECK(f.call("automationLane.list").at("lanes")[0].at("points")[1].at("shape") == "step");
		f.call("history.undo");
		CHECK(points() == before);
		// Up to the point at the ramp's end: the value holds up to it.
		f.call("range.delete", range(1500, 3000));
		CHECK(points() ==
			GapPoints{
				{1000, -1.0, false}, {1500, -0.5, false}, {3000, 1.0, false}, {4000, 1.0, true}, {5000, 0.0, false}});
		f.call("history.undo");
		// range.cut takes the piece of the ramp and leaves what range.delete leaves.
		CHECK(f.call("range.cut", range(1500, 2500)).at("lanes") == 1);
		CHECK(points() == held);
		f.call("history.undo");
		// A range in a gap, or before the first or after the last point, has none: nothing changes.
		const std::vector<std::pair<int64_t, int64_t>> empty{{200, 800}, {4200, 4800}, {5500, 6000}};
		for (const auto& [start, end] : empty)
		{
			const size_t steps = f.call("history.get").at("steps").size();
			f.call("range.delete", range(start, end));
			CHECK(points() == before);
			CHECK(f.call("history.get").at("steps").size() == steps);
		}

		// With virgin territory it becomes a gap: the ramp ends at a terminator at its start and goes on at its end.
		f.call("automation.set", {{"virginTerritory", true}});
		f.call("range.delete", range(1500, 2500));
		CHECK(points() ==
			GapPoints{{1000, -1.0, false}, {1500, -0.5, true}, {2500, 0.5, false}, {3000, 1.0, false},
				{4000, 1.0, true}, {5000, 0.0, false}});
		f.call("history.undo");
		f.call("range.delete", range(1500, 3000));
		CHECK(points() ==
			GapPoints{
				{1000, -1.0, false}, {1500, -0.5, true}, {3000, 1.0, false}, {4000, 1.0, true}, {5000, 0.0, false}});
		f.call("history.undo");
		for (const auto& [start, end] : empty)
		{
			f.call("range.delete", range(start, end));
			CHECK(points() == before);
		}
	}
}

TEST_CASE(
	"range edits that cut a MIDI part start the piece after each cut with its controller curves' values", "[unit]")
{
	// Reference manual p. 288 (#1910): so that the curves outside the range stay as they were, and a copy of the range
	// starts with the values they had at its start.
	RangeFixture f;
	// The part lies from 2 to 4 seconds, the range from its second quarter to its fourth.
	f.call("controller.add",
		{{"part", f.midiPart},
			{"controllers",
				{{{"position", 0}, {"number", 1}, {"value", 0.25}},
					{{"position", g_quarter / 2}, {"number", 1}, {"value", 0.5}},
					{{"position", 2 * g_quarter}, {"number", 1}, {"value", 0.75}},
					{{"position", 0}, {"type", "pitchBend"}, {"value", 0.625}},
					{{"position", 0}, {"number", 7}, {"channel", 1}, {"value", 1.0}},
					{{"position", g_quarter}, {"number", 7}, {"channel", 1}, {"value", 0.125}},
					{{"position", 0}, {"type", "program"}, {"number", 5}}}}});
	// A part's controllers by position, type, number, channel and value in thousandths; the part starts at a tick.
	using Controllers = std::set<std::tuple<int64_t, std::string, int, int, int64_t>>;
	const auto controllers = [&f](int64_t at)
	{
		Controllers result;
		const Json project = f.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("position") == at)
				for (const Json& c : part.at("controllers"))
					result.emplace(c.at("position").get<int64_t>(), c.at("type").get<std::string>(),
						c.value("number", 0), c.at("channel").get<int>(), std::llround(c.value("value", 0.0) * 1000));
		return result;
	};
	// The program change isn't a curve; CC 7 on channel 2 already has an event where the range starts.
	const Controllers inRange = {{0, "controller", 1, 0, 500}, {0, "pitchBend", 0, 0, 625},
		{0, "controller", 7, 1, 125}, {g_quarter, "controller", 1, 0, 750}};
	const Controllers after = {{0, "controller", 1, 0, 750}, {0, "pitchBend", 0, 0, 625}, {0, "controller", 7, 1, 125}};

	f.call("range.copy", f.range());
	f.call("range.paste", {{"position", 5 * g_second}});
	CHECK(controllers(10 * g_quarter) == inRange);
	f.call("history.undo");

	f.call("range.delete", f.range());
	CHECK(controllers(g_bar + (3 * g_quarter)) == after);
	CHECK(controllers(g_bar).size() == 5); // the piece before the range keeps what it had
	f.call("history.undo");
	CHECK(controllers(g_bar).size() == 7);

	// Crop cuts at the range's start on its own: the cropped piece starts with the curves' values, without the
	// program change.
	f.call("range.crop", f.range());
	CHECK(controllers(g_bar + g_quarter) == inRange);
	f.call("history.undo");
	CHECK(controllers(g_bar).size() == 7);
}

TEST_CASE("range.copy without a range copies everything between the locators: global copy", "[unit]")
{
	RangeFixture f;
	f.call("transport.set", {{"left", 2 * g_second}, {"right", 3 * g_second}});
	CHECK(f.call("range.copy").at("events") == 2);
	f.call("range.paste", {{"position", 6 * g_second}});
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}, {6 * g_second, 7 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}, {6 * g_second, 7 * g_second}});

	// A copied audio event whose clip is gone can't be pasted.
	f.call("range.cut");
	Json events = Json::array();
	const Json project = f.call("project.get");
	for (const Json& event : project.at("audioEvents"))
		events.push_back(event.at("id"));
	f.call("event.remove", {{"events", events}});
	f.call("pool.removeUnused");
	CHECK_THAT(f.fails("range.paste", {{"position", 0}}), ContainsSubstring("clip"));
}

TEST_CASE("range.delete and range.copy take the piece in the range of a clip at another sample rate", "[unit]")
{
	// A 44.1 kHz clip in a 48 kHz project: the piece that the cut at the range's end leaves inside it is 22056 frames
	// long, which ends a sample after the range.
	Fixture f;
	const int64_t track = f.track("audio", "linear");
	const Json media =
		f.call("media.add", {{"path", "slow.wav"}, {"sampleRate", 44100}, {"channels", 1}, {"length", 3 * 44100}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	f.call("audioEvent.add", {{"track", track}, {"clip", clip.at("id")}, {"position", 0}, {"length", 3 * 44100}});
	const int64_t end = g_second + 24006;
	const Json range = {{"start", g_second}, {"end", end}, {"tracks", {track}}};

	CHECK(f.call("range.copy", range).at("events") == 1);
	f.call("range.delete", range);
	const Json project = f.call("project.get");
	REQUIRE(project.at("audioEvents").size() == 2);
	for (const Json& event : project.at("audioEvents"))
		CHECK((event.at("position") == 0 || event.at("position") == end));
}

TEST_CASE("Range edits take an event that starts a sample before an edge as after it", "[unit]")
{
	// A 22.05 kHz clip in a 48 kHz project: one project sample is less than half a clip frame, so a cut at the
	// range's end doesn't split the event, and only its first sample lies in the range.
	Fixture f;
	const int64_t track = f.track("audio", "linear");
	const Json media =
		f.call("media.add", {{"path", "slower.wav"}, {"sampleRate", 22050}, {"channels", 1}, {"length", 3 * 22050}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const int64_t end = g_second + 24006;
	f.call("audioEvent.add", {{"track", track}, {"clip", clip.at("id")}, {"position", end - 1}, {"length", 2 * 22050}});
	const Json before = f.call("project.get").at("audioEvents");
	const Json range = {{"start", g_second}, {"end", end}, {"tracks", {track}}};

	CHECK(f.call("range.copy", range).at("events") == 0);
	f.call("range.delete", range);
	CHECK(f.call("project.get").at("audioEvents") == before);

	// It comes after the range: Delete Time moves it back by the range's length, and Insert Silence at the range's
	// end moves it on by the silence's.
	const auto position = [&f] { return f.call("project.get").at("audioEvents").at(0).at("position"); };
	f.call("range.delete", {{"start", g_second}, {"end", end}, {"tracks", {track}}, {"time", true}});
	CHECK(position() == g_second - 1);
	f.call("history.undo");
	CHECK(f.call("project.get").at("audioEvents") == before);
	f.call("range.insertSilence", {{"start", end}, {"end", end + g_second}, {"tracks", {track}}});
	CHECK(position() == end - 1 + g_second);

	// At the range's start the other way round: an event that starts a sample before it isn't cut there, but lies in
	// the range, and range.delete and range.copy take it whole.
	f.call("history.undo");
	const Json moved = f.call("project.get").at("audioEvents").at(0).at("id");
	f.call("audioEvent.set", {{"event", moved}, {"position", g_second - 1}, {"length", 22050 / 4}});
	CHECK(f.call("range.copy", range).at("events") == 1);
	f.call("range.delete", range);
	CHECK(f.call("project.get").at("audioEvents").empty());
}

TEST_CASE("A range's end past the largest project position means up to it", "[unit]")
{
	// after() doubles the edges: an end of INT64_MAX, "to the end", would overflow.
	RangeFixture f;
	f.call("range.delete", f.range({{"end", std::numeric_limits<int64_t>::max()}}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}});
	CHECK_THAT(
		f.fails("range.delete",
			f.range({{"start", gnubase::time::g_maxPosition + 1}, {"end", std::numeric_limits<int64_t>::max()}})),
		ContainsSubstring("start at or before"));
}

TEST_CASE("range.paste doesn't paste what was copied in another project", "[unit]")
{
	RangeFixture f;
	f.call("range.copy", f.range());
	// The new project's tracks and clips get the old ones' ids again.
	f.call("project.new");
	const int64_t audioTrack = f.track("audio", "linear");
	f.track("midi");
	f.audioEvent(audioTrack);
	CHECK_THAT(f.fails("range.paste", {{"position", 0}}), ContainsSubstring("nothing to paste"));
}

TEST_CASE("range.paste with origin pastes where the range was copied, onto the tracks it came from", "[unit]")
{
	// Paste at Origin (reference manual p. 270): as at the range's start, not at the project cursor.
	RangeFixture f;
	const auto points = [&f]
	{
		Points all;
		const Json lanes = f.call("automationLane.list");
		for (const Json& lane : lanes.at("lanes"))
			for (const Json& point : lane.at("points"))
				all.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>());
		return all;
	};
	f.call("range.cut", f.range());
	f.call("range.paste", {{"position", g_start}});
	const Points there = points();
	f.call("history.undo");
	f.call("transport.locate", {{"position", 5 * g_second}});
	CHECK(f.call("range.paste", {{"origin", true}}).at("events").size() == 2);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}, {g_start, 3 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_start, g_end}, {g_end, 4 * g_second}});
	CHECK(points() == there);
	CHECK_THAT(f.fails("range.paste", {{"origin", true}, {"position", 0}}), ContainsSubstring("not both"));
}

TEST_CASE("range.copy and range.cut with events copy those events whole, without automation, for range.paste", "[unit]")
{
	// Cut, Copy and Paste of selected events without a range (#1910).
	RangeFixture f;
	const int64_t otherTrack = f.track("audio", "linear");
	f.audioEvent(otherTrack); // not copied
	const Json copied = f.call("range.copy", {{"events", {f.event, f.midiPart}}});
	CHECK(copied.at("events") == 2);
	CHECK(copied.at("lanes") == 0);
	// Whole, what started first at the position, onto the tracks they came from; the automation stays as it was.
	CHECK(f.call("range.paste", {{"position", 5 * g_second}}).at("events").size() == 2);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}, {5 * g_second, 7 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}, {6 * g_second, 8 * g_second}});
	CHECK(f.spans(otherTrack).size() == 1);
	f.checkPoints(f.pan, {{0, -1.0}, {3 * g_second, 0.5}, {4 * g_second, 1.0}});
	f.call("history.undo");

	// Cut removes them in one undo step, and Paste at Origin puts them back.
	CHECK(f.call("range.cut", {{"events", {f.midiPart}}}).at("events") == 1);
	CHECK(f.spans(f.midiTrack).empty());
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	f.call("history.undo");
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}});
	f.call("history.redo");
	CHECK(f.spans(f.midiTrack).empty());
	f.call("range.paste", {{"origin", true}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}});

	// Locked events can't be cut, and events don't go with a range.
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	CHECK_THAT(f.fails("range.cut", {{"events", {f.event}}}), ContainsSubstring("locked"));
	CHECK_THAT(f.fails("range.copy", f.range({{"events", {f.event}}})), ContainsSubstring("not both"));
}

TEST_CASE("range.copy with events copies an audio part with its events, not an event inside one", "[unit]")
{
	// The audio event from 1 to 3 seconds in an audio part of its own.
	RangeFixture f;
	const int64_t part = f.call("event.toPart", {{"events", {f.event}}}).at("events").at(0).get<int64_t>();
	CHECK_THAT(f.fails("range.copy", {{"events", {f.event}}}), ContainsSubstring("copy the part"));
	CHECK(f.call("range.copy", {{"events", {part}}}).at("events") == 1);

	const Json pasted = f.call("range.paste", {{"position", 5 * g_second}}).at("events");
	REQUIRE(pasted.size() == 1);
	const Json info = f.call("event.get", {{"events", pasted}}).at("events").at(0);
	CHECK(info.at("start") == 5 * g_second);
	CHECK(info.at("end") == 7 * g_second);
	const Json project = f.call("project.get");
	CHECK(project.at("audioParts").size() == 2);
	size_t inPasted = 0;
	for (const Json& event : project.at("audioEvents"))
		if (event.at("part") == pasted[0])
			++inPasted;
	CHECK(inPasted == 1);
}

TEST_CASE("range.paste with relative keeps the distance the copy had from the project cursor", "[unit]")
{
	// Paste Relative to Cursor (reference manual p. 270): the event starts half a second after the cursor.
	RangeFixture f;
	f.call("transport.locate", {{"position", g_second / 2}});
	f.call("range.copy", {{"events", {f.event}}});
	f.call("transport.locate", {{"position", 5 * g_second}});
	CHECK(f.call("range.paste", {{"relative", true}}).at("events").size() == 1);
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}, {11 * g_second / 2, 15 * g_second / 2}});

	// One second before the cursor, which is half a second from the project start: refused.
	f.call("transport.locate", {{"position", 2 * g_second}});
	f.call("range.copy", {{"events", {f.event}}});
	f.call("transport.locate", {{"position", g_second / 2}});
	CHECK_THAT(f.fails("range.paste", {{"relative", true}}), ContainsSubstring("before the project start"));
	CHECK_THAT(f.fails("range.paste", {{"relative", true}, {"position", 0}}), ContainsSubstring("not both"));
	CHECK_THAT(f.fails("range.paste", {{"relative", true}, {"origin", true}}), ContainsSubstring("not both"));
}

TEST_CASE("range.paste with selectedTrack pastes onto it where it takes the copy, and with snap puts the first audio "
		  "event's snap point at the position",
	"[unit]")
{
	// Paste (reference manual p. 270, #1910): onto the selected track, and a copied track that the track it would land
	// on can't take, or that finds none, onto the track it came from.
	RangeFixture f;
	const int64_t other = f.track("audio", "linear"); // the bottom track
	f.call("range.copy", {{"events", {f.event}}});
	f.call("range.paste", {{"position", 5 * g_second}, {"selectedTrack", other}});
	CHECK(f.spans(other) == Spans{{5 * g_second, 7 * g_second}});
	f.call("history.undo");
	f.call("range.paste", {{"position", 5 * g_second}, {"selectedTrack", f.midiTrack}});
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}, {5 * g_second, 7 * g_second}});
	f.call("history.undo");

	// The audio event onto the bottom track, the MIDI part, with no track below it, back onto its own.
	f.call("range.copy", {{"events", {f.event, f.midiPart}}});
	f.call("range.paste", {{"position", 5 * g_second}, {"selectedTrack", other}});
	CHECK(f.spans(other) == Spans{{5 * g_second, 7 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}, {6 * g_second, 8 * g_second}});
	f.call("history.undo");
	CHECK_THAT(f.fails("range.paste", {{"selectedTrack", other}, {"track", other}}), ContainsSubstring("not both"));

	// Its snap point half a second into the event: the event starts half a second before the position.
	f.call("event.setSnapPoint", {{"events", {f.event}}, {"position", 3 * g_second / 2}});
	f.call("range.copy", {{"events", {f.event}}});
	f.call("range.paste", {{"position", 5 * g_second}, {"snap", true}});
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}, {9 * g_second / 2, 13 * g_second / 2}});
	f.call("history.undo");
	CHECK_THAT(f.fails("range.paste", {{"position", g_second / 4}, {"snap", true}}),
		ContainsSubstring("before the project start"));
	// With the copied event's clip gone, snap refuses as the paste would.
	const int64_t clip = f.call("project.get").at("audioEvents")[0].at("clip").get<int64_t>();
	f.call("event.remove", {{"events", {f.event}}});
	f.call("clip.remove", {{"clip", clip}});
	CHECK_THAT(
		f.fails("range.paste", {{"position", 5 * g_second}, {"snap", true}}), ContainsSubstring("clip of a copied"));
	f.call("history.undo");
	f.call("history.undo");
	// A range's copy pastes at its start.
	f.call("range.copy", f.range());
	f.call("range.paste", {{"position", 5 * g_second}, {"snap", true}});
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}, {5 * g_second, 11 * g_second / 2}});
	f.call("history.undo");
	// snap goes only with position or the cursor, whatever was copied.
	for (const Json& with : {Json{{"positionTicks", g_bar}}, Json{{"origin", true}}, Json{{"relative", true}}})
	{
		Json parameters = with;
		parameters["snap"] = true;
		CHECK_THAT(f.fails("range.paste", parameters), ContainsSubstring("give snap with position"));
	}
}

TEST_CASE(
	"range.cut leaves out the locked events, which stay, so that pasting the cut doesn't add them again", "[unit]")
{
	RangeFixture f;
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	CHECK(f.call("range.cut", f.range()).at("events") == 1); // the part's piece
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	f.call("range.paste", {{"position", g_start}});
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, 3 * g_second}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_start, g_end}, {g_end, 4 * g_second}});
	// A copy changes nothing, so it copies the locked event's piece too.
	CHECK(f.call("range.copy", f.range()).at("events") == 2);
}

TEST_CASE(
	"range.paste onto a lane without points keeps the parameter's static value before and after the paste", "[unit]")
{
	RangeFixture f;
	f.call("range.copy", f.range({{"tracks", {f.audioTrack}}}));
	const int64_t other = f.track("audio", "linear");
	const auto lane = f.call("automationLane.add", {{"track", other}, {"target", {{"type", "pan"}}}})
						  .at("lane")
						  .at("id")
						  .get<int64_t>();
	// Terminators start gaps, where the static value plays: up to the paste and after it.
	using Listed = std::vector<std::tuple<int64_t, double, bool>>;
	f.call("range.paste", {{"position", 4 * g_second}, {"track", other}});
	CHECK(f.points(lane) ==
		Listed{{0, 0.25, true}, {4 * g_second, 0.25, false}, {(9 * g_second) / 2, 0.5, false},
			{5 * g_second, 0.75, false}, {5 * g_second, 0.75, true}});
	// Pasted at the start, the gap before it isn't needed; with virgin territory, before and after are gaps anyway.
	f.call("history.undo");
	f.call("range.paste", {{"position", 0}, {"track", other}});
	CHECK(f.points(lane) ==
		Listed{{0, 0.25, false}, {g_second / 2, 0.5, false}, {g_second, 0.75, false}, {g_second, 0.75, true}});
	f.call("history.undo");
	f.call("automation.set", {{"virginTerritory", true}});
	f.call("range.paste", {{"position", 4 * g_second}, {"track", other}});
	CHECK(f.points(lane) ==
		Listed{{4 * g_second, 0.25, false}, {(9 * g_second) / 2, 0.5, false}, {5 * g_second, 0.75, false}});
}

TEST_CASE("range.cut in a failed history.transaction leaves the range clipboard as it was", "[unit]")
{
	RangeFixture f;
	f.call("range.copy", f.range({{"tracks", {f.audioTrack}}}));
	Json commands = Json::array();
	commands.push_back({{"command", "range.cut"}, {"parameters", f.range()}});
	commands.push_back({{"command", "range.delete"}, {"parameters", f.range({{"end", g_start}})}}); // empty: fails
	CHECK_THAT(
		f.fails("history.transaction", {{"description", "Cut"}, {"commands", commands}}), ContainsSubstring("empty"));
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, 4 * g_second}});
	// The clipboard still holds the copy: the audio event's piece alone.
	CHECK(f.call("range.paste", {{"position", 6 * g_second}}).at("events").size() == 1);
}

TEST_CASE("range.crop announces the removal of what it takes away, not of pieces it never announced", "[unit]")
{
	RangeFixture f;
	// The audio event in an audio part, with a second event in it after the range: both edges cut the part.
	const Json clip = f.audio(f.event).at("clip");
	const auto second =
		f.call("audioEvent.add",
			 {{"track", f.audioTrack}, {"clip", clip}, {"position", (11 * g_second) / 4}, {"length", g_second / 4}})
			.at("event")
			.at("id")
			.get<int64_t>();
	const auto part = f.call("event.toPart", {{"events", {f.event, second}}}).at("events").at(0).get<int64_t>();
	const auto removed = [&f](const Json& range)
	{
		while (f.client.poll())
			;
		f.call("range.crop", range);
		std::set<int64_t> ids;
		while (const auto message = f.client.poll())
			if (const auto* event = std::get_if<gnubase::engine::Event>(&*message); event != nullptr)
			{
				if (event->name == "audioEvent.removed")
					ids.insert(event->data.at("event").get<int64_t>());
				else if (event->name == "audioPart.removed" || event->name == "midiPart.removed")
					ids.insert(event->data.at("part").get<int64_t>());
			}
		return ids;
	};
	// The MIDI part is cut at both edges: the piece after the end is new, and goes unannounced.
	CHECK(removed(f.range({{"tracks", {f.midiTrack}}})) == std::set<int64_t>{f.midiPart});
	// So are the audio part's piece after the end and the piece of the event cut there, but the second event, which
	// moved into that piece whole, was there before.
	CHECK(removed(f.range({{"start", (3 * g_second) / 2}, {"end", g_start}, {"tracks", {f.audioTrack}}})) ==
		std::set<int64_t>{part, f.event, second});
}

TEST_CASE(
	"A range on a folder track reaches the tracks inside it, and range.paste onto a track skips hidden ones", "[unit]")
{
	RangeFixture f;
	// Pasted from the second audio track down: onto the MIDI track after the hidden one.
	const int64_t audio2 = f.track("audio", "linear");
	const int64_t hidden = f.track("midi");
	const int64_t midi2 = f.track("midi");
	f.call("trackVisibility.set", {{"hidden", Json::array({hidden})}});
	f.call("range.copy", f.range());
	f.call("range.paste", {{"position", 0}, {"track", audio2}});
	CHECK(f.spans(audio2) == Spans{{0, g_second / 2}});
	CHECK(f.spans(hidden).empty());
	CHECK(f.spans(midi2) == Spans{{0, g_second}});

	// The range's two tracks in a folder: a range on the folder alone, as its folded lane shows their events, edits
	// them.
	const int64_t folder = f.track("folder");
	f.call("track.move", {{"track", f.audioTrack}, {"parent", folder}, {"index", 0}});
	f.call("track.move", {{"track", f.midiTrack}, {"parent", folder}, {"index", 1}});
	CHECK(f.call("range.copy", f.range({{"tracks", {folder}}})).at("events") == 2);
	f.call("range.delete", f.range({{"tracks", {folder}}}));
	CHECK(f.spans(f.audioTrack) == Spans{{g_second, g_start}});
	CHECK(f.spans(f.midiTrack) == Spans{{2 * g_second, g_start}, {g_end, 4 * g_second}});
}

TEST_CASE("range.paste and automation.paste refuse what was copied at another sample rate", "[unit]")
{
	// project.set rescales the project's linear positions to a new rate, but not the clipboards' samples.
	RangeFixture f;
	f.call("range.copy", f.range());
	f.call("automation.copy", {{"start", g_start}, {"end", g_end}});
	f.call("project.set", {{"sampleRate", 96000}});
	CHECK_THAT(f.fails("range.paste", {{"position", 0}}), ContainsSubstring("sample rate"));
	CHECK_THAT(f.fails("automation.paste", {{"start", 0}, {"end", g_second}}), ContainsSubstring("sample rate"));
	// Back at the rate they were copied at, they paste again.
	f.call("history.undo");
	CHECK(f.call("range.paste", {{"position", 0}}).at("events").size() == 2);
	CHECK(f.call("automation.paste", {{"start", 0}, {"end", g_second}}).at("lanes").size() == 2);
}

namespace
{
	// At these tempos bars lie between samples, and some almost halfway: a range from where a part on a bar starts in
	// samples starts up to half a sample before or after it in ticks. Moved by the gap between the range's start and
	// the position in ticks, which are rounded apart, the part could land a sample off position; cut at the range's
	// edges in ticks, it would leave a piece shorter than a sample behind with its first note (#1261). Moved by a
	// shift of their own, the tracks would land a sample apart.
	void moveAndPasteFromStart(double bpm)
	{
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", bpm}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const int64_t otherMidi = f.track("midi");
		const int64_t audio = f.track("audio");
		const int64_t partAudio = f.track("audio");
		const Json media =
			f.call(
				 "media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 10 * g_second}})
				.at("media");
		const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
		// A one-bar part at a position with a note on its downbeat.
		const auto add = [&f](int64_t track, int64_t position)
		{
			const auto id = f.call("midiPart.add", {{"track", track}, {"position", position}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<int64_t>();
			f.call("note.add",
				{{"part", id},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
			return id;
		};
		// A one-second audio event at a position.
		const auto addAudio = [&f, &clip](int64_t track, int64_t position)
		{
			return f
				.call("audioEvent.add",
					{{"track", track}, {"clip", clip}, {"position", position}, {"offset", 0}, {"length", g_second}})
				.at("event")
				.at("id")
				.get<int64_t>();
		};
		// Where an event or part is, as event.get tells it.
		const auto info = [&f](const Json& id) { return f.call("event.get", {{"events", {id}}}).at("events").at(0); };
		const auto start = [&info](const Json& id) { return info(id).at("start").get<int64_t>(); };
		// A modulation lane on the first MIDI track with a point on the first part's downbeat, ramping down to the
		// next beat.
		int64_t lane = 0;
		// What landed: the audio event and the audio part with its event at position, the first part too, whole with
		// its note and the point on its downbeat, the second a bar after it in ticks and the other MIDI track's part
		// on the same tick as the second; and no piece left behind.
		const auto check = [&](const Json& events, int64_t at, size_t midiParts, size_t audioParts, bool whole)
		{
			REQUIRE(events.size() == 5);
			std::vector<Json> landed;
			std::vector<Json> other;
			for (const Json& id : events)
			{
				const Json event = info(id);
				if (event.at("kind") == "audio")
				{
					CHECK(start(id) == at);
				}
				else if (event.at("kind") == "audioPart")
				{
					CHECK(start(id) == at);
					std::vector<int64_t> starts;
					const Json project = f.call("project.get");
					for (const Json& inPart : project.at("audioEvents"))
						if (inPart.at("part") == id)
							starts.push_back(start(inPart.at("id")));
					CHECK(starts == std::vector<int64_t>{at});
				}
				else
				{
					(event.at("track") == midi ? landed : other).push_back(f.midi(id));
				}
			}
			REQUIRE(landed.size() == 2);
			REQUIRE(other.size() == 1);
			std::sort(landed.begin(), landed.end(),
				[](const Json& a, const Json& b) { return a.at("position") < b.at("position"); });
			CHECK(start(landed[0].at("id")) == at);
			if (whole)
			{
				CHECK(landed[0].at("notes").size() == 1);
				CHECK(landed[1].at("position").get<int64_t>() - landed[0].at("position").get<int64_t>() == g_bar);
				// The automation moves as the parts do: the point on the first part's downbeat is still on it, also
				// where the range's start in ticks lies after the downbeat in its sample.
				const auto downbeat = landed[0].at("position").get<int64_t>();
				CHECK(f.hasPoint(lane, downbeat, 1.0));
				CHECK(f.hasPoint(lane, downbeat + g_quarter, 0.0));
			}
			CHECK(other[0].at("position") == landed[1].at("position"));
			CHECK(f.count("midiParts") == midiParts);
			CHECK(f.count("audioParts") == audioParts);
		};
		for (int64_t bar = 1; bar < 40; ++bar)
		{
			INFO(bpm << " BPM, bar " << bar);
			// Two parts on bar and the next one, on the other MIDI track a part on the next bar only, on the audio
			// track an event on bar and on the other one an audio part on bar.
			const int64_t first = add(midi, bar * g_bar);
			const int64_t second = add(midi, (bar + 1) * g_bar);
			const int64_t next = add(otherMidi, (bar + 1) * g_bar);
			const int64_t event = addAudio(audio, bar * g_bar);
			const int64_t part = f.call("event.toPart", {{"events", {addAudio(partAudio, bar * g_bar)}}})
									 .at("events")
									 .at(0)
									 .get<int64_t>();
			REQUIRE(start(part) == start(first));
			lane = f.call("automationLane.add", {{"track", midi}, {"target", {{"type", "controller"}, {"number", 1}}}})
					   .at("lane")
					   .at("id")
					   .get<int64_t>();
			f.call("automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", 0}, {"value", 0.0}}, {{"position", bar * g_bar}, {"value", 1.0}},
							{{"position", (bar * g_bar) + g_quarter}, {"value", 0.0}}}}});
			// The start of a bar further on, and off the bars.
			const int64_t target = add(midi, ((bar + 50 + ((bar * 7) % 13)) * g_bar) + (bar * 12345));
			const int64_t at = start(target);
			f.call("event.remove", {{"events", {target}}});
			const Json range = {{"start", start(first)}, {"end", info(second).at("end")},
				{"tracks", {midi, otherMidi, audio, partAudio}}};
			Json move = range;
			move["position"] = at;

			check(f.call("range.move", move).at("events"), at, 3, 1, true);
			f.call("history.undo");
			Json copy = move;
			copy["copy"] = true;
			check(f.call("range.move", copy).at("events"), at, 6, 2, true);
			f.call("history.undo");
			f.call("range.copy", range);
			check(f.call("range.paste", {{"position", at}}).at("events"), at, 6, 2, true);
			f.call("history.undo");
			// A range that starts inside the first part and the audio cuts them there: their pieces land at position
			// too.
			Json cut = move;
			cut["start"] = start(first) + 777;
			check(f.call("range.move", cut).at("events"), at, 4, 2, false);
			f.call("history.undo");
			f.call("event.remove", {{"events", {first, second, next, event, part}}});
			f.call("automationLane.remove", {{"lane", lane}});
			REQUIRE(f.count("audioEvents") == 0);
		}
	}
}

// One test per tempo, as each runs a range's commands for 39 bars: together they took a sanitizer build over
// three minutes.
TEST_CASE(
	"range.move and range.paste put what starts at the range's start exactly at position on musical tracks at 97.3 "
	"BPM, and what follows it the same number of ticks after it on every track",
	"[unit]")
{
	moveAndPasteFromStart(97.3);
}

TEST_CASE(
	"range.move and range.paste put what starts at the range's start exactly at position on musical tracks at 133.7 "
	"BPM, and what follows it the same number of ticks after it on every track",
	"[unit]")
{
	moveAndPasteFromStart(133.7);
}

TEST_CASE("range.move and range.paste land the first in ticks of what starts in the range's start sample at position, "
		  "and the others the same number of ticks after it",
	"[unit]")
{
	// Two parts on two MIDI tracks start in one sample, on its first and its last tick, and a part on a third track is
	// cut there, its piece starting on the tick nearest to the sample: the first of the three in ticks lands at
	// position, and the others keep their distances from it in ticks (#1331). The modulation points on the first and
	// the last tick of the sample move with them: by the gap between the range's start and position the first would
	// land a sample before position at some bars, and by the shift that lands the last one there, too.
	for (const double bpm : {97.3, 133.7})
	{
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", bpm}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const int64_t near = f.track("midi");
		const int64_t across = f.track("midi");
		const auto add = [&f](int64_t track, int64_t position, int64_t length)
		{
			return f.call("midiPart.add", {{"track", track}, {"position", position}, {"length", length}})
				.at("part")
				.at("id")
				.get<int64_t>();
		};
		const auto start = [&f](const Json& id)
		{ return f.call("event.get", {{"events", {id}}}).at("events").at(0).at("start").get<int64_t>(); };
		for (int64_t bar = 1; bar < 40; ++bar)
		{
			INFO(bpm << " BPM, bar " << bar);
			const int64_t lowest = f.sampleEdge(midi, bar * g_bar, -1);
			const int64_t highest = f.sampleEdge(midi, bar * g_bar, 1);
			REQUIRE(highest > lowest);
			const int64_t first = add(midi, lowest, g_bar);
			const int64_t second = add(near, highest, g_bar);
			REQUIRE(start(second) == start(first));
			const auto lane =
				f.call("automationLane.add", {{"track", midi}, {"target", {{"type", "controller"}, {"number", 1}}}})
					.at("lane")
					.at("id")
					.get<int64_t>();
			f.call("automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", 0}, {"value", 0.0}}, {{"position", lowest}, {"value", 1.0}},
							{{"position", highest}, {"value", 0.5}},
							{{"position", lowest + g_quarter}, {"value", 0.0}}}}});
			// A part from the bar before, cut at the range's start: the tick it is cut at is that of its piece after
			// range.split there.
			const int64_t before = add(across, (bar - 1) * g_bar, 2 * g_bar);
			f.call("range.split", {{"start", start(first)}, {"end", start(first)}, {"tracks", {across}}});
			int64_t cut = 0;
			const Json split = f.call("project.get").at("midiParts");
			for (const Json& part : split)
				if (part.at("track") == across && part.at("id") != before)
					cut = part.at("position").get<int64_t>();
			REQUIRE(cut != 0);
			f.call("history.undo");
			const std::map<int64_t, int64_t> ticks = {{midi, lowest}, {near, highest}, {across, cut}};
			// A position further on, off the bars.
			const int64_t target = add(midi, ((bar + 50 + ((bar * 7) % 13)) * g_bar) + (bar * 12345), g_bar);
			const int64_t at = start(target);
			f.call("event.remove", {{"events", {target}}});
			// What landed: the first in ticks at position, the others as many ticks after it as before, and the points
			// with them.
			const auto check = [&](const Json& events)
			{
				std::map<int64_t, int64_t> landed;
				Json earliest;
				int64_t earliestTicks = 0;
				for (const Json& id : events)
				{
					const Json part = f.midi(id);
					const auto position = part.at("position").get<int64_t>();
					landed[part.at("track").get<int64_t>()] = position;
					if (earliest.is_null() || position < earliestTicks)
					{
						earliest = id;
						earliestTicks = position;
					}
				}
				REQUIRE(landed.size() == 3);
				CHECK(start(earliest) == at);
				for (const auto& [track, position] : landed)
					CHECK(position - landed.at(midi) == ticks.at(track) - lowest);
				CHECK(f.hasPoint(lane, landed.at(midi), 1.0));
				CHECK(f.hasPoint(lane, landed.at(midi) + highest - lowest, 0.5));
				CHECK(f.hasPoint(lane, landed.at(midi) + g_quarter, 0.0));
			};
			const Json range = {
				{"start", start(first)}, {"end", start(first) + 40000}, {"tracks", {midi, near, across}}};
			// The points in the start sample, before the range's start tick or not, are in the range: moving, cutting
			// and deleting it takes them out of the lane where they were (#1646). Of the lane's own points only the
			// one at 0, before the range, stays; a cut that kept the old start edge would leave the one on the
			// sample's first tick.
			const std::set<int64_t> own = f.pointIds(lane);
			const auto taken = [&f, &own, lane]
			{
				size_t staying = 0;
				for (const int64_t id : f.pointIds(lane))
					staying += own.count(id);
				return staying == 1;
			};
			Json move = range;
			move["position"] = at;
			check(f.call("range.move", move).at("events"));
			CHECK(taken());
			f.call("history.undo");
			for (const char* command : {"range.cut", "range.delete"})
			{
				INFO(command);
				f.call(command, range);
				CHECK(taken());
				f.call("history.undo");
			}
			Json copy = move;
			copy["copy"] = true;
			check(f.call("range.move", copy).at("events"));
			f.call("history.undo");
			f.call("range.copy", range);
			check(f.call("range.paste", {{"position", at}}).at("events"));
			f.call("history.undo");
			f.call("event.remove", {{"events", {first, second, before}}});
			f.call("automationLane.remove", {{"lane", lane}});
			REQUIRE(f.count("midiParts") == 0);
		}
	}
}

TEST_CASE("range.paste where the range was copied and range.move to the range's own start leave what lies on a bar's "
		  "tick on it",
	"[unit]")
{
	// The range starts in the sample of a part on a bar, up to half a sample from the bar's tick. Its gap to where it
	// lands is 0 and already puts the part on that sample, so the part keeps its tick, and the next one a bar later
	// keeps its own (#1331): landing the part on the tick nearest to the sample would move both.
	for (const double bpm : {97.3, 133.7})
	{
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", bpm}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const auto add = [&f, midi](int64_t position)
		{
			return f.call("midiPart.add", {{"track", midi}, {"position", position}, {"length", g_bar}})
				.at("part")
				.at("id")
				.get<int64_t>();
		};
		const auto info = [&f](const Json& id) { return f.call("event.get", {{"events", {id}}}).at("events").at(0); };
		// The positions in ticks of the parts, sorted.
		const auto positions = [&f](const Json& events)
		{
			std::vector<int64_t> list;
			for (const Json& id : events)
				list.push_back(f.midi(id).at("position").get<int64_t>());
			std::sort(list.begin(), list.end());
			return list;
		};
		for (int64_t bar = 1; bar < 40; ++bar)
		{
			INFO(bpm << " BPM, bar " << bar);
			const int64_t first = add(bar * g_bar);
			const int64_t second = add((bar + 1) * g_bar);
			const std::vector<int64_t> bars = {bar * g_bar, (bar + 1) * g_bar};
			const Json from = info(first).at("start");
			const Json range = {{"start", from}, {"end", info(second).at("end")}, {"tracks", {midi}}};
			f.call("range.cut", range);
			CHECK(positions(f.call("range.paste", {{"position", from}}).at("events")) == bars);
			f.call("history.undo");
			f.call("history.undo");
			Json move = range;
			move["position"] = from;
			// Nothing changes, so it leaves no undo step.
			CHECK(positions(f.call("range.move", move).at("events")) == bars);
			f.call("event.remove", {{"events", {first, second}}});
		}
	}
}

TEST_CASE("range.delete, range.insertSilence and range.crop don't cut a part in the sample it starts in, and the "
		  "point on its downbeat stays with it",
	"[unit]")
{
	// An edge in the sample a part on a musical track starts in, up to half a sample from its tick, leaves the part
	// whole with the note on its downbeat (#1331): cut there in ticks, it would lose a piece shorter than a sample
	// with that note.
	for (const double bpm : {97.3, 133.7})
	{
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", bpm}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const auto add = [&f, midi](int64_t position)
		{
			const auto id = f.call("midiPart.add", {{"track", midi}, {"position", position}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<int64_t>();
			f.call("note.add",
				{{"part", id},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
			return id;
		};
		const auto info = [&f](const Json& id) { return f.call("event.get", {{"events", {id}}}).at("events").at(0); };
		for (int64_t bar = 1; bar < 40; ++bar)
		{
			INFO(bpm << " BPM, bar " << bar);
			const int64_t before = add(bar * g_bar);
			const int64_t next = add((bar + 1) * g_bar);
			const Json whole = f.midi(next);
			// A modulation lane with a point on the next part's downbeat, ramping down to its next beat.
			const auto lane =
				f.call("automationLane.add", {{"track", midi}, {"target", {{"type", "controller"}, {"number", 1}}}})
					.at("lane")
					.at("id")
					.get<int64_t>();
			f.call("automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", 0}, {"value", 0.0}}, {{"position", (bar + 1) * g_bar}, {"value", 1.0}},
							{{"position", ((bar + 1) * g_bar) + g_quarter}, {"value", 0.0}}}}});
			// Whether the point is still on the next part's downbeat, and the next one on its next beat.
			const auto onDownbeat = [&f, lane, next]
			{
				const auto downbeat = f.midi(next).at("position").get<int64_t>();
				return f.hasPoint(lane, downbeat, 1.0) && f.hasPoint(lane, downbeat + g_quarter, 0.0);
			};
			// Deleting up to the sample the next part starts in deletes the part before it and leaves the next one
			// whole, with its note, and no piece of it; the point on its downbeat stays, also when Delete Time moves
			// it back.
			const Json range = {
				{"start", info(before).at("start")}, {"end", info(next).at("start")}, {"tracks", {midi}}};
			f.call("range.delete", range);
			CHECK(f.count("midiParts") == 1);
			CHECK(f.midi(next) == whole);
			CHECK(onDownbeat());
			f.call("history.undo");
			Json time = range;
			time["time"] = true;
			f.call("range.delete", time);
			CHECK(f.count("midiParts") == 1);
			CHECK(f.midi(next).at("notes") == whole.at("notes"));
			CHECK(onDownbeat());
			f.call("history.undo");
			// Inserting silence from the sample the next part starts in moves it later, with the point on its
			// downbeat.
			f.call("range.insertSilence",
				{{"start", info(next).at("start")}, {"end", info(next).at("start").get<int64_t>() + 10000},
					{"tracks", {midi}}});
			CHECK(f.midi(next).at("position") != whole.at("position"));
			CHECK(f.midi(next).at("notes") == whole.at("notes"));
			CHECK(onDownbeat());
			f.call("history.undo");
			// Cropping to the next part's own samples leaves it as it is.
			f.call(
				"range.crop", {{"start", info(next).at("start")}, {"end", info(next).at("end")}, {"tracks", {midi}}});
			CHECK(f.count("midiParts") == 2);
			CHECK(f.midi(next) == whole);
			f.call("history.undo");
			f.call("event.remove", {{"events", {before, next}}});
			f.call("automationLane.remove", {{"lane", lane}});
		}
	}
}

TEST_CASE("range.delete from the sample a terminator lies in, before the tick nearest to it, leaves the gap after it",
	"[unit]")
{
	// A point in a range's edge sample is in the range where it shows (#1331), but not a terminator: with the edge on
	// it, the cut would fill the gap that starts there with the value the curve arrives with.
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
	const int64_t midi = f.track("midi");
	for (int64_t bar = 1; bar < 10; ++bar)
	{
		INFO("bar " << bar);
		const int64_t lowest = f.sampleEdge(midi, bar * g_bar, -1);
		const auto lane =
			f.call("automationLane.add", {{"track", midi}, {"target", {{"type", "controller"}, {"number", 1}}}})
				.at("lane")
				.at("id")
				.get<int64_t>();
		f.call("automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", 0.5}}, {{"position", lowest}, {"value", 0.25}, {"terminator", true}},
						{{"position", (bar + 1) * g_bar}, {"value", 1.0}}}}});
		const Json before = f.call("automationLane.list", {{"track", midi}});
		const Json probe =
			f.call("midiPart.add", {{"track", midi}, {"position", lowest}, {"length", g_quarter}}).at("part").at("id");
		const auto from = f.call("event.get", {{"events", {probe}}}).at("events").at(0).at("start").get<int64_t>();
		f.call("event.remove", {{"events", {probe}}});
		f.call("range.delete", {{"start", from}, {"end", from + 1000}, {"tracks", {midi}}});
		CHECK(f.call("automationLane.list", {{"track", midi}}) == before);
		f.call("automationLane.remove", {{"lane", lane}});
	}
}

TEST_CASE("range.move, its copy and range.paste to position 0 land the first in ticks of what starts in the range's "
		  "start sample on tick 0",
	"[unit]")
{
	// A part on a bar can lie before the tick nearest to its sample. The gap from the range's start tick to position 0
	// would put it before tick 0, in the sample 0 it rounds to, and the edit would be refused (#1331). The part lands
	// on tick 0, also with automation that starts before it in the start sample, a modulation point there or the
	// point at the range's start tick that a lane without one gets (#1646): that lands on tick 0 too, and the part's
	// downbeat point after it, so that the curve goes on from tick 0 as the downbeat point shapes it.
	for (const double bpm : {97.3, 133.7})
	{
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", bpm}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const int64_t probe = f.track("midi");
		for (int64_t bar = 1; bar < 40; ++bar)
		{
			INFO(bpm << " BPM, bar " << bar);
			const int64_t downbeat = bar * g_bar;
			const int64_t part = f.call("midiPart.add", {{"track", midi}, {"position", downbeat}, {"length", g_bar}})
									 .at("part")
									 .at("id")
									 .get<int64_t>();
			const int64_t from = f.sampleOf(probe, downbeat);
			const Json range = {{"start", from}, {"end", from + 40000}, {"tracks", {midi}}};
			Json move = range;
			move["position"] = 0;
			Json copy = move;
			copy["copy"] = true;
			// Moves, copies and pastes the range to position 0 and checks that the part lands on tick 0, and with a
			// lane the point with a value on tick 0, the last there with last, and none before it.
			const auto check = [&](int64_t lane, double value, std::optional<double> last = std::nullopt)
			{
				const auto landed = [&](const Json& events)
				{
					REQUIRE(events.size() == 1);
					CHECK(f.midi(events.at(0)).at("position") == 0);
					if (lane != 0)
					{
						CHECK(f.hasPoint(lane, 0, value));
						double atZero = -1.0;
						for (const auto& point : f.points(lane))
						{
							CHECK(std::get<0>(point) >= 0);
							if (std::get<0>(point) == 0)
								atZero = std::get<1>(point);
						}
						if (last)
							CHECK(atZero == *last);
					}
				};
				landed(f.call("range.move", move).at("events"));
				f.call("history.undo");
				landed(f.call("range.move", copy).at("events"));
				f.call("history.undo");
				f.call("range.copy", range);
				landed(f.call("range.paste", {{"position", 0}}).at("events"));
				f.call("history.undo");
			};
			check(0, 0.0);
			const int64_t lowest = f.sampleEdge(probe, downbeat, -1);
			if (lowest < downbeat)
			{
				const auto lane =
					f.call("automationLane.add", {{"track", midi}, {"target", {{"type", "controller"}, {"number", 1}}}})
						.at("lane")
						.at("id")
						.get<int64_t>();
				f.call("automationPoint.add",
					{{"lane", lane},
						{"points",
							{{{"position", lowest}, {"value", 1.0}}, {{"position", downbeat}, {"value", 0.75}},
								{{"position", downbeat + g_quarter}, {"value", 0.0}}}}});
				check(lane, 1.0, 0.75);
				f.call("automationLane.remove", {{"lane", lane}});
			}
			// A lane without a point in the start sample: the copy starts with a point at the range's start tick, which
			// can lie before the part's. That point lands on tick 0 then, with the part.
			const int64_t edge = f.tickAt(probe, from);
			if (edge < downbeat)
			{
				const auto lane =
					f.call("automationLane.add", {{"track", midi}, {"target", {{"type", "controller"}, {"number", 1}}}})
						.at("lane")
						.at("id")
						.get<int64_t>();
				f.call("automationPoint.add",
					{{"lane", lane}, {"points", {{{"position", downbeat + g_quarter}, {"value", 0.5}}}}});
				check(lane, 0.5);
				f.call("automationLane.remove", {{"lane", lane}});
			}
			f.call("event.remove", {{"events", {part}}});
		}
	}
}

TEST_CASE("range.paste to position 0 lands nothing before tick 0 after the tempo changed since the copy", "[unit]")
{
	// The clipboard keeps the range's start tick and its parts' ticks. At another tempo a part that lay in the start
	// sample before the start tick can lie in the sample before it, and the gap from the start tick to position 0
	// would put it before tick 0 and the paste would be refused (#1646): it lands on tick 0.
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
	const int64_t midi = f.track("midi");
	const int64_t probe = f.track("midi");
	int hits = 0;
	for (int64_t bar = 1; bar < 40; ++bar)
	{
		INFO("bar " << bar);
		const int64_t downbeat = bar * g_bar;
		const int64_t from = f.sampleOf(probe, downbeat);
		if (f.tickAt(probe, from) <= downbeat)
			continue;
		++hits;
		const int64_t part = f.call("midiPart.add", {{"track", midi}, {"position", downbeat}, {"length", g_bar}})
								 .at("part")
								 .at("id")
								 .get<int64_t>();
		f.call("range.copy", {{"start", from}, {"end", from + 40000}, {"tracks", {midi}}});
		f.call("tempo.add", {{"position", 0}, {"bpm", 60.0}, {"ramp", false}});
		const Json events = f.call("range.paste", {{"position", 0}}).at("events");
		REQUIRE(events.size() == 1);
		CHECK(f.midi(events.at(0)).at("position") == 0);
		f.call("history.undo");
		f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
		f.call("event.remove", {{"events", {part}}});
	}
	CHECK(hits > 0);
}

TEST_CASE("range.move and range.paste from a musical track onto a linear one at position 0 land the automation on "
		  "sample 0",
	"[unit]")
{
	// The musical lane's points move in ticks, where what would land before tick 0 lands on it, and only then become
	// samples on the linear lane (#1785): the point in the start sample before the part's tick and the one at the
	// range's start tick that a lane without one gets land on sample 0 with the part, the downbeat's point last.
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
	const int64_t midi = f.track("midi");
	const int64_t linear = f.track("midi", "linear");
	const int64_t probe = f.track("midi");
	const Json cc1 = {{"type", "controller"}, {"number", 1}};
	const auto lane = [&f, &cc1](int64_t track)
	{ return f.call("automationLane.add", {{"track", track}, {"target", cc1}}).at("lane").at("id").get<int64_t>(); };
	const int64_t onto = lane(linear);
	int hits = 0;
	for (int64_t bar = 1; bar < 40; ++bar)
	{
		INFO("bar " << bar);
		const int64_t downbeat = bar * g_bar;
		const int64_t from = f.sampleOf(probe, downbeat);
		const int64_t lowest = f.sampleEdge(probe, downbeat, -1);
		const int64_t edge = f.tickAt(probe, from);
		if (lowest == downbeat && edge >= downbeat)
			continue;
		++hits;
		const int64_t part = f.call("midiPart.add", {{"track", midi}, {"position", downbeat}, {"length", g_bar}})
								 .at("part")
								 .at("id")
								 .get<int64_t>();
		const Json range = {{"start", from}, {"end", from + 40000}, {"tracks", {midi}}};
		const int64_t quarter = f.sampleOf(probe, g_quarter);
		// Moves and pastes the range onto the linear track at position 0: the part on sample 0, the lane's points
		// none before it, the last on sample 0 with last and the quarter's on its sample.
		const auto check = [&](double last)
		{
			const auto landed = [&](const Json& events)
			{
				REQUIRE(events.size() == 1);
				CHECK(f.midi(events.at(0)).at("track") == linear);
				CHECK(f.midi(events.at(0)).at("position") == 0);
				double atZero = -1.0;
				for (const auto& point : f.points(onto))
				{
					CHECK(std::get<0>(point) >= 0);
					if (std::get<0>(point) == 0)
						atZero = std::get<1>(point);
				}
				CHECK(atZero == last);
				CHECK(f.hasPoint(onto, quarter, 0.0));
			};
			Json move = range;
			move["position"] = 0;
			move["track"] = linear;
			landed(f.call("range.move", move).at("events"));
			f.call("history.undo");
			f.call("range.copy", range);
			landed(f.call("range.paste", {{"position", 0}, {"track", linear}}).at("events"));
			f.call("history.undo");
		};
		const int64_t source = lane(midi);
		if (lowest < downbeat)
		{
			f.call("automationPoint.add",
				{{"lane", source},
					{"points",
						{{{"position", lowest}, {"value", 1.0}}, {{"position", downbeat}, {"value", 0.75}},
							{{"position", downbeat + g_quarter}, {"value", 0.0}}}}});
			check(0.75);
		}
		else
		{
			// No point in the start sample: the copy starts at the range's start tick, before the part's.
			f.call("automationPoint.add",
				{{"lane", source},
					{"points",
						{{{"position", downbeat}, {"value", 0.5}},
							{{"position", downbeat + g_quarter}, {"value", 0.0}}}}});
			check(0.5);
		}
		f.call("automationLane.remove", {{"lane", source}});
		f.call("event.remove", {{"events", {part}}});
	}
	CHECK(hits > 0);
}

TEST_CASE(
	"range.move and range.paste at positionTicks land what starts in the range's start sample on that tick", "[unit]")
{
	// A position in samples lands on the tick nearest to it, or keeps the gap in ticks where that already lands in its
	// sample, so a part on a bar moved or pasted by a range from its start sample to the sample of another bar can land
	// up to half a sample off that bar's tick. At positionTicks, as a drag snapped to the bar sends it, the part lands
	// on the bar's own tick, and what lies on a linear track lands in that tick's sample (#1785).
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
	const int64_t midi = f.track("midi");
	const int64_t linear = f.track("midi", "linear");
	const int64_t probe = f.track("midi");
	int off = 0;
	for (int64_t bar = 1; bar < 40; ++bar)
	{
		INFO("bar " << bar);
		const int64_t downbeat = bar * g_bar;
		const int64_t target = downbeat + (3 * g_bar);
		const int64_t from = f.sampleOf(probe, downbeat);
		const int64_t at = f.sampleOf(probe, target);
		const int64_t part = f.call("midiPart.add", {{"track", midi}, {"position", downbeat}, {"length", g_bar}})
								 .at("part")
								 .at("id")
								 .get<int64_t>();
		const int64_t other = f.call("midiPart.add", {{"track", linear}, {"position", from}, {"length", 1000}})
								  .at("part")
								  .at("id")
								  .get<int64_t>();
		const Json range = {{"start", from}, {"end", from + 40000}, {"tracks", {midi, linear}}};
		// What lands where: the musical part's tick and the linear part's sample.
		const auto landed = [&](const Json& events)
		{
			REQUIRE(events.size() == 2);
			std::pair<int64_t, int64_t> where{-1, -1};
			for (const Json& id : events)
			{
				const Json landedPart = f.midi(id);
				if (landedPart.at("track") == midi)
					where.first = landedPart.at("position").get<int64_t>();
				else
					where.second = landedPart.at("position").get<int64_t>();
			}
			return where;
		};
		Json move = range;
		move["positionTicks"] = target;
		const std::pair<int64_t, int64_t> expected{target, at};
		Json copy = move;
		copy["copy"] = true;
		CHECK(landed(f.call("range.move", move).at("events")) == expected);
		f.call("history.undo");
		CHECK(landed(f.call("range.move", copy).at("events")) == expected);
		f.call("history.undo");
		f.call("range.copy", range);
		CHECK(landed(f.call("range.paste", {{"positionTicks", target}}).at("events")) == expected);
		f.call("history.undo");
		// In samples the part can land off the bar's tick.
		Json inSamples = range;
		inSamples["position"] = at;
		off += landed(f.call("range.move", inSamples).at("events")).first != target ? 1 : 0;
		f.call("history.undo");
		f.call("event.remove", {{"events", {part, other}}});
	}
	CHECK(off > 0);

	// At tick 0 the part lands on tick 0; without a position the move is refused, with both too, and so is a tick
	// before the project start or past the longest project.
	const int64_t part = f.call("midiPart.add", {{"track", midi}, {"position", g_bar}, {"length", g_bar}})
							 .at("part")
							 .at("id")
							 .get<int64_t>();
	const Json range = {{"start", f.sampleOf(probe, g_bar)}, {"end", f.sampleOf(probe, 2 * g_bar)}, {"tracks", {midi}}};
	Json move = range;
	move["positionTicks"] = 0;
	f.call("range.move", move);
	CHECK(f.midi(part).at("position") == 0);
	f.call("history.undo");
	// With nothing in the range's start sample, what lies on musical tracks moves by the ticks from the range's start
	// tick to positionTicks.
	const int64_t before = f.sampleOf(probe, g_bar) - 20000;
	Json earlier = {{"start", before}, {"end", before + 40000}, {"tracks", {midi}}, {"positionTicks", 3 * g_bar}};
	const int64_t startTick = f.tickAt(probe, before); // before the move: it adds and undoes steps of its own
	f.call("range.move", earlier);
	CHECK(f.midi(part).at("position") == g_bar + (3 * g_bar) - startTick);
	f.call("history.undo");
	CHECK_THAT(f.fails("range.move", range), ContainsSubstring("position"));
	move["position"] = 0;
	CHECK_THAT(f.fails("range.move", move), ContainsSubstring("not both"));
	move.erase("position");
	move["positionTicks"] = -1;
	CHECK_THAT(f.fails("range.move", move), ContainsSubstring("before the project start"));
	move["positionTicks"] = std::numeric_limits<int64_t>::max();
	CHECK_THAT(f.fails("range.move", move), ContainsSubstring("longest project"));
	f.call("range.copy", range);
	CHECK_THAT(f.fails("range.paste", {{"position", 0}, {"positionTicks", 0}}), ContainsSubstring("not both"));
	CHECK(f.midi(part).at("position") == g_bar);
}

TEST_CASE("range.move to position 0 and Delete Time from sample 0 land the event in an audio part that starts in the "
		  "edge's sample before its tick on tick 0",
	"[unit]")
{
	// An audio part across an edge is cut at the edge's tick, and an event in it that starts in the edge's sample, on
	// a bar before that tick, stays whole in the piece after it, starting before the piece. Moved by what puts the
	// piece on tick 0 it would land before tick 0, and the edit would be refused (#1646): the event lands on tick 0,
	// the piece as many ticks after it as before.
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
	const int64_t audio = f.track("audio");
	const int64_t probe = f.track("midi");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 10 * g_second}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const auto addAudio = [&f, &clip, audio](int64_t position)
	{
		return f
			.call("audioEvent.add",
				{{"track", audio}, {"clip", clip}, {"position", position}, {"offset", 0}, {"length", g_second}})
			.at("event")
			.at("id")
			.get<int64_t>();
	};
	// The audio events' positions, and that of the part of the one on the downbeat.
	const auto landed = [&f](int64_t& part)
	{
		std::vector<int64_t> positions;
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
		{
			positions.push_back(event.at("position").get<int64_t>());
			if (event.at("position") == 0)
				for (const Json& each : project.at("audioParts"))
					if (each.at("id") == event.at("part"))
						part = each.at("position").get<int64_t>();
		}
		return positions;
	};
	int hits = 0;
	for (int64_t bar = 2; bar < 40; ++bar)
	{
		INFO("bar " << bar);
		const int64_t downbeat = bar * g_bar;
		const int64_t edge = f.sampleOf(probe, downbeat);
		const int64_t tick = f.tickAt(probe, edge);
		if (tick <= downbeat)
			continue;
		++hits;
		const int64_t before = addAudio(downbeat - g_bar);
		const int64_t on = addAudio(downbeat);
		const Json part = f.call("event.toPart", {{"events", {before, on}}}).at("events").at(0);
		int64_t piece = -1;
		f.call("range.move", {{"start", edge}, {"end", edge + 40000}, {"tracks", {audio}}, {"position", 0}});
		const std::vector<int64_t> moved = landed(piece);
		CHECK(std::find(moved.begin(), moved.end(), 0) != moved.end());
		CHECK(*std::min_element(moved.begin(), moved.end()) == 0);
		CHECK(piece == tick - downbeat);
		f.call("history.undo");
		piece = -1;
		f.call("range.delete", {{"start", 0}, {"end", edge}, {"tracks", {audio}}, {"time", true}});
		CHECK(landed(piece) == std::vector<int64_t>{0});
		CHECK(piece == tick - downbeat);
		f.call("history.undo");
		f.call("event.remove", {{"events", {part}}});
		REQUIRE(f.count("audioEvents") == 0);
	}
	CHECK(hits > 0);
}

TEST_CASE("Range edits move an audio part by its own start, not by an event hidden before it", "[unit]")
{
	// event.resize from the start in normal mode hides an audio part's events before its new start, bars before it.
	// Only an event in the part's start sample, which a cut there leaves whole, counts where the part lands and how far
	// Delete Time closes (#1646): an edit that would put a hidden event before the project start is refused, as the
	// part's own start would be, rather than closing or landing by less.
	Fixture f;
	const int64_t audio = f.track("audio");
	const int64_t probe = f.track("midi");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 20 * g_second}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	// A take from bar 1 to bar 8 in a part trimmed to start at bar 6.
	const Json take =
		f.call("audioEvent.add",
			 {{"track", audio}, {"clip", clip}, {"position", g_bar}, {"offset", 0}, {"length", 14 * g_second}})
			.at("event")
			.at("id");
	const Json part = f.call("event.toPart", {{"events", {take}}}).at("events").at(0);
	f.call("event.resize", {{"events", {part}}, {"edge", "start"}, {"ticks", 5 * g_bar}});
	const auto partAt = [&f]
	{
		const Json parts = f.call("project.get").at("audioParts");
		REQUIRE(parts.size() == 1);
		return parts.at(0).at("position").get<int64_t>();
	};
	REQUIRE(partAt() == 6 * g_bar);
	const auto bar = [&f, probe](int64_t number) { return f.sampleOf(probe, number * g_bar); };
	// Delete Time of two bars before the part would move the take a bar before the project start.
	CHECK_THAT(f.fails("range.delete", {{"start", bar(3)}, {"end", bar(5)}, {"tracks", {audio}}, {"time", true}}),
		ContainsSubstring("before the project start"));
	// Moving the part three bars back would too.
	const Json range = {{"start", bar(6)}, {"end", bar(10)}, {"tracks", {audio}}};
	Json move = range;
	move["position"] = bar(3);
	CHECK_THAT(f.fails("range.move", move), ContainsSubstring("before the project start"));
	CHECK(partAt() == 6 * g_bar);
	// A bar back the take lands on tick 0 and the part a whole bar earlier; Delete Time of a bar too.
	move["position"] = bar(5);
	f.call("range.move", move);
	CHECK(partAt() == 5 * g_bar);
	f.call("history.undo");
	f.call("range.delete", {{"start", bar(3)}, {"end", bar(4)}, {"tracks", {audio}}, {"time", true}});
	CHECK(partAt() == 5 * g_bar);
}

TEST_CASE("arranger.flatten leaves a part on the bar where the chain's first event starts on the bar's tick", "[unit]")
{
	// At 97.3 BPM bars lie between samples. Flatten pastes the first section where it was copied, from the sample of
	// the bar its arranger event starts on, so the part on that bar keeps the bar's tick (#1331, #1646): landed on the
	// tick nearest to the sample, it would move off the bar at about half the bars.
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
	const int64_t midi = f.track("midi");
	f.track("arranger");
	for (int64_t bar = 1; bar < 40; ++bar)
	{
		INFO("bar " << bar);
		const Json part =
			f.call("midiPart.add", {{"track", midi}, {"position", bar * g_bar}, {"length", g_bar}}).at("part").at("id");
		const Json event =
			f.call("arranger.add", {{"position", bar * g_bar}, {"end", (bar + 1) * g_bar}}).at("event").at("id");
		f.call("arranger.setChain", {{"steps", {{{"event", event}, {"repeats", 2}}}}});
		f.call("arranger.flatten", {{"keepTrack", true}});
		std::vector<int64_t> positions;
		const Json parts = f.call("project.get").at("midiParts");
		for (const Json& each : parts)
			positions.push_back(each.at("position").get<int64_t>());
		std::sort(positions.begin(), positions.end());
		REQUIRE(positions.size() == 2);
		CHECK(positions[0] == bar * g_bar);
		f.call("history.undo");
		f.call("arranger.remove", {{"events", {event}}});
		f.call("event.remove", {{"events", {part}}});
	}
}

TEST_CASE("Delete Time moves the points after the range back with the events, and what stays after the joint onto it",
	"[unit]")
{
	// With the range's end edge on a point in the end sample before the end tick, the range's length in ticks moves
	// that point and the part on its downbeat to before the range's start tick (#1331), by up to half a sample at the
	// end's tempo: past a terminator that stays there, or with a faster tempo at the end past a point before the
	// range's start sample. The points after the range move back with the events all the same, and the points that
	// stay before the range but lie after the joint move onto it (#1646). From sample 0, tick 0, the length would put
	// them before tick 0: there everything after the range moves back by less, by what puts the first of it on tick 0.
	using Point = std::tuple<int64_t, double, bool>;
	const auto addPart = [](Fixture& f, int64_t track, int64_t position)
	{
		return f.call("midiPart.add", {{"track", track}, {"position", position}, {"length", g_bar}})
			.at("part")
			.at("id")
			.get<int64_t>();
	};
	const auto addLane = [](Fixture& f, int64_t track)
	{
		return f.call("automationLane.add", {{"track", track}, {"target", {{"type", "controller"}, {"number", 1}}}})
			.at("lane")
			.at("id")
			.get<int64_t>();
	};
	SECTION("a terminator a tick before the range's start tick")
	{
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const int64_t probe = f.track("midi");
		int hits = 0;
		for (int64_t bar = 1; bar < 40; ++bar)
		{
			INFO("bar " << bar);
			const int64_t from = f.sampleOf(probe, bar * g_bar);
			const int64_t start = f.tickAt(probe, from);
			const int64_t downbeat = (bar + 1) * g_bar;
			const int64_t until = f.sampleOf(probe, downbeat);
			// The part's downbeat point lies more ticks before the end tick than the terminator before the start tick.
			const int64_t distance = f.tickAt(probe, until) - downbeat;
			if (distance <= 1)
				continue;
			++hits;
			const int64_t part = addPart(f, midi, downbeat);
			const int64_t later = addPart(f, midi, downbeat + g_bar);
			const int64_t lane = addLane(f, midi);
			f.call("automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", 0}, {"value", 0.5}},
							{{"position", start - 1}, {"value", 0.25}, {"terminator", true}},
							{{"position", downbeat}, {"value", 1.0}},
							{{"position", downbeat + g_quarter}, {"value", 0.0}},
							{{"position", downbeat + g_bar}, {"value", 0.75}}}}});
			f.call("range.delete", {{"start", from}, {"end", until}, {"tracks", {midi}}, {"time", true}});
			// The part lands the distance before the start tick, the terminator moves onto it there, and the part's
			// downbeat point and the points after it land with the parts.
			const int64_t joint = start - distance;
			CHECK(f.midi(part).at("position") == joint);
			CHECK(f.midi(later).at("position") == joint + g_bar);
			const std::vector<Point> expected = {{0, 0.5, false}, {joint, 0.25, true}, {joint, 1.0, false},
				{joint + g_quarter, 0.0, false}, {joint + g_bar, 0.75, false}};
			CHECK(f.points(lane) == expected);
			f.call("history.undo");
			f.call("automationLane.remove", {{"lane", lane}});
			f.call("event.remove", {{"events", {part, later}}});
		}
		CHECK(hits > 0);
	}
	SECTION("from sample 0")
	{
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const int64_t probe = f.track("midi");
		const int64_t transpose = f.track("transpose");
		int hits = 0;
		for (int64_t bar = 1; bar < 40; ++bar)
		{
			INFO("bar " << bar);
			const int64_t downbeat = bar * g_bar;
			const int64_t until = f.sampleOf(probe, downbeat);
			if (f.tickAt(probe, until) <= downbeat)
				continue;
			++hits;
			// What starts on the downbeat, a part, its point and a transpose event, lands on tick 0, and what comes
			// later as many ticks after it as before, with a lane and without one.
			const int64_t part = addPart(f, midi, downbeat);
			const int64_t later = addPart(f, midi, downbeat + g_bar);
			const Json event = f.call("transpose.add", {{"position", downbeat}, {"value", 3}}).at("event").at("id");
			const Json range = {{"start", 0}, {"end", until}, {"tracks", {midi, transpose}}, {"time", true}};
			const auto landed = [&]
			{
				CHECK(f.midi(part).at("position") == 0);
				CHECK(f.midi(later).at("position") == g_bar);
				const Json events = f.call("transpose.get").at("events");
				REQUIRE(events.size() == 1);
				CHECK(events.at(0).at("position") == 0);
			};
			f.call("range.delete", range);
			landed();
			f.call("history.undo");
			const int64_t lane = addLane(f, midi);
			f.call("automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", downbeat}, {"value", 1.0}},
							{{"position", downbeat + g_quarter}, {"value", 0.0}}}}});
			const std::vector<Point> expected = {{0, 1.0, false}, {0, 1.0, false}, {g_quarter, 0.0, false}};
			// Delete Time and Cut Time alike.
			for (const char* command : {"range.delete", "range.cut"})
			{
				INFO(command);
				f.call(command, range);
				landed();
				CHECK(f.points(lane) == expected);
				f.call("history.undo");
			}
			f.call("automationLane.remove", {{"lane", lane}});
			// Without the part on the downbeat, the transpose event there alone, and a lane's point there alone, keep
			// what comes after the range together: the transpose event lands on tick 0, and the next part with the
			// point on its downbeat on the next bar.
			f.call("event.remove", {{"events", {part}}});
			f.call("range.delete", range);
			CHECK(f.midi(later).at("position") == g_bar);
			const Json alone = f.call("transpose.get").at("events");
			REQUIRE(alone.size() == 1);
			CHECK(alone.at(0).at("position") == 0);
			f.call("history.undo");
			f.call("transpose.remove", {{"events", {event}}});
			const int64_t other = addLane(f, midi);
			f.call("automationPoint.add",
				{{"lane", other},
					{"points",
						{{{"position", downbeat}, {"value", 1.0}},
							{{"position", downbeat + g_bar}, {"value", 0.75}}}}});
			f.call("range.delete", {{"start", 0}, {"end", until}, {"tracks", {midi}}, {"time", true}});
			CHECK(f.midi(later).at("position") == g_bar);
			CHECK(f.hasPoint(other, g_bar, 0.75));
			f.call("history.undo");
			f.call("automationLane.remove", {{"lane", other}});
			f.call("event.remove", {{"events", {later}}});
		}
		CHECK(hits > 0);
	}
	SECTION("from sample 1 with a faster tempo at the end")
	{
		// Half a sample at the end's tempo is more ticks than sample 1 lies after tick 0: the part on the end
		// sample's first tick, and the point on it, would land before tick 0, and land on it.
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", 60.0}, {"ramp", false}});
		f.call("tempo.add", {{"position", 20 * g_bar}, {"bpm", 240.0}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const int64_t probe = f.track("midi");
		const int64_t start = f.tickAt(probe, 1);
		int hits = 0;
		for (int64_t bar = 21; bar < 40; ++bar)
		{
			INFO("bar " << bar);
			const int64_t end = bar * g_bar;
			const int64_t until = f.sampleOf(probe, end);
			const int64_t first = f.sampleEdge(probe, end, -1);
			const int64_t distance = f.tickAt(probe, until) - first;
			hits += distance > start ? 1 : 0;
			const int64_t part = addPart(f, midi, first);
			const int64_t lane = addLane(f, midi);
			f.call("automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", first}, {"value", 1.0}}, {{"position", first + g_quarter}, {"value", 0.0}}}}});
			f.call("range.delete", {{"start", 1}, {"end", until}, {"tracks", {midi}}, {"time", true}});
			const int64_t landed = std::max<int64_t>(start - distance, 0);
			CHECK(f.midi(part).at("position") == landed);
			CHECK(f.hasPoint(lane, landed, 1.0));
			CHECK(f.hasPoint(lane, landed + g_quarter, 0.0));
			for (const auto& point : f.points(lane))
				CHECK(std::get<0>(point) >= 0);
			f.call("history.undo");
			f.call("automationLane.remove", {{"lane", lane}});
			f.call("event.remove", {{"events", {part}}});
		}
		CHECK(hits > 0);
	}
	SECTION("a faster tempo at the end")
	{
		Fixture f;
		f.call("project.set", {{"tempoTrackActive", true}});
		f.call("tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
		f.call("tempo.add", {{"position", 20 * g_bar}, {"bpm", 180.0}, {"ramp", false}});
		const int64_t midi = f.track("midi");
		const int64_t probe = f.track("midi");
		int hits = 0;
		for (int64_t bar = 1; bar < 20; ++bar)
		{
			INFO("bar " << bar);
			const int64_t from = f.sampleOf(probe, bar * g_bar);
			const int64_t start = f.tickAt(probe, from);
			// The last tick of the sample before the range's.
			const int64_t before = f.sampleEdge(probe, bar * g_bar, -1) - 1;
			const int64_t end = (bar + 20) * g_bar;
			const int64_t until = f.sampleOf(probe, end);
			// The first tick of the end sample, more ticks before the end tick than the point before the range lies
			// before the start tick.
			const int64_t first = f.sampleEdge(probe, end, -1);
			const int64_t distance = f.tickAt(probe, until) - first;
			if (distance <= start - before)
				continue;
			++hits;
			const int64_t part = addPart(f, midi, first);
			const int64_t lane = addLane(f, midi);
			f.call("automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", before}, {"value", 0.25}}, {{"position", first}, {"value", 1.0}},
							{{"position", first + g_quarter}, {"value", 0.0}}}}});
			f.call("range.delete", {{"start", from}, {"end", until}, {"tracks", {midi}}, {"time", true}});
			// The part lands the distance before the start tick, the point before the range moves onto it there, then
			// come the value the curve arrived at the start with and the part's downbeat point, and the curve goes on
			// with the part.
			const int64_t joint = start - distance;
			CHECK(f.midi(part).at("position") == joint);
			const std::vector<Point> points = f.points(lane);
			REQUIRE(points.size() == 4);
			CHECK(points[0] == Point{joint, 0.25, false});
			CHECK(std::get<0>(points[1]) == joint);
			CHECK(points[2] == Point{joint, 1.0, false});
			CHECK(points[3] == Point{joint + g_quarter, 0.0, false});
			f.call("history.undo");
			f.call("automationLane.remove", {{"lane", lane}});
			f.call("event.remove", {{"events", {part}}});
		}
		CHECK(hits > 0);
	}
}
