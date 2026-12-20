// SPDX-License-Identifier: GPL-3.0-or-later
// Lyrics on notes (#1860, docs/features/lyrics.md): lyrics.set, lyrics.enter, lyrics.clear and lyrics.get, the lyrics
// moving with their notes, undo and redo, the project file and standard MIDI files.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/midifile/smf.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::time::g_ticksPerQuarter;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	// A MIDI part with four quarter notes, at pitches 60 to 63 (the first is in front of the second in time).
	struct Fixture
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId part = 0;
		std::vector<ObjectId> notes;

		Fixture()
		{
			track = run(client, "track.add", {{"type", "midi"}}).at("track").at("id").get<ObjectId>();
			part = run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 8 * g_ticksPerQuarter}})
					   .at("part")
					   .at("id")
					   .get<ObjectId>();
			Json added = Json::array();
			for (int i = 0; i < 4; ++i)
				added.push_back({{"position", i * g_ticksPerQuarter}, {"length", g_ticksPerQuarter}, {"pitch", 60 + i},
					{"velocity", 0.5}});
			const Json result = run(client, "note.add", {{"part", part}, {"notes", added}});
			for (const Json& note : result.at("notes"))
				notes.push_back(note.at("id").get<ObjectId>());
		}

		Json get(Json range = Json::object())
		{
			range["part"] = part;
			return run(client, "lyrics.get", range).at("lyrics");
		}

		Json note(ObjectId id)
		{
			const Json project = run(client, "project.get");
			for (const Json& each : project.at("midiParts").at(0).at("notes"))
				if (each.at("id") == id)
					return each;
			return {};
		}

		std::vector<std::string> typed()
		{
			std::vector<std::string> result;
			for (const Json& each : get())
				result.push_back(each.at("typed").get<std::string>());
			return result;
		}
	};

	using Strings = std::vector<std::string>;
}

TEST_CASE("lyrics.set types a syllable per note, with hyphen, extender, language and pronunciation", "[integration]")
{
	Fixture f;
	CHECK(f.get().empty());
	run(f.client, "lyrics.set",
		{{"part", f.part},
			{"lyrics",
				{{{"note", f.notes[0]}, {"text", "hel-"}, {"language", "en"}, {"phonemes", "h E l"}},
					{{"note", f.notes[1]}, {"text", "lo"}}, {{"note", f.notes[2]}, {"text", "_"}}}}});
	CHECK(f.typed() == Strings{"hel-", "lo", "_"});
	CHECK(f.note(f.notes[0]).at("lyric") ==
		Json{{"text", "hel"}, {"hyphen", true}, {"language", "en"}, {"phonemes", "h E l"}});
	CHECK(f.note(f.notes[2]).at("lyric") == Json{{"extender", true}});
	CHECK(f.note(f.notes[3]).contains("lyric") == false);

	// What an item leaves out stays; empty text takes the syllable away but not the language.
	run(f.client, "lyrics.set", {{"part", f.part}, {"lyrics", {{{"note", f.notes[0]}, {"text", "ha-"}}}}});
	CHECK(f.note(f.notes[0]).at("lyric") ==
		Json{{"text", "ha"}, {"hyphen", true}, {"language", "en"}, {"phonemes", "h E l"}});
	run(f.client, "lyrics.set", {{"part", f.part}, {"lyrics", {{{"note", f.notes[0]}, {"text", ""}}}}});
	CHECK(f.note(f.notes[0]).at("lyric") == Json{{"language", "en"}, {"phonemes", "h E l"}});

	// The notes' own commands take it too, as the editors copy notes with it.
	const Json added = run(f.client, "note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 5 * g_ticksPerQuarter}, {"length", 10}, {"pitch", 70}, {"velocity", 0.5},
					{"lyric", {{"text", "la"}}}}}}});
	CHECK(added.at("notes").at(0).at("lyric") == Json{{"text", "la"}});
	run(f.client, "note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[3]}, {"lyric", {{"text", "ti"}}}}}}});
	CHECK(f.note(f.notes[3]).at("lyric") == Json{{"text", "ti"}});

	CHECK_THAT(reject(f.client, "lyrics.set", {{"part", f.part}, {"lyrics", {{{"note", 9999}, {"text", "x"}}}}}),
		ContainsSubstring("no note"));
	CHECK_THAT(reject(f.client, "lyrics.set",
				   {{"part", f.part}, {"lyrics", {{{"note", f.notes[1]}, {"text", std::string(300, 'x')}}}}}),
		ContainsSubstring("256"));
}

TEST_CASE("lyrics.enter spreads typed text over the notes from one on", "[integration]")
{
	Fixture f;
	const Json changed = run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[1]}, {"text", "hel-lo _"}});
	CHECK(changed.at("notes").size() == 3);
	CHECK(changed.at("next").is_null()); // the last note got one
	CHECK(f.get().at(0).at("note") == f.notes[1]);
	CHECK(f.typed() == Strings{"hel-", "lo", "_"});

	// Too many syllables for the notes left: nothing changes.
	CHECK_THAT(reject(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[2]}, {"text", "a b c"}}),
		ContainsSubstring("3 syllables"));
	CHECK(f.typed() == Strings{"hel-", "lo", "_"});

	// A hyphen in front of a space, or alone, belongs to its syllable; the same text again changes nothing.
	run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "a-b- c  -"}});
	CHECK(f.typed() == Strings{"a-", "b-", "c", "-"});
	CHECK(run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "x y"}}).at("next") ==
		f.notes[2]);
	CHECK_THAT(reject(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "  "}}),
		ContainsSubstring("no syllable"));
	run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "a-b- c  -"}});
	const int64_t before = run(f.client, "history.get").at("position").get<int64_t>();
	CHECK(run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "a-b- c  -"}})
			.at("notes")
			.empty());
	CHECK(run(f.client, "history.get").at("position").get<int64_t>() == before);
}

TEST_CASE("lyrics.clear and lyrics.get work on a range of notes", "[integration]")
{
	Fixture f;
	run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "one two three four"}});
	CHECK(f.get({{"from", g_ticksPerQuarter}, {"to", 3 * g_ticksPerQuarter}}).size() == 2);
	CHECK(f.get({{"notes", {f.notes[3]}}}).at(0).at("text") == "four");
	CHECK(f.get().at(1) ==
		Json{{"note", f.notes[1]}, {"position", g_ticksPerQuarter}, {"typed", "two"}, {"text", "two"}});
	// Named out of order, the notes still come in the order of their starts.
	const Json named = f.get({{"notes", {f.notes[3], f.notes[0], f.notes[2]}}});
	REQUIRE(named.size() == 3);
	CHECK(named.at(0).at("note") == f.notes[0]);
	CHECK(named.at(1).at("note") == f.notes[2]);
	CHECK(named.at(2).at("note") == f.notes[3]);

	CHECK(run(f.client, "lyrics.clear", {{"part", f.part}, {"from", g_ticksPerQuarter}, {"to", 3 * g_ticksPerQuarter}})
			  .at("notes")
			  .size() == 2);
	CHECK(f.typed() == Strings{"one", "four"});
	run(f.client, "lyrics.clear", {{"part", f.part}, {"notes", {f.notes[3]}}});
	CHECK(f.typed() == Strings{"one"});
	run(f.client, "lyrics.clear", {{"part", f.part}});
	CHECK(f.get().empty());
	CHECK(f.note(f.notes[0]).contains("lyric") == false);
}

TEST_CASE("lyrics are undone and redone as one step each", "[integration]")
{
	Fixture f;
	run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "a b c d"}});
	run(f.client, "lyrics.clear", {{"part", f.part}, {"notes", {f.notes[1]}}});
	CHECK(f.typed() == Strings{"a", "c", "d"});
	run(f.client, "history.undo");
	CHECK(f.typed() == Strings{"a", "b", "c", "d"});
	run(f.client, "history.undo");
	CHECK(f.get().empty());
	run(f.client, "history.redo");
	CHECK(f.typed() == Strings{"a", "b", "c", "d"});

	// A note removed takes its syllable with it; undo brings both back.
	run(f.client, "note.remove", {{"part", f.part}, {"notes", {f.notes[1]}}});
	CHECK(f.typed() == Strings{"a", "c", "d"});
	run(f.client, "history.undo");
	CHECK(f.typed() == Strings{"a", "b", "c", "d"});
	CHECK(f.note(f.notes[1]).at("lyric") == Json{{"text", "b"}});
	run(f.client, "history.redo");
	CHECK(f.typed() == Strings{"a", "c", "d"});
}

TEST_CASE("lyrics move, copy, split, glue and quantize with their notes", "[integration]")
{
	Fixture f;
	run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "a b c d"}});

	// A note moved keeps its syllable; the notes' order in time decides the order of lyric entry.
	run(f.client, "note.set",
		{{"part", f.part}, {"notes", {{{"id", f.notes[0]}, {"position", 6 * g_ticksPerQuarter}}}}});
	CHECK(f.typed() == Strings{"b", "c", "d", "a"});

	// A part copied has the lyrics of its notes.
	const Json copied = run(f.client, "event.copy", {{"events", {f.part}}, {"delta", 16 * g_ticksPerQuarter}});
	const Json parts = run(f.client, "project.get").at("midiParts");
	REQUIRE(parts.size() == 2);
	int withLyrics = 0;
	for (const Json& note : parts.at(1).at("notes"))
		withLyrics += note.contains("lyric") ? 1 : 0;
	CHECK(withLyrics == 4);

	// A note cut in two: the syllable stays on the first and the rest holds it.
	run(f.client, "note.split",
		{{"part", f.part}, {"notes", {f.notes[1]}}, {"position", g_ticksPerQuarter + (g_ticksPerQuarter / 2)}});
	CHECK(f.typed() == Strings{"b", "_", "c", "d", "a"});
	// Glued again, it is the first one's.
	run(f.client, "note.glue", {{"part", f.part}, {"note", f.notes[1]}, {"next", f.get().at(1).at("note")}});
	CHECK(f.typed() == Strings{"b", "c", "d", "a"});

	// Quantizing changes the timing only: a note off the grid moves to it and keeps its syllable.
	const int64_t offGrid = (3 * g_ticksPerQuarter) + 10;
	run(f.client, "note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[3]}, {"position", offGrid}}}}});
	CHECK(f.note(f.notes[3]).at("position") == offGrid);
	run(f.client, "quantize.apply", {{"part", f.part}, {"settings", {{"grid", "1/16"}}}});
	CHECK(f.note(f.notes[3]).at("position") != offGrid);
	CHECK(f.note(f.notes[3]).at("lyric") == Json{{"text", "d"}});
	CHECK(f.typed() == Strings{"b", "c", "d", "a"});
}

TEST_CASE("lyrics are saved in the project file and a file without GNUbase's entry has none", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	run(f.client, "lyrics.set",
		{{"part", f.part},
			{"lyrics",
				{{{"note", f.notes[0]}, {"text", "hel-"}, {"language", "en"}, {"phonemes", "h E l"}},
					{{"note", f.notes[1]}, {"text", "lo"}}}}});
	const Json before = run(f.client, "project.get").at("midiParts");
	const std::string file = (dir.path() / "lyrics.dawproject").u8string();
	run(f.client, "project.save", {{"path", file}});

	run(f.client, "project.new");
	CHECK(run(f.client, "project.get").at("midiParts").empty());
	run(f.client, "project.load", {{"path", file}});
	CHECK(run(f.client, "project.get").at("midiParts") == before);

	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = (dir.path() / "other.dawproject").u8string();
	gnubase::test::writeZip(other, entries);
	run(f.client, "project.load", {{"path", other}});
	const Json loaded = run(f.client, "project.get").at("midiParts");
	REQUIRE(loaded.size() == 1);
	CHECK(loaded.at(0).at("notes").size() == 4);
	for (const Json& note : loaded.at(0).at("notes"))
		CHECK(note.contains("lyric") == false);
}

TEST_CASE("lyrics are the lyric events of a MIDI file", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	run(f.client, "lyrics.enter", {{"part", f.part}, {"from", f.notes[0]}, {"text", "hel-lo _ wor"}});
	const std::string path = (dir.path() / "lyrics.mid").u8string();
	run(f.client, "midiFile.export", {{"path", path}, {"ppq", 96}});

	std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
	const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	std::vector<std::tuple<int64_t, std::string>> written;
	for (const midifile::Track& track : midifile::read(bytes).tracks)
		for (const midifile::Event& event : track.events)
			if (event.status == midifile::g_statusMeta && event.meta == midifile::g_metaLyric)
				written.emplace_back(event.tick, std::string(event.data.begin(), event.data.end()));
	CHECK(written == std::vector<std::tuple<int64_t, std::string>>{{0, "hel-"}, {96, "lo"}, {192, "_"}, {288, "wor"}});

	// Read back, the events at the notes' starts are their syllables again, not events of their own.
	run(f.client, "project.new");
	run(f.client, "midiFile.import", {{"path", path}});
	const Json part = run(f.client, "project.get").at("midiParts").at(0);
	CHECK(part.at("controllers").empty());
	std::vector<Json> lyrics;
	for (const Json& note : part.at("notes"))
		lyrics.push_back(note.value("lyric", Json::object()));
	CHECK(lyrics ==
		std::vector<Json>{
			{{"text", "hel"}, {"hyphen", true}}, {{"text", "lo"}}, {{"extender", true}}, {{"text", "wor"}}});
}

TEST_CASE(
	"the syllables of a chord's notes of different lengths stay on their pitches through a MIDI file", "[integration]")
{
	// The reader gives notes in the order they end, the export writes the syllables by position and pitch: a chord of
	// pitch 60 for two beats ("ah") and pitch 64 for one beat ("oh") must come back as it went.
	const gnubase::test::TempDir dir;
	Fixture f;
	Json notes = Json::array();
	notes.push_back(
		{{"position", 4 * g_ticksPerQuarter}, {"length", 2 * g_ticksPerQuarter}, {"pitch", 60}, {"velocity", 0.5}});
	notes.push_back(
		{{"position", 4 * g_ticksPerQuarter}, {"length", g_ticksPerQuarter}, {"pitch", 64}, {"velocity", 0.5}});
	const Json chord = run(f.client, "note.add", {{"part", f.part}, {"notes", notes}});
	Json lyrics = Json::array();
	lyrics.push_back({{"note", chord.at("notes").at(0).at("id")}, {"text", "ah"}});
	lyrics.push_back({{"note", chord.at("notes").at(1).at("id")}, {"text", "oh"}});
	run(f.client, "lyrics.set", {{"part", f.part}, {"lyrics", lyrics}});
	const std::string path = (dir.path() / "chord.mid").u8string();
	run(f.client, "midiFile.export", {{"path", path}, {"ppq", 96}});
	run(f.client, "project.new");
	run(f.client, "midiFile.import", {{"path", path}});
	std::map<int, std::string> byPitch;
	const Json imported = run(f.client, "project.get").at("midiParts").at(0);
	for (const Json& note : imported.at("notes"))
		if (note.at("position") == 4 * g_ticksPerQuarter)
			byPitch[note.at("pitch").get<int>()] = note.value("lyric", Json::object()).value("text", std::string());
	CHECK(byPitch == std::map<int, std::string>{{60, "ah"}, {64, "oh"}});
}
