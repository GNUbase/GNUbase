// SPDX-License-Identifier: GPL-3.0-or-later
// A track's Lock (#2929, reference manual pp. 171-180, 276): while it is on, no command adds, changes, moves or removes
// the track's events and parts. tests/recording_tests.cpp and tests/midirecording_tests.cpp test recording on a locked
// track, tests/tracklist_tests.cpp and tests/inspector_tests.cpp the Lock buttons.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <cstddef>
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
	// and bass have one each. The clip's file is needed only by commands that read audio.
	struct Fixture
	{
		explicit Fixture(const std::string& file = "take.wav")
		{
			vox = track("audio", "linear", "Vox");
			guitar = track("audio", "linear", "Guitar");
			keys = track("midi", "musical", "Keys");
			bass = track("midi", "musical", "Bass");
			const Json media =
				call("media.add", {{"path", file}, {"sampleRate", 48000}, {"channels", 1}, {"length", 10 * g_second}});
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

		static std::vector<Json> itemsOn(const Json& project, const char* kind, int64_t onTrack)
		{
			std::vector<Json> found;
			for (const Json& item : project.at(kind))
				if (item.at("track") == onTrack)
					found.push_back(item);
			return found;
		}

		std::vector<Json> itemsOn(const char* kind, int64_t onTrack)
		{
			return itemsOn(call("project.get"), kind, onTrack);
		}

		std::vector<Json> parts(int64_t onTrack) { return itemsOn("midiParts", onTrack); }

		// The events, parts and patterns of the tracks vox and keys, and their versions.
		Json contents()
		{
			const Json project = call("project.get");
			Json all = Json::array();
			for (const int64_t id : {vox, keys})
				for (const char* kind : {"audioEvents", "audioParts", "midiParts", "patterns"})
					all.push_back(itemsOn(project, kind, id));
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == vox || each.at("id") == keys)
					all.push_back({each.at("versions"), each.at("activeVersion")});
			return all;
		}

		// An edit that changes vox or keys while they are unlocked is refused while they are locked and changes
		// nothing then, on other tracks either.
		void refusesLocked(const std::string& command, const Json& parameters)
		{
			INFO(command << " " << parameters.dump());
			const Json before = contents();
			const auto steps = call("history.get").at("position").get<int64_t>();
			const Json result = call(command, parameters);
			if (result.contains("job"))
				CHECK(
					gnubase::test::waitForJob(client, result.at("job").at("id").get<uint64_t>()).at("state") == "done");
			CHECK(contents() != before);
			const auto made = call("history.get").at("position").get<int64_t>() - steps;
			REQUIRE(made > 0);
			call("history.undo", {{"steps", made}});
			REQUIRE(contents() == before);

			lock(true, {vox, keys});
			const Json project = call("project.get");
			CHECK_THAT(fails(command, parameters), ContainsSubstring("locked"));
			CHECK(call("project.get") == project);
			call("history.undo");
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
	const int64_t third = f.event(f.vox, 6 * g_second); // after a gap
	const Json nextNote = f.parts(f.keys).at(0).at("notes").at(1).at("id");
	const Json project = f.call("project.get");
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == f.keys)
			f.call("channel.set", {{"channel", track.at("channel")}, {"modifiers", {{"transpose", 1}}}});
	const Json pattern = f.call("pattern.add", {{"track", f.keys}}).at("pattern").at("id");
	// keys has a second version with copies of its parts; the first one is active.
	const Json version =
		f.call("trackVersion.duplicate", {{"tracks", {f.keys}}}).at("tracks").at(0).at("activeVersion");
	f.call("trackVersion.activate", {{"tracks", {f.keys}}, {"version", 1}});
	f.call("event.group", {{"events", {f.free, f.second, f.next}}});
	const Json allNotes = {{"function", "delete"},
		{"filters", {{{"target", "type"}, {"condition", "equal"}, {"parameter1", "note"}, {"parameter2", 0}}}},
		{"actions", Json::array()}};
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
		{"event.toBack", {{"events", {f.second}}}},
		{"event.slip", {{"events", {f.first}}, {"delta", 100}}},
		{"event.group", {{"events", {f.first, f.part}}}},
		{"event.ungroup", {{"events", {f.free}}}}, // the others of its group are on locked tracks
		{"event.move", {{"events", {f.free}}, {"delta", 100}, {"wholeGroups", true}}},
		{"event.comp", {{"track", f.vox}, {"lane", 0}, {"start", g_second / 2}, {"end", 5 * g_second}}},
		{"event.closeGaps", {{"events", {f.second, third}}}},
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
		{"note.move", {{"part", f.part}, {"notes", {f.note}}, {"target", f.freePart}, {"semitones", 1}}},
		{"note.move",
			{{"part", f.freePart}, {"notes", {f.parts(f.bass).at(0).at("notes").at(0).at("id")}}, {"target", f.part},
				{"semitones", 1}}},
		{"note.split", {{"part", f.part}, {"notes", {f.note}}, {"position", 1000 + (g_quarter / 4)}}},
		{"note.glue", {{"part", f.part}, {"note", f.note}, {"next", nextNote}}},
		{"controller.add", {{"part", f.part}, {"controllers", {{{"position", 10}, {"number", 1}, {"value", 0.1}}}}}},
		{"controller.set", {{"part", f.part}, {"controllers", {{{"id", f.controller}, {"value", 0.1}}}}}},
		{"controller.remove", {{"part", f.part}, {"controllers", {f.controller}}}},
		{"controller.transform",
			{{"part", f.part}, {"controllers", {f.controller}}, {"mode", "moveVertical"}, {"from", 0}, {"to", 100},
				{"delta", 0.2}}},
		{"quantize.apply", {{"part", f.part}}},
		{"midi.dissolve", {{"parts", {f.part}}, {"by", "pitch"}}},
		{"midi.merge", {{"tracks", {f.bass}}, {"destination", f.keys}, {"start", 0}, {"end", 4 * g_second}}},
		{"midi.bounce", {{"parts", {f.part, f.next}}}},
		{"midi.applyRules", {{"parts", {f.part}}, {"rules", allNotes}}},
		{"midi.freezeModifiers", {{"tracks", {f.keys}}}},
		{"pattern.add", {{"track", f.keys}}},
		{"pattern.set", {{"pattern", pattern}, {"name", "Verse"}}},
		// Ranges.
		{"range.volumeCurve", {{"start", g_second}, {"end", 2 * g_second}, {"tracks", {f.vox}}, {"volume", -3.0}}},
		{"range.fades", {{"start", (3 * g_second) / 2}, {"end", 2 * g_second}, {"tracks", {f.vox}}, {"fade", "in"}}},
		{"range.fill", {{"start", 7 * g_second}, {"end", 9 * g_second}, {"track", f.vox}}},
		// The whole track.
		{"trackVersion.add", {{"tracks", {f.vox}}}},
		{"trackVersion.duplicate", {{"tracks", {f.keys}}}},
		{"trackVersion.activate", {{"tracks", {f.keys}}, {"version", version}}},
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
	for (const auto& [command, parameters] : commands)
		f.refusesLocked(command, parameters);
}

TEST_CASE("the pieces of a split event on a locked track keep their order in the stack", "[unit]")
{
	// They share their event's place, so that sending one to the back changes only their ranks.
	Fixture f;
	const Json piece = f.call("event.split", {{"events", {f.first}}, {"positions", {2 * g_second}}}).at("events").at(0);
	f.refusesLocked("event.toBack", {{"events", {piece}}});

	// Splitting a piece on another track ranks those of the same event anew, in the order they had.
	f.call("event.split", {{"events", {piece}}, {"positions", {(5 * g_second) / 2}}});
	f.call("event.move", {{"events", {f.first}}, {"delta", 0}, {"track", f.guitar}});
	f.lock(true, {f.vox});
	const Json before = f.itemsOn("audioEvents", f.vox);
	f.call("event.split", {{"events", {f.first}}, {"positions", {(3 * g_second) / 2}}});
	const Json after = f.itemsOn("audioEvents", f.vox);
	CHECK(after.size() == before.size());
	CHECK(after != before); // the ranks
}

TEST_CASE("a locked track refuses the commands that read its events' audio", "[integration]")
{
	const gnubase::test::TempDir dir;
	gnubase::test::Audio audio; // a tone but for silence from second 3 on, in the middle of what the events play
	audio.samples.resize(static_cast<size_t>(10 * g_second));
	for (size_t i = 0; i < static_cast<size_t>(3 * g_second); ++i)
		audio.samples[i] = static_cast<float>(0.5 * std::sin(static_cast<double>(i) * 0.13));
	const std::filesystem::path file = dir.path() / "take.wav";
	gnubase::test::writeWav(file, audio);
	Fixture f(file.u8string());
	f.call("project.save", {{"path", (dir.path() / "locked.dawproject").u8string()}});
	f.refusesLocked("event.stripSilence", {{"events", {f.first}}});
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 110}, {"musical", true}});
	f.refusesLocked("event.flatten", {{"events", {f.first}}});
}

TEST_CASE("edits of several tracks leave a locked one alone", "[unit]")
{
	Fixture f;
	// Both audio tracks have the same: two overlapping events and, later on, two that crossfade, one off the grid on a
	// lower lane and one that was quantized. Both MIDI tracks have a part at the last bar, that on keys starting later.
	const int64_t late = 20 * g_second;
	const int64_t freeNext = f.event(f.guitar, (5 * g_second) / 2);
	std::vector<int64_t> offGrid;
	std::vector<int64_t> quantized;
	for (const int64_t track : {f.vox, f.guitar})
	{
		f.call("event.crossfade", {{"events", {f.event(track, late), f.event(track, late + g_second)}}});
		offGrid.push_back(f.event(track, (late * 3 / 2) + 1000));
		quantized.push_back(f.event(track, (late * 2) + 1000));
	}
	f.call("event.set", {{"events", offGrid}, {"lane", 2}});
	f.call("quantize.apply", {{"events", quantized}});
	f.call("clip.setHitpoints", // in the middle of what every event plays
		{{"clip", f.clip}, {"hitpoints", {{{"position", 3 * g_second}, {"peak", 0.0}, {"intensity", 1.0}}}}});
	f.midiPart(f.bass, 8 * g_bar);
	f.midiPart(f.keys, (8 * g_bar) + g_quarter);
	f.call("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", {f.controller}}}}}});
	f.lock(true, {f.vox, f.keys});
	const Json before = f.contents();
	const Json free = f.itemsOn("audioEvents", f.guitar);
	const Json freeParts = f.parts(f.bass);
	const Json range = {{"start", (3 * g_second) / 2}, {"end", (5 * g_second) / 2}};
	const Json covering = {{"start", 0}, {"end", 5 * g_second}};               // the locked events whole
	const Json crossfades = {{"start", late}, {"end", late + (4 * g_second)}}; // and those that crossfade
	const auto with = [](Json parameters, const Json& more)
	{
		parameters.update(more);
		return parameters;
	};
	const auto rules = [](const char* function, const Json& actions)
	{
		return Json{{"rules",
			{{"function", function},
				{"filters", {{{"target", "position"}, {"condition", "bigger"}, {"parameter1", 0}, {"parameter2", 0}}}},
				{"actions", actions}}}};
	};
	// Every one of them reaches both locked tracks' events, and changes the unlocked ones.
	const std::vector<std::pair<std::string, Json>> commands = {{"range.delete", with(range, {{"time", true}})},
		{"range.delete", range}, {"range.cut", range}, {"range.split", range}, {"range.crop", range},
		{"range.insertSilence", range}, {"range.set", with(range, {{"mute", true}})},
		{"range.set", with(covering, {{"mute", true}})}, {"range.set", with(covering, {{"invertPhase", true}})},
		{"range.set", with(covering, {{"mute", true}, {"whole", true}})},
		{"range.set", with(range, {{"mute", true}, {"whole", true}})},
		{"range.volumeCurve", with(covering, {{"volume", -3.0}})}, {"range.fades", with(range, {{"fade", "in"}})},
		{"range.fades", with(range, {{"fade", "out"}})}, {"range.fades", with(range, {{"fade", "adjust"}})},
		{"range.fades", with(covering, {{"fade", "crossfade"}})},
		{"range.fades", with(crossfades, {{"fade", "adjust"}})},
		{"range.fades", with(crossfades, {{"fade", "remove"}})},
		{"track.cleanUpLanes", {{"tracks", {f.vox, f.guitar}}}}, {"event.split", {{"positions", {(5 * g_second) / 2}}}},
		{"quantize.apply", {{"events", offGrid}}}, {"quantize.reset", {{"events", quantized}}},
		{"quantize.slice", {{"events", {f.first, f.free}}}},
		{"quantize.crossfade", {{"events", {f.first, f.second, f.free, freeNext}}}},
		{"event.fromHitpoints", {{"event", f.free}, {"create", "slices"}}},
		{"project.applyRules", rules("delete", Json::array())},
		{"project.applyRules",
			rules(
				"transform", {{{"target", "position"}, {"operation", "add"}, {"parameter1", 240}, {"parameter2", 0}}})},
		{"controller.paste",
			{{"lane", {{"type", "controller"}, {"number", 7}}}, {"position", (8 * g_bar) + (2 * g_quarter)}}}};
	for (const auto& [command, parameters] : commands)
	{
		INFO(command << " " << parameters.dump());
		f.call(command, parameters);
		CHECK(f.contents() == before);
		CHECK((Json(f.itemsOn("audioEvents", f.guitar)) != free || Json(f.parts(f.bass)) != freeParts));
		f.call("history.undo");
	}

	// With nothing but a locked track to change they are refused.
	const Json vox = {{"tracks", {f.vox}}};
	const std::vector<std::pair<std::string, Json>> refused = {
		{"range.set", with(range, {{"mute", true}, {"tracks", {f.vox}}})},
		{"range.set", with(covering, {{"mute", true}, {"tracks", {f.vox}}})},
		{"range.volumeCurve", with(covering, vox)}, {"range.fades", with(with(range, vox), {{"fade", "in"}})},
		{"range.fades", with(with(covering, vox), {{"fade", "crossfade"}})},
		{"range.fades", with(with(crossfades, vox), {{"fade", "remove"}})}, {"track.cleanUpLanes", vox}};
	for (const auto& [command, parameters] : refused)
	{
		INFO(command << " " << parameters.dump());
		CHECK_THAT(f.fails(command, parameters), ContainsSubstring("Vox is locked"));
		CHECK(f.contents() == before);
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
			f.call("channel.set",
				{{"channel", track.at("channel")}, {"volume", -3.0}, {"delay", 20.0}, {"recordEnable", true}});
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
