// SPDX-License-Identifier: GPL-3.0-or-later
// A track's Lock (#2929, reference manual pp. 171-180, 276): while it is on, no command adds, changes, moves or removes
// the track's events and parts. tests/recording_tests.cpp and tests/midirecording_tests.cpp test recording on a locked
// track, tests/tracklist_tests.cpp and tests/inspector_tests.cpp the Lock buttons.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::Client;
using gnubase::engine::Engine;
using gnubase::engine::Json;

namespace
{
	constexpr int64_t g_quarter = gnubase::time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter; // two seconds at 120 BPM
	constexpr int64_t g_second = 48000;

	// Two audio tracks, vox and guitar, in samples, and two MIDI tracks, keys and bass, in ticks. vox has two
	// overlapping events and an audio part, keys two parts with notes, the first with a controller event too; guitar
	// and bass have one each.
	struct Fixture
	{
		Fixture()
		{
			vox = track("audio", "linear", "Vox");
			guitar = track("audio", "linear", "Guitar");
			keys = track("midi", "musical", "Keys");
			bass = track("midi", "musical", "Bass");
			const Json media = call(
				"media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 10 * g_second}});
			clip = call("clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id").get<int64_t>();
			first = event(vox, g_second);
			second = event(vox, (5 * g_second) / 2);
			inPart = event(vox, 10 * g_second);
			audioPart = call("event.toPart", {{"events", {inPart}}}).at("events").at(0).get<int64_t>();
			free = event(guitar, g_second);
			part = midiPart(keys, g_bar);
			next = midiPart(keys, 2 * g_bar);
			freePart = midiPart(bass, g_bar);
			note = parts(keys).at(0).at("notes").at(0).at("id").get<int64_t>();
			controller = call(
				"controller.add", {{"part", part}, {"controllers", {{{"position", 0}, {"number", 7}, {"value", 0.5}}}}})
							 .at("controllers")
							 .at(0)
							 .at("id")
							 .get<int64_t>();
		}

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
			REQUIRE(!result.ok());
			return result.error;
		}

		int64_t track(const char* type, const char* timeBase, const char* name)
		{
			return call("track.add", {{"type", type}, {"timeBase", timeBase}, {"name", name}})
				.at("track")
				.at("id")
				.get<int64_t>();
		}

		// Two seconds from second 2 of the clip on.
		int64_t event(int64_t onTrack, int64_t position)
		{
			return call("audioEvent.add",
				{{"track", onTrack}, {"clip", clip}, {"position", position}, {"offset", 2 * g_second},
					{"length", 2 * g_second}})
				.at("event")
				.at("id")
				.get<int64_t>();
		}

		// A bar with a note on every quarter.
		int64_t midiPart(int64_t onTrack, int64_t position)
		{
			const Json added = call("midiPart.add", {{"track", onTrack}, {"position", position}, {"length", g_bar}});
			const auto id = added.at("part").at("id").get<int64_t>();
			Json notes = Json::array();
			for (int64_t i = 0; i < 4; ++i)
				notes.push_back({{"position", (i * g_quarter) + 1000}, {"length", g_quarter / 2}, {"pitch", 60 + i},
					{"velocity", 0.8}});
			call("note.add", {{"part", id}, {"notes", notes}});
			return id;
		}

		void lock(bool on, const std::vector<int64_t>& tracks)
		{
			Json commands = Json::array();
			for (const int64_t id : tracks)
				commands.push_back({{"command", "track.set"}, {"parameters", {{"track", id}, {"lock", on}}}});
			call("history.transaction", {{"description", "Lock"}, {"commands", commands}});
		}

		std::vector<Json> itemsOn(const char* kind, int64_t onTrack)
		{
			std::vector<Json> found;
			const Json project = call("project.get");
			for (const Json& item : project.at(kind))
				if (item.at("track") == onTrack)
					found.push_back(item);
			return found;
		}

		std::vector<Json> parts(int64_t onTrack) { return itemsOn("midiParts", onTrack); }

		// The events, parts and patterns of the tracks vox and keys, and their versions.
		Json contents()
		{
			Json all = Json::array();
			for (const int64_t id : {vox, keys})
				for (const char* kind : {"audioEvents", "audioParts", "midiParts", "patterns"})
					all.push_back(itemsOn(kind, id));
			const Json project = call("project.get");
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == vox || each.at("id") == keys)
					all.push_back({each.at("versions"), each.at("activeVersion")});
			return all;
		}

		Engine engine;
		Client client{engine};
		int64_t vox = 0;
		int64_t guitar = 0;
		int64_t keys = 0;
		int64_t bass = 0;
		int64_t clip = 0;
		int64_t first = 0;
		int64_t second = 0;
		int64_t inPart = 0;
		int64_t audioPart = 0;
		int64_t free = 0;
		int64_t part = 0;
		int64_t next = 0;
		int64_t freePart = 0;
		int64_t note = 0;
		int64_t controller = 0;
	};
}

TEST_CASE("a locked track refuses every command that would change its events", "[unit]")
{
	Fixture f;
	f.call("project.set", {{"rootKey", "D"}}); // for transpose.assignRootKey
	f.call("range.copy", {{"start", g_second}, {"end", 2 * g_second}, {"tracks", {f.guitar, f.bass}}});
	f.call("note.copy", {{"copies", {{{"part", f.part}, {"notes", {f.note}}}}}});
	const Json newNote = {{"position", 0}, {"length", 1000}, {"pitch", 50}, {"velocity", 0.5}};
	const std::vector<std::pair<std::string, Json>> commands = {
		// Adding and moving onto it, from another track too.
		{"audioEvent.add", {{"track", f.vox}, {"clip", f.clip}, {"position", 0}}},
		{"audioPart.add", {{"track", f.vox}, {"position", 0}, {"length", 1000}}},
		{"midiPart.add", {{"track", f.keys}, {"position", 0}, {"length", 1000}}},
		{"event.move", {{"events", {f.free}}, {"delta", 0}, {"track", f.vox}}},
		{"event.move", {{"events", {f.freePart}}, {"delta", 0}, {"track", f.keys}}},
		{"event.copy", {{"events", {f.free}}, {"delta", 0}, {"track", f.vox}}},
		{"event.copy", {{"events", {f.first}}, {"delta", g_second}}},
		{"range.paste", {{"position", 0}, {"track", f.vox}}},
		{"range.move",
			{{"start", g_second}, {"end", 2 * g_second}, {"tracks", {f.guitar}}, {"position", 0}, {"track", f.vox}}},
		// Events and parts.
		{"event.move", {{"events", {f.first}}, {"delta", 100}}},
		{"event.move", {{"events", {f.part}}, {"delta", 100}, {"track", f.bass}}},
		{"event.resize", {{"events", {f.first}}, {"edge", "end"}, {"delta", -100}}},
		{"event.split", {{"events", {f.part}}, {"positions", {3 * g_second}}}},
		{"event.glue", {{"events", {f.part, f.next}}}},
		{"event.duplicate", {{"events", {f.part}}}},
		{"event.remove", {{"events", {f.audioPart}}}},
		{"event.set", {{"events", {f.first, f.part}}, {"mute", true}}},
		{"event.set", {{"events", {f.part}}, {"lock", true}}},
		{"event.toFront", {{"events", {f.first}}}},
		{"event.crossfade", {{"events", {f.first, f.second}}}},
		{"event.toPart", {{"events", {f.first, f.second}}}},
		{"event.dissolvePart", {{"events", {f.audioPart}}}},
		{"event.setSnapPoint", {{"events", {f.first}}, {"position", 2 * g_second}}},
		{"crossfade.set", {{"from", f.first}, {"to", f.second}}},
		{"audioEvent.set", {{"event", f.first}, {"volume", -6.0}}},
		{"audioEvent.setFades", {{"event", f.first}, {"fadeIn", {{"length", 2400}}}}},
		{"audioEvent.setVolumeCurve",
			{{"event", f.first}, {"points", {{{"position", 3 * g_second}, {"volume", -3.0}}}}}},
		{"audioEvent.remove", {{"event", f.first}}},
		{"midiPart.set", {{"part", f.part}, {"transpose", 2}}},
		{"midiPart.remove", {{"part", f.part}}},
		{"pool.trash", {{"clips", {f.clip}}, {"withEvents", true}}},
		{"pool.remove", {{"clips", {f.clip}}, {"withEvents", true}}},
		{"transpose.assignRootKey", Json::object()},
		// Notes and controllers.
		{"note.add", {{"part", f.part}, {"notes", {newNote}}}},
		{"note.set", {{"part", f.part}, {"notes", {{{"id", f.note}, {"pitch", 40}}}}}},
		{"note.remove", {{"part", f.part}, {"notes", {f.note}}}},
		{"note.paste", {{"part", f.part}, {"position", 0}}},
		{"controller.add", {{"part", f.part}, {"controllers", {{{"position", 10}, {"number", 1}, {"value", 0.1}}}}}},
		{"controller.set", {{"part", f.part}, {"controllers", {{{"id", f.controller}, {"value", 0.1}}}}}},
		{"controller.remove", {{"part", f.part}, {"controllers", {f.controller}}}},
		{"quantize.apply", {{"part", f.part}}},
		{"midi.dissolve", {{"parts", {f.part}}, {"by", "pitch"}}},
		{"pattern.add", {{"track", f.keys}}},
		// Ranges.
		{"range.volumeCurve", {{"start", g_second}, {"end", 2 * g_second}, {"tracks", {f.vox}}, {"volume", -3.0}}},
		// The whole track.
		{"trackVersion.add", {{"tracks", {f.vox}}}},
		{"trackVersion.duplicate", {{"tracks", {f.keys}}}},
		{"track.remove", {{"track", f.vox}}},
		{"track.remove", {{"track", f.keys}}},
		{"recording.add",
			{{"tracks",
				{{{"track", f.keys}, {"takes", {{{"position", 0}, {"length", g_second}}}},
					{"notes", {{{"position", 0}, {"length", 100}, {"pitch", 60}, {"velocity", 0.5}}}}}}}}},
		// Several commands as one step.
		{"history.transaction",
			{{"description", "Two"},
				{"commands",
					{{{"command", "event.move"}, {"parameters", {{"events", {f.free}}, {"delta", 100}}}},
						{{"command", "event.move"}, {"parameters", {{"events", {f.first}}, {"delta", 100}}}}}}}},
	};
	const Json before = f.contents();
	for (const auto& [command, parameters] : commands)
	{
		INFO(command << " " << parameters.dump());
		const auto steps = f.call("history.get").at("position").get<int64_t>();
		f.call(command, parameters); // it does change the track while it is unlocked
		CHECK(f.contents() != before);
		const auto made = f.call("history.get").at("position").get<int64_t>() - steps;
		REQUIRE(made > 0);
		f.call("history.undo", {{"steps", made}});
		REQUIRE(f.contents() == before);

		f.lock(true, {f.vox, f.keys});
		const Json project = f.call("project.get");
		CHECK_THAT(f.fails(command, parameters), ContainsSubstring("locked"));
		CHECK(f.call("project.get") == project); // nothing of it happened, on other tracks either
		f.call("history.undo");
	}
}

TEST_CASE("edits of several tracks leave a locked one alone", "[unit]")
{
	Fixture f;
	f.lock(true, {f.vox, f.keys});
	const Json before = f.contents();
	const Json free = f.itemsOn("audioEvents", f.guitar);
	const Json freeParts = f.parts(f.bass);
	const Json range = {{"start", (3 * g_second) / 2}, {"end", (5 * g_second) / 2}};
	const auto in = [&range](const Json& more)
	{
		Json parameters = range;
		parameters.update(more);
		return parameters;
	};
	// Every one of them reaches both locked tracks' events, and changes the unlocked ones.
	const std::vector<std::pair<std::string, Json>> commands = {{"range.delete", in({{"time", true}})},
		{"range.delete", range}, {"range.cut", range}, {"range.split", range}, {"range.crop", range},
		{"range.insertSilence", range}, {"range.set", in({{"mute", true}})},
		{"event.split", {{"positions", {(5 * g_second) / 2}}}}};
	for (const auto& [command, parameters] : commands)
	{
		INFO(command << " " << parameters.dump());
		f.call(command, parameters);
		CHECK(f.contents() == before);
		CHECK((Json(f.itemsOn("audioEvents", f.guitar)) != free || Json(f.parts(f.bass)) != freeParts));
		f.call("history.undo");
	}
}

TEST_CASE("a shared copy on a locked track keeps its notes", "[unit]")
{
	Fixture f;
	const Json copies = f.call("event.copy", {{"events", {f.part}}, {"delta", 0}, {"track", f.bass}, {"shared", true}});
	const auto copy = copies.at("events").at(0).get<int64_t>();
	const auto noteOf = [&f](int64_t id)
	{
		const std::vector<Json> all = f.parts(f.bass);
		for (const Json& each : all)
			if (each.at("id") == id)
				return each.at("notes").at(0).at("id");
		return Json();
	};
	const Json change = {{"part", copy}, {"notes", {{{"id", noteOf(copy)}, {"pitch", 40}}}}};
	f.lock(true, {f.keys});
	const Json before = f.contents();
	CHECK_THAT(f.fails("note.set", change), ContainsSubstring("Keys is locked"));
	CHECK(f.contents() == before);

	// The other copy may go or become a real one: the locked track's part keeps its notes.
	f.call("event.toRealCopy", {{"events", {copy}}});
	f.call("note.set", {{"part", copy}, {"notes", {{{"id", noteOf(copy)}, {"pitch", 40}}}}});
	CHECK(f.parts(f.keys).at(0).at("notes") == before.at(6).at(0).at("notes"));
}

TEST_CASE("a locked track still follows the tempo, its time base and the sample rate, and keeps its settings editable",
	"[unit]")
{
	Fixture f;
	f.lock(true, {f.vox, f.keys});
	const Json before = f.contents();
	f.call("project.set", {{"tempo", 90.0}});
	f.call("track.set", {{"track", f.keys}, {"timeBase", "linear"}});
	CHECK(f.parts(f.keys).at(0).at("position") == 128000); // a bar at 90 BPM
	f.call("project.set", {{"sampleRate", 96000}});
	CHECK(f.parts(f.keys).at(0).at("position") == 256000);
	CHECK(f.itemsOn("audioEvents", f.vox).at(0).at("position") == 2 * g_second);
	f.call("history.undo", {{"steps", 3}});
	CHECK(f.contents() == before);

	const Json project = f.call("project.get");
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == f.vox)
			f.call("channel.set", {{"channel", track.at("channel")}, {"volume", -3.0}, {"recordEnable", true}});
	f.call("track.set", {{"track", f.vox}, {"name", "Lead"}, {"color", "#112233"}});
	f.call("track.move", {{"track", f.vox}, {"parent", 0}, {"index", 1}});
	f.call("event.copy", {{"events", {f.first}}, {"delta", 0}, {"track", f.guitar}}); // from it is no change of it
	CHECK(f.contents() == before);

	// Unlocked, also within a transaction, it can be edited; once locked there, no more.
	const auto set = [&f](bool on)
	{ return Json{{"command", "track.set"}, {"parameters", {{"track", f.vox}, {"lock", on}}}}; };
	const Json move = {{"command", "event.move"}, {"parameters", {{"events", {f.first}}, {"delta", 100}}}};
	f.call("history.transaction", {{"description", "Move"}, {"commands", {set(false), move, set(true)}}});
	CHECK(f.itemsOn("audioEvents", f.vox).at(0).at("position") == g_second + 100);
	f.call("track.set", {{"track", f.vox}, {"lock", false}});
	CHECK_THAT(f.fails("history.transaction", {{"description", "Move"}, {"commands", {set(true), move}}}),
		ContainsSubstring("locked"));
	f.call("event.move", {{"events", {f.first}}, {"delta", -100}});
	CHECK(f.itemsOn("audioEvents", f.vox).at(0).at("position") == g_second);
}

TEST_CASE(
	"Lock is a setting of the tracks that have events, group and effect tracks, saved and undoable", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	const auto call = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	for (const char* type : {"audio", "instrument", "midi", "group", "effect"})
	{
		INFO(type);
		const Json track = call("track.add", {{"type", type}}).at("track");
		CHECK(track.at("lock") == false);
		CHECK(call("track.set", {{"track", track.at("id")}, {"lock", true}}).at("track").at("lock") == true);
		call("history.undo", Json::object());
		CHECK(call("project.get", Json::object()).at("tracks").back().at("lock") == false);
		call("history.redo", Json::object());
	}
	for (const char* type : {"folder", "marker", "ruler"})
	{
		INFO(type);
		const Json track = call("track.add", {{"type", type}}).at("track");
		CHECK(!client.call("track.set", {{"track", track.at("id")}, {"lock", true}}).ok());
	}
	const std::string file = (dir.path() / "locked.dawproject").u8string();
	call("project.save", {{"path", file}});
	call("project.new", Json::object()); // the locked tracks don't keep it from closing
	call("project.load", {{"path", file}});
	int locked = 0;
	const Json loaded = call("project.get", Json::object());
	for (const Json& track : loaded.at("tracks"))
		locked += track.at("lock") == true ? 1 : 0;
	CHECK(locked == 5);
}
