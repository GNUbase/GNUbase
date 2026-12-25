// SPDX-License-Identifier: GPL-3.0-or-later
// Drum maps in the engine (#129, docs/features/drum-editor.md): the project's maps and the GM Map, drumMap.add, set,
// remove, export and import, a track's map, playback and MIDI thru through the O-notes, channels and mutes, input
// through the I-notes, O-Note Conversion, and the drum editor's content and Drum-Map Link.
// tests/drumeditor_ui_tests.cpp drives the drum editor in the app.
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/drummaps.h"
#include "engine/midi/drumscore.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "platform/midi/dummyport.h"
#include "plugin/extensions.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
			part = call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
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

		Json maps() { return call("project.get").at("drumMaps"); }

		Json map(uint64_t id)
		{
			for (const Json& each : maps())
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		uint64_t gm() { return maps().at(0).at("id").get<uint64_t>(); }

		Json trackJson()
		{
			const Json project = call("project.get");
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == track)
					return each;
			return nullptr;
		}

		std::vector<Json> notes()
		{
			const Json project = call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
					return {each.at("notes").begin(), each.at("notes").end()};
			return {};
		}

		std::vector<engine::RenderNote> rendered() { return engine.renderSnapshots().acquire().channels.at(0).notes; }

		engine::Engine engine;
		engine::Client client{engine};
		uint64_t track = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("a new project has the GM Map, and drum maps are added, copied, changed and removed", "[unit]")
{
	Fixture f;
	// Initially only the GM Map (reference manual p. 1239): 128 sounds, named after General MIDI's percussion.
	Json maps = f.maps();
	REQUIRE(maps.size() == 1);
	const Json& gm = maps.at(0);
	CHECK(gm.at("name") == "GM Map");
	REQUIRE(gm.at("sounds").size() == 128);
	CHECK(gm.at("sounds").at(36) ==
		Json{{"pitch", 36}, {"name", "Bass Drum 1"}, {"snap", "1/16"}, {"mute", false}, {"iNote", 36}, {"oNote", 36},
			{"channel", 9}, {"output", ""}, {"displayNote", 65}, {"notehead", "default"}, {"voice", "down1"},
			{"instrumentType", "bassDrum"}, {"technique", "none"}});
	CHECK(gm.at("sounds").at(38).at("name") == "Acoustic Snare");
	CHECK(gm.at("sounds").at(42).at("name") == "Closed Hi-Hat");
	CHECK(gm.at("order").size() == 128);
	CHECK(gm.at("order").at(0) == 0);

	// New Map: "Empty Map" with sounds named Sound 1, Sound 2 and so on (p. 1236); New Copy copies a map.
	const Json empty = f.call("drumMap.add").at("map");
	CHECK(empty.at("name") == "Empty Map");
	CHECK(empty.at("sounds").at(0).at("name") == "Sound 1");
	CHECK(empty.at("sounds").at(127).at("name") == "Sound 128");
	CHECK(empty.at("sounds").at(5).at("channel").is_null()); // Any: the track's channel
	const Json copy = f.call("drumMap.add", {{"copy", f.gm()}, {"name", "My Kit"}}).at("map");
	CHECK(copy.at("name") == "My Kit");
	CHECK(copy.at("sounds") == gm.at("sounds"));
	CHECK(f.maps().size() == 3);

	// Every setting but the pitch can change (p. 1237).
	const auto id = copy.at("id").get<uint64_t>();
	const Json changed = f.call("drumMap.set",
							  {{"map", id}, {"name", "Kit"},
								  {"sounds",
									  {{{"pitch", 36}, {"name", "Kick"}, {"snap", "1/8"}, {"mute", true}, {"iNote", 40},
										  {"oNote", 24}, {"channel", nullptr}, {"output", "Drum Module"}}}}})
							 .at("map");
	CHECK(changed.at("name") == "Kit");
	CHECK(changed.at("sounds").at(36) ==
		Json{{"pitch", 36}, {"name", "Kick"}, {"snap", "1/8"}, {"mute", true}, {"iNote", 40}, {"oNote", 24},
			{"channel", nullptr}, {"output", "Drum Module"}, {"displayNote", 65}, {"notehead", "default"},
			{"voice", "down1"}, {"instrumentType", "bassDrum"}, {"technique", "none"}});
	CHECK(changed.at("sounds").at(38) == gm.at("sounds").at(38));
	Json order = Json::array();
	for (int pitch = 127; pitch >= 0; --pitch)
		order.push_back(pitch);
	CHECK(f.call("drumMap.set", {{"map", id}, {"order", order}}).at("map").at("order") == order);

	CHECK_THAT(f.fails("drumMap.set", {{"map", id}, {"sounds", {{{"pitch", 128}}}}}), ContainsSubstring("pitch"));
	CHECK_THAT(f.fails("drumMap.set", {{"map", id}, {"sounds", {{{"pitch", 1}, {"snap", "1/7"}}}}}),
		ContainsSubstring("snap"));
	CHECK_THAT(f.fails("drumMap.set", {{"map", id}, {"sounds", {{{"pitch", 1}, {"oNote", 200}}}}}),
		ContainsSubstring("oNote"));
	CHECK_THAT(f.fails("drumMap.set", {{"map", id}, {"sounds", {{{"pitch", 1}, {"channel", 16}}}}}),
		ContainsSubstring("channel"));
	CHECK_THAT(f.fails("drumMap.set", {{"map", id}, {"order", {1, 2, 3}}}), ContainsSubstring("order"));
	CHECK_THAT(f.fails("drumMap.set", {{"map", 999}, {"name", "x"}}), ContainsSubstring("no drum map 999"));

	// Each change is one undo step.
	f.call("history.undo");
	CHECK(f.map(id).at("order").at(0) == 0);
	f.call("history.undo");
	CHECK(f.map(id).at("name") == "My Kit");

	// A track uses a map; removing the map takes it from the track (p. 1239).
	CHECK(f.trackJson().at("drumMap") == 0);
	f.call("track.set", {{"track", f.track}, {"drumMap", id}});
	CHECK(f.trackJson().at("drumMap") == id);
	const auto audio = f.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	CHECK_THAT(f.fails("track.set", {{"track", audio}, {"drumMap", id}}), ContainsSubstring("MIDI and instrument"));
	CHECK_THAT(f.fails("track.set", {{"track", f.track}, {"drumMap", 999}}), ContainsSubstring("no drum map 999"));
	f.call("drumMap.remove", {{"map", id}});
	CHECK(f.map(id).is_null());
	CHECK(f.trackJson().at("drumMap") == 0);
	f.call("history.undo");
	CHECK(f.map(id).at("name") == "My Kit");
	CHECK(f.trackJson().at("drumMap") == id);
}

TEST_CASE("drum maps export to a file and import from it unchanged", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "kit.drm").u8string();
	const auto id =
		f.call("drumMap.add", {{"copy", f.gm()}, {"name", "Studio Kit & <Co>"}}).at("map").at("id").get<uint64_t>();
	Json order = Json::array();
	for (int pitch = 0; pitch < 128; ++pitch)
		order.push_back((pitch + 36) % 128);
	f.call("drumMap.set",
		{{"map", id}, {"order", order},
			{"sounds",
				{{{"pitch", 36}, {"name", "Kick \"Deep\""}, {"snap", "1/8T"}, {"mute", true}, {"iNote", 48},
					 {"oNote", 35}, {"channel", 2}, {"output", "Module"}, {"displayNote", 60}, {"notehead", "slash"},
					 {"voice", "up2"}, {"instrumentType", "none"}, {"technique", "rim"}},
					{{"pitch", 38}, {"snap", "1/4."}, {"channel", nullptr}}, {{"pitch", 0}, {"name", "Zero"}}}}});
	const Json before = f.map(id);
	f.call("drumMap.export", {{"map", id}, {"path", file}});
	std::ifstream in(std::filesystem::u8path(file));
	const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	CHECK_THAT(text, ContainsSubstring("<DrumMap>"));

	const Json imported = f.call("drumMap.import", {{"path", file}}).at("map");
	CHECK(imported.at("id") != id);
	Json expected = before;
	expected["id"] = imported.at("id");
	CHECK(imported == expected);
	CHECK(f.maps().size() == 3);
	f.call("history.undo"); // one undo step
	CHECK(f.maps().size() == 2);

	CHECK_THAT(f.fails("drumMap.import", {{"path", (dir.path() / "missing.drm").u8string()}}),
		ContainsSubstring("missing.drm"));
	{
		std::ofstream bad(dir.path() / "bad.drm");
		bad << "<Something/>";
	}
	CHECK_THAT(f.fails("drumMap.import", {{"path", (dir.path() / "bad.drm").u8string()}}),
		ContainsSubstring("isn't a drum map"));
	CHECK_THAT(f.fails("drumMap.export", {{"map", 999}, {"path", file}}), ContainsSubstring("no drum map 999"));
}

TEST_CASE("drum maps and the tracks' maps are saved and loaded with the project", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "drums.dawproject").u8string();
	const auto id = f.call("drumMap.add", {{"name", "Mine"}}).at("map").at("id").get<uint64_t>();
	f.call("drumMap.set", {{"map", id}, {"sounds", {{{"pitch", 40}, {"oNote", 41}, {"mute", true}}}}});
	f.call("track.set", {{"track", f.track}, {"drumMap", id}});
	const Json before = f.call("project.get");
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	const Json after = f.call("project.get");
	CHECK(after.at("drumMaps") == before.at("drumMaps"));
	CHECK(f.trackJson().at("drumMap") == id);
}

TEST_CASE("drum maps have score settings, which the GM Map gives every General MIDI sound", "[unit]")
{
	// Display Note, Noteheads, Voice, Instrument Type and Technique (reference manual p. 1237, #1838).
	Fixture f;
	const Json gm = f.maps().at(0).at("sounds");
	for (int pitch = 0; pitch < 128; ++pitch)
	{
		INFO(pitch << ": " << gm.at(pitch).dump());
		CHECK((gm.at(pitch).at("instrumentType") != "none") == (pitch >= 35 && pitch <= 81));
	}
	const auto score = [](const Json& sound)
	{
		return std::vector<Json>{sound.at("displayNote"), sound.at("notehead"), sound.at("voice"),
			sound.at("instrumentType"), sound.at("technique")};
	};
	CHECK(score(gm.at(37)) == std::vector<Json>{72, "x", "up1", "snareDrum", "sideStick"});
	CHECK(score(gm.at(44)) == std::vector<Json>{62, "x", "down1", "hiHat", "foot"});
	CHECK(score(gm.at(46)) == std::vector<Json>{79, "x", "up1", "hiHat", "open"});
	// The toms from the highest line down, each on its own.
	std::vector<int> toms;
	for (const int pitch : {50, 48, 47, 45, 43, 41})
		toms.push_back(gm.at(pitch).at("displayNote").get<int>());
	CHECK(toms == std::vector<int>{77, 76, 74, 71, 69, 67});

	// Empty Map's sounds have no instrument type, so that notation leaves them out, and their own pitch.
	const Json empty = f.call("drumMap.add").at("map");
	CHECK(score(empty.at("sounds").at(36)) == std::vector<Json>{36, "default", "up1", "none", "none"});
	const auto id = empty.at("id").get<uint64_t>();
	const Json changed = f.call("drumMap.set",
		{{"map", id},
			{"sounds",
				{{{"pitch", 36}, {"displayNote", 64}, {"notehead", "triangleUp"}, {"voice", "down2"},
					{"instrumentType", "surdo"}, {"technique", "mute"}}}}});
	CHECK(
		score(changed.at("map").at("sounds").at(36)) == std::vector<Json>{64, "triangleUp", "down2", "surdo", "mute"});
	CHECK(changed.at("map").at("sounds").at(37) == empty.at("sounds").at(37));
	for (const char* key : {"notehead", "voice", "instrumentType", "technique"})
		CHECK_THAT(f.fails("drumMap.set", {{"map", id}, {"sounds", {{{"pitch", 1}, {key, "wrong"}}}}}),
			ContainsSubstring(key));
	CHECK_THAT(f.fails("drumMap.set", {{"map", id}, {"sounds", {{{"pitch", 1}, {"displayNote", 128}}}}}),
		ContainsSubstring("displayNote"));
}

TEST_CASE("a drum sound's name says its score settings", "[unit]")
{
	const auto type = [](const std::string& name)
	{
		const engine::DrumScore score = engine::midi::drumScoreFor(name, 1);
		return score.instrumentType + " " + score.technique;
	};
	CHECK(type("KICK_01") == "bassDrum none");
	CHECK(type("BassDrum") == "bassDrum none");
	CHECK(type("HiHat Open") == "hiHat open");
	CHECK(type("Closed Hi-Hat") == "hiHat none");
	CHECK(type("Cross Stick") == "snareDrum sideStick");
	CHECK(type("Rim Shot") == "snareDrum rimShot");
	CHECK(type("Tom1") == "tom none");
	CHECK(type("Low Floor Tom") == "floorTom none");
	CHECK(type("Ride Bell") == "rideCymbal bell");
	CHECK(type("Handclap") == "handClap none");
	CHECK(type("Bottom") == "none none"); // only at the start of a word
	CHECK(type("") == "none none");
	CHECK(engine::midi::drumScoreFor("Sound 2", 1).displayNote == 1);
}

TEST_CASE("projects and drum map files from before the score settings get those their sounds' names say", "[unit]")
{
	Json project = engine::toJson(engine::newProject());
	Json& sounds = project.at("drumMaps").at(0).at("sounds");
	const Json gm = sounds;
	sounds.at(38)["name"] = "Mine";
	for (Json& sound : sounds)
		for (const char* key : {"displayNote", "notehead", "voice", "instrumentType", "technique"})
			sound.erase(key);
	const engine::Project loaded = engine::projectFromJson(project);
	const Json after = engine::toJson(loaded).at("drumMaps").at(0).at("sounds");
	CHECK(after.at(36) == gm.at(36));
	CHECK(after.at(38).at("instrumentType") == "none");
	CHECK(after.at(38).at("displayNote") == 38);

	const engine::DrumMap read = engine::midi::readDrumMapFile(
		R"(<DrumMap><list name="Map" type="list"><item><string name="Name" value="Snare"/></item>)"
		R"(<item><string name="Name" value="Kick"/><int name="DisplayNote" value="60"/>)"
		R"(<string name="Notehead" value="unknown"/><string name="Voice" value="up2"/></item></list></DrumMap>)");
	CHECK(read.sounds.at(0).score.instrumentType == "snareDrum");
	CHECK(read.sounds.at(1).score == engine::DrumScore{60, "default", "up2", "bassDrum", "none"});
	CHECK(read.sounds.at(2).score.instrumentType == "none");
}

TEST_CASE("a track's drum map plays its notes through the O-notes, channels and mutes", "[unit]")
{
	Fixture f;
	const auto id = f.call("drumMap.add", {{"copy", f.gm()}}).at("map").at("id").get<uint64_t>();
	f.call("drumMap.set",
		{{"map", id},
			{"sounds",
				{{{"pitch", 36}, {"oNote", 24}, {"channel", 3}}, {{"pitch", 38}, {"mute", true}},
					{{"pitch", 40}, {"channel", nullptr}}}}});
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 36}, {"velocity", 0.5}, {"channel", 5}},
					{{"position", 120}, {"length", 60}, {"pitch", 38}, {"velocity", 0.5}},
					{{"position", 240}, {"length", 60}, {"pitch", 40}, {"velocity", 0.5}, {"channel", 7}}}}});
	// Without a map the notes play as they are.
	std::vector<engine::RenderNote> notes = f.rendered();
	REQUIRE(notes.size() == 3);
	CHECK(notes[0].pitch == 36);
	CHECK(notes[0].channel == 5);

	f.call("track.set", {{"track", f.track}, {"drumMap", id}});
	notes = f.rendered();
	REQUIRE(notes.size() == 2); // the snare is muted
	CHECK(notes[0].pitch == 24);
	CHECK(notes[0].channel == 3);
	CHECK(notes[1].pitch == 40);
	CHECK(notes[1].channel == 7); // Any keeps the note's channel
	// The notes themselves keep their pitch.
	CHECK(f.notes().size() == 3);
}

TEST_CASE("notes played into a track with a drum map go through the I-notes", "[unit]")
{
	Fixture f;
	const auto id = f.call("drumMap.add", {{"copy", f.gm()}}).at("map").at("id").get<uint64_t>();
	// The bass drum's I-note is A1 (45); the low tom's own I-note moves away so that nothing else plays from 45.
	f.call("drumMap.set",
		{{"map", id}, {"sounds", {{{"pitch", 36}, {"iNote", 45}, {"snap", "1/8"}}, {{"pitch", 45}, {"iNote", 100}}}}});
	f.call("track.set", {{"track", f.track}, {"drumMap", id}});

	SECTION("step input, with the drum map's snap as the length")
	{
		f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
		const Json view =
			f.call("editor.set", {{"editor", "window"}, {"stepInput", true}, {"lengthQuantize", "drumMap"}});
		CHECK(view.at("lengthQuantize") == "drumMap");
		f.call("editor.input", {{"editor", "window"}, {"notes", {{{"pitch", 45}}, {{"pitch", 50}}}}});
		const std::vector<Json> notes = f.notes();
		REQUIRE(notes.size() == 2);
		CHECK(notes[0].at("pitch") == 36);
		CHECK(notes[0].at("length") == g_quarter / 2); // the bass drum's snap
		CHECK(notes[1].at("pitch") == 50);
		CHECK(notes[1].at("length") == g_quarter / 4); // the hi tom's: 1/16
	}
	SECTION("recording")
	{
		f.call("recording.add",
			{{"tracks",
				{{{"track", f.track}, {"takes", {{{"position", 0}, {"length", 48000}}}},
					{"notes", {{{"position", 0}, {"length", 1000}, {"pitch", 45}, {"velocity", 0.5}}}}}}}});
		const Json parts = f.call("project.get").at("midiParts");
		REQUIRE(parts.size() == 2);
		CHECK(parts.at(1).at("notes").at(0).at("pitch") == 36);
	}
	CHECK_THAT(f.fails("editor.set", {{"editor", "lower"}, {"lengthQuantize", "drum"}}), ContainsSubstring("drumMap"));
}

TEST_CASE("the drum editor is an editor content, and parts of a track with a drum map open in it", "[unit]")
{
	Fixture f;
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "drum"}}).at("content") ==
		"drum");
	f.call("editor.close", {{"editor", "window"}});
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}}).at("content") == "key");
	f.call("editor.close", {{"editor", "window"}});
	// Use Drum Editor when Drum Map is assigned (p. 1221).
	f.call("track.set", {{"track", f.track}, {"drumMap", f.gm()}});
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}}).at("content") == "drum");
	CHECK(f.call("editor.set", {{"editor", "window"}, {"content", "key"}}).at("content") == "key");
	// The drum editor's Pitch Visibility and its option, and Show Note Length (pp. 1223-1224, 1227, 1234).
	Json view = f.call("editor.get", {{"editor", "window"}});
	CHECK(view.at("pitchVisibility") == false);
	CHECK(view.at("reverseSounds") == false);
	CHECK(view.at("showNoteLength") == false);
	view = f.call("editor.set",
		{{"editor", "window"}, {"pitchVisibility", true}, {"reverseSounds", true}, {"showNoteLength", true}});
	CHECK(view.at("pitchVisibility") == true);
	CHECK(view.at("reverseSounds") == true);
	CHECK(view.at("showNoteLength") == true);
	// The grid type (p. 1227): Use Quantize, or Use Snap from Drum Map.
	CHECK(view.at("gridType") == "quantize");
	CHECK(f.call("editor.set", {{"editor", "window"}, {"gridType", "drumMap"}}).at("gridType") == "drumMap");
	CHECK(f.call("editor.set", {{"editor", "window"}, {"gridType", "zoom"}}).at("gridType") == "zoom"); // Adapt to Zoom
	CHECK_FALSE(f.client.call("editor.set", {{"editor", "window"}, {"gridType", "bar"}}).ok());
	// Not with the preference off; content still opens the drum editor.
	f.call("editor.close", {{"editor", "window"}});
	f.call("settings.set", {{"key", "editing.useDrumEditor"}, {"value", false}});
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}}).at("content") == "key");
	f.call("editor.close", {{"editor", "window"}});
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "drum"}}).at("content") ==
		"drum");
}

TEST_CASE("New Map and New Copy for a track give it the map in one undo step", "[unit]")
{
	Fixture f;
	const Json added = f.call("drumMap.add", {{"copy", f.gm()}, {"track", f.track}}).at("map");
	CHECK(added.at("name") == "GM Map Copy");
	CHECK(f.trackJson().at("drumMap") == added.at("id"));
	f.call("history.undo");
	CHECK(f.maps().size() == 1);
	CHECK(f.trackJson().at("drumMap") == 0);

	const auto audio = f.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	CHECK_THAT(f.fails("drumMap.add", {{"track", audio}}), ContainsSubstring("MIDI and instrument"));
	CHECK_THAT(f.fails("drumMap.add", {{"track", 999}}), ContainsSubstring("no track 999"));
	CHECK(f.maps().size() == 1);
}

TEST_CASE("a GNUbase entry with a note pitch beyond 0-127 or a channel beyond 0-15 doesn't load", "[integration]")
{
	const auto [key, value] = GENERATE(std::make_pair("pitch", 200), std::make_pair("channel", 16));
	INFO(key);
	Fixture f;
	f.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 36}, {"velocity", 0.5}}}}});
	const test::TempDir dir;
	const std::string file = (dir.path() / "pitch.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& part : extension.at("project").at("midiParts"))
		for (Json& note : part.at("notes"))
			note[key] = value;
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);
	// The GNUbase entry is damaged, so the project loads from project.xml, which has the note as it was.
	f.call("project.load", {{"path", file}});
	REQUIRE(f.notes().size() == 1);
	CHECK(f.notes()[0].at("pitch") == 36);
	CHECK(f.notes()[0].at("channel") == 0);
}

TEST_CASE("a track saved with gmNames before name lists loads with GM Default, and an unknown name list doesn't",
	"[integration]")
{
	const auto [entry, loaded] = GENERATE(std::make_pair(Json{{"gmNames", true}}, std::string("gm")),
		std::make_pair(Json{{"nameList", "other"}}, std::string("none")));
	INFO(entry.dump());
	Fixture f;
	f.call("track.set", {{"track", f.track}, {"nameList", "gm"}});
	const test::TempDir dir;
	const std::string file = (dir.path() / "names.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& track : extension.at("project").at("tracks"))
	{
		track.erase("nameList");
		track.update(entry);
	}
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);
	// An unknown name list damages the GNUbase entry, so the project loads from project.xml, which has none.
	f.call("project.load", {{"path", file}});
	f.track = f.call("project.get").at("tracks").at(0).at("id").get<uint64_t>();
	CHECK(f.trackJson().at("nameList") == loaded);
}

TEST_CASE("O-Note Conversion gives notes their sounds' O-notes as pitches", "[unit]")
{
	Fixture f;
	const auto id = f.call("drumMap.add", {{"copy", f.gm()}, {"track", f.track}}).at("map").at("id").get<uint64_t>();
	f.call("drumMap.set", {{"map", id}, {"sounds", {{{"pitch", 36}, {"oNote", 24}}, {{"pitch", 38}, {"oNote", 50}}}}});
	const Json added = f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 120}, {"length", 60}, {"pitch", 38}, {"velocity", 0.5}}}}});
	const auto pitches = [&f]
	{
		std::vector<int> result;
		for (const Json& note : f.notes())
			result.push_back(note.at("pitch").get<int>());
		return result;
	};
	// The selected notes, or all of the part's.
	const Json snare = added.at("notes").at(1).at("id");
	f.call("midi.oNoteConversion", {{"parts", {f.part}}, {"notes", {snare}}});
	CHECK(pitches() == std::vector<int>{36, 50});
	f.call("midi.oNoteConversion", {{"parts", {f.part}}});
	CHECK(pitches() == std::vector<int>{24, 50});
	f.call("history.undo");
	CHECK(pitches() == std::vector<int>{36, 50});
	// Notes of a track without a map keep their pitch.
	f.call("track.set", {{"track", f.track}, {"drumMap", 0}});
	f.call("midi.oNoteConversion", {{"parts", {f.part}}});
	CHECK(pitches() == std::vector<int>{36, 50});
}

namespace
{
	// The notes an instrument played: each its status byte and pitch.
	std::vector<std::vector<int>> notesPlayed(const Json& capture)
	{
		std::vector<std::vector<int>> notes;
		for (const Json& captured : capture.at("captured"))
		{
			const Json& bytes = captured.at("bytes");
			const int status = bytes.at(0).get<int>();
			if ((status & 0xF0) == 0x90 || (status & 0xF0) == 0x80)
				notes.push_back({status, bytes.at(1).get<int>()});
		}
		return notes;
	}
}

TEST_CASE("notes played live into a track with a drum map go through its I-notes and O-notes", "[integration]")
{
	// MIDI thru (reference manual pp. 1239-1240): an instrument track playing the note probe that monitors.
	engine::Engine engine(audio::makeBackends(), {}, std::vector<std::unique_ptr<midi::Backend>>());
	engine::Client client(engine);
	const auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json added = run("track.add", {{"type", "instrument"}});
	const Json track = added.at("track").at("id");
	const Json channel = added.at("channel").at("id");
	run("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"monitor", true}});
	const Json gm = run("project.get").at("drumMaps").at(0).at("id");
	const auto id = run("drumMap.add", {{"copy", gm}, {"track", track}}).at("map").at("id");
	// The bass drum (C1, 36) comes in from A1 (45) and plays B0 (35) on channel 4; the low tom gives 45 up.
	run("drumMap.set",
		{{"map", id},
			{"sounds",
				{{{"pitch", 36}, {"iNote", 45}, {"oNote", 35}, {"channel", 3}}, {{"pitch", 45}, {"iNote", 100}},
					{{"pitch", 38}, {"mute", true}}, {{"pitch", 40}, {"channel", nullptr}}}}});
	run("audio.render", {{"frames", 64}}); // the new graph
	run("midi.capture", {{"start", true}});
	const auto play = [&](int status, int pitch, bool sounds = false)
	{
		run("midi.inject",
			{{"channel", channel}, {"drumSounds", sounds},
				{"messages",
					{{{"position", 0}, {"bytes", {status, pitch, 100}}},
						{{"position", 0}, {"bytes", {status - 0x10, pitch, 0}}}}}});
		run("audio.render", {{"frames", 64}});
		return notesPlayed(run("midi.capture"));
	};
	CHECK(play(0x90, 45) == std::vector<std::vector<int>>{{0x93, 35}, {0x83, 35}});
	CHECK(play(0x90, 38).empty());                                                  // muted
	CHECK(play(0x91, 40) == std::vector<std::vector<int>>{{0x91, 40}, {0x81, 40}}); // Any: the note's channel
	CHECK(play(0x90, 42) == std::vector<std::vector<int>>{{0x99, 42}, {0x89, 42}}); // the GM Map's channel 10
	// The drum editor auditions a sound itself (p. 1236): with drumSounds the key is the sound's pitch, not an
	// I-note, so the low tom plays although its I-note is gone, and the low mid tom although the bass drum has its.
	run("drumMap.set", {{"map", id}, {"sounds", Json::array({{{"pitch", 47}, {"iNote", 45}}})}});
	run("audio.render", {{"frames", 64}});
	CHECK(play(0x90, 45) == std::vector<std::vector<int>>{{0x93, 35}, {0x83, 35}}); // the first sound with it
	CHECK(play(0x90, 45, true) == std::vector<std::vector<int>>{{0x99, 45}, {0x89, 45}});
	CHECK(play(0x90, 47, true) == std::vector<std::vector<int>>{{0x99, 47}, {0x89, 47}});
	CHECK(play(0x90, 36, true) == std::vector<std::vector<int>>{{0x93, 35}, {0x83, 35}});
	CHECK(play(0x90, 38, true).empty()); // muted
	// An insert above the divider that plays notes of its own keeps them the sounds themselves: the octave of the
	// low tom, not the bass drum whose I-note it is.
	run("channel.set",
		{{"channel", channel},
			{"midiInserts",
				{{"divider", 1}, {"slots", {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}}}}}});
	run("audio.render", {{"frames", 64}});
	CHECK(play(0x90, 45, true) == std::vector<std::vector<int>>{{0x99, 45}, {0x99, 57}, {0x89, 45}, {0x89, 57}});
	// So does the arpeggiator, with the note-off in a later block: a key released in the block it was pressed in
	// plays no step.
	run("channel.set",
		{{"channel", channel}, {"midiInserts", {{"divider", 1}, {"slots", {{{"effect", "arpeggiator"}}}}}}});
	run("audio.render", {{"frames", 64}});
	const auto inject = [&](int status)
	{
		run("midi.inject",
			{{"channel", channel}, {"drumSounds", true},
				{"messages", {{{"position", 0}, {"bytes", {status, 45, status >= 0x90 ? 100 : 0}}}}}});
		run("audio.render", {{"frames", 64}});
	};
	inject(0x90);
	inject(0x80);
	CHECK(notesPlayed(run("midi.capture")) == std::vector<std::vector<int>>{{0x99, 45}, {0x89, 45}});
	run("channel.set", {{"channel", channel}, {"midiInserts", {{"slots", {{{"effect", ""}}}}}}});
	run("audio.render", {{"frames", 64}});
	// Without the map they play as they come in.
	run("track.set", {{"track", track}, {"drumMap", 0}});
	run("audio.render", {{"frames", 64}});
	CHECK(play(0x90, 45) == std::vector<std::vector<int>>{{0x90, 45}, {0x80, 45}});
}

TEST_CASE("notes injected direct reach the instrument as they are, past the drum map, modifiers and MIDI effects",
	"[integration]")
{
	// The drum machine panel plays a pad itself at velocity 127 (reference manual p. 942, #1614): neither the track's
	// drum map nor its MIDI modifiers nor its MIDI inserts change the note.
	engine::Engine engine(audio::makeBackends(), {}, std::vector<std::unique_ptr<midi::Backend>>());
	engine::Client client(engine);
	const auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json added = run("track.add", {{"type", "instrument"}});
	const Json track = added.at("track").at("id");
	const Json channel = added.at("channel").at("id");
	run("channel.set",
		{{"channel", channel}, {"instrument", "noteProbe"}, {"modifiers", {{"transpose", 12}, {"velocityShift", -40}}},
			{"midiInserts", {{"slots", {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}}}}}});
	const Json gm = run("project.get").at("drumMaps").at(0).at("id");
	const auto map = run("drumMap.add", {{"copy", gm}, {"track", track}}).at("map").at("id");
	run("drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 38}, {"oNote", 40}, {"channel", 3}}}}});
	run("audio.render", {{"frames", 64}}); // the new graph
	run("midi.capture", {{"start", true}});
	const auto play = [&](bool direct)
	{
		run("midi.inject",
			{{"channel", channel}, {"drumSounds", true}, {"direct", direct},
				{"messages",
					{{{"position", 0}, {"bytes", {0x90, 38, 127}}}, {{"position", 0}, {"bytes", {0x80, 38, 0}}}}}});
		run("audio.render", {{"frames", 64}});
		std::vector<std::vector<int>> notes;
		const Json capture = run("midi.capture");
		for (const Json& captured : capture.at("captured"))
			if (const auto bytes = captured.at("bytes").get<std::vector<int>>(); (bytes.at(0) & 0xE0) == 0x80)
				notes.push_back(bytes);
		return notes;
	};
	// As a drum sound, the snare plays its O-note on its channel, transposed, softer, and with its octave.
	CHECK(play(false) == std::vector<std::vector<int>>{{0x93, 52, 87}, {0x93, 64, 87}, {0x83, 52, 0}, {0x83, 64, 0}});
	CHECK(play(true) == std::vector<std::vector<int>>{{0x90, 38, 127}, {0x80, 38, 0}});
}

TEST_CASE("the notes played in map to the first sound by pitch whose I-note they are", "[unit]")
{
	// The render snapshot maps MIDI thru with inputPitches, recording and step input with inputPitch (p. 1239): two
	// sounds sharing an I-note must give it to the same, the first by pitch, in both.
	engine::Project project;
	engine::DrumMap map = engine::midi::gmDrumMap();
	map.id = 5;
	map.sounds.at(60).iNote = 50;
	map.sounds.at(40).iNote = 50;
	map.sounds.at(50).iNote = 40;
	project.drumMaps[map.id] = map;
	engine::Track track;
	track.id = 7;
	track.drumMap = map.id;
	project.trackById[track.id] = track;
	const auto pitches = engine::midi::inputPitches(map);
	for (size_t played = 0; played < pitches.size(); ++played)
	{
		INFO(played);
		CHECK(pitches.at(played) == engine::midi::inputPitch(project, track.id, static_cast<uint8_t>(played)));
	}
	CHECK(pitches.at(50) == 40);
	CHECK(pitches.at(40) == 50);
}

TEST_CASE("Solo Instrument plays only the sounds of the drum editor's selected notes", "[unit]")
{
	Fixture f;
	const Json added = f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 120}, {"length", 60}, {"pitch", 38}, {"velocity", 0.5}},
					{{"position", 240}, {"length", 60}, {"pitch", 42}, {"velocity", 0.5}},
					{{"position", 360}, {"length", 60}, {"pitch", 38}, {"velocity", 0.5}}}}});
	const auto noteId = [&](size_t index) { return added.at("notes").at(index).at("id").get<uint64_t>(); };
	const auto pitches = [&]
	{
		std::vector<int> played;
		for (const engine::RenderNote& note : f.rendered())
			played.push_back(note.pitch);
		return played;
	};
	const auto revision = [&] { return f.call("project.revision"); };
	f.call("track.set", {{"track", f.track}, {"drumMap", f.gm()}});
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "drum"}});
	f.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", noteId(1)}}}}});
	CHECK(pitches() == std::vector<int>{36, 38, 42, 38}); // Solo Instrument is off

	// Saved first, so that the project stays as saved while Solo Instrument changes what plays.
	const test::TempDir dir;
	f.call("project.save", {{"path", (dir.path() / "solo.dawproject").u8string()}});
	REQUIRE(revision().at("modified") == false);
	const Json view = f.call("editor.set", {{"editor", "window"}, {"soloInstrument", true}});
	CHECK(view.at("soloInstrument") == true);
	CHECK(pitches() == std::vector<int>{38, 38}); // every note of the selected note's sound
	CHECK(revision().at("modified") == false);    // what plays changed, not the project

	f.call("editor.set",
		{{"editor", "window"},
			{"selection", {{{"part", f.part}, {"note", noteId(0)}}, {{"part", f.part}, {"note", noteId(2)}}}}});
	CHECK(pitches() == std::vector<int>{36, 42});
	// A selected note moved to another sound solos that one.
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", noteId(2)}, {"pitch", 38}}}}});
	CHECK(pitches() == std::vector<int>{36, 38, 38, 38});

	SECTION("nothing selected plays every sound")
	{
		f.call("editor.set", {{"editor", "window"}, {"selection", Json::array()}});
		CHECK(pitches().size() == 4);
	}
	SECTION("only the drum editor solos")
	{
		f.call("editor.set", {{"editor", "window"}, {"content", "key"}});
		CHECK(pitches().size() == 4);
	}
	SECTION("a closed editor solos nothing")
	{
		f.call("editor.close", {{"editor", "window"}});
		CHECK(pitches().size() == 4);
	}
	SECTION("it needs a drum map")
	{
		f.call("track.set", {{"track", f.track}, {"drumMap", 0}});
		CHECK(pitches().size() == 4);
	}
	SECTION("a map assigned after Solo Instrument went on solos the selected notes")
	{
		f.call("editor.set", {{"editor", "window"}, {"soloInstrument", false}});
		f.call("track.set", {{"track", f.track}, {"drumMap", 0}});
		f.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", noteId(0)}}}}});
		f.call("editor.set", {{"editor", "window"}, {"soloInstrument", true}});
		CHECK(pitches().size() == 4);
		f.call("track.set", {{"track", f.track}, {"drumMap", f.gm()}});
		CHECK(pitches() == std::vector<int>{36});
	}
	SECTION("turned off")
	{
		f.call("editor.set", {{"editor", "window"}, {"soloInstrument", false}});
		CHECK(pitches().size() == 4);
	}
}

TEST_CASE("Pitch Visibility's Show Drum Sounds with Events and a track's GM name list", "[unit]")
{
	Fixture f;
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "drum"}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("visibleSounds") == "all");
	CHECK(f.call("editor.set", {{"editor", "window"}, {"visibleSounds", "withEvents"}}).at("visibleSounds") ==
		"withEvents");
	CHECK_FALSE(f.client.call("editor.set", {{"editor", "window"}, {"visibleSounds", "used"}}).ok());

	// GM Default names the pitches without a drum map (p. 1239); saved with the project, undone like the map.
	CHECK(f.trackJson().at("nameList") == "none");
	f.call("track.set", {{"track", f.track}, {"nameList", "gm"}});
	CHECK(f.trackJson().at("nameList") == "gm");
	const test::TempDir dir;
	const std::string file = (dir.path() / "names.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	f.track = f.call("project.get").at("tracks").at(0).at("id").get<uint64_t>();
	CHECK(f.trackJson().at("nameList") == "gm");
	f.call("track.set", {{"track", f.track}, {"nameList", "none"}});
	f.call("history.undo");
	CHECK(f.trackJson().at("nameList") == "gm");
	CHECK_FALSE(f.client.call("track.set", {{"track", f.track}, {"nameList", "other"}}).ok());
	const auto audio = f.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	CHECK_THAT(f.fails("track.set", {{"track", audio}, {"nameList", "gm"}}), ContainsSubstring("name list"));
}

TEST_CASE("Show Drum Sounds in Use by Instrument has the sounds whose pads the drum machine plays", "[unit]")
{
	Fixture f;
	const auto open = [&](uint64_t track)
	{
		const auto part = f.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
		return f.call("editor.open", {{"editor", "window"}, {"parts", {part}}, {"content", "drum"}});
	};
	// p. 1234: only an instrument that can tell; the test's instrument track has no drum machine.
	CHECK(open(f.track).at("soundsInUse").is_null());
	CHECK(f.call("editor.set", {{"editor", "window"}, {"visibleSounds", "inUse"}}).at("visibleSounds") == "inUse");

	// A drum track's kit (drum.create).
	const Json drums = f.call("drum.create");
	const std::vector<int> kit = {36, 38, 39, 42, 44, 45, 46, 48, 49, 50, 56};
	CHECK(open(drums.at("track").at("id").get<uint64_t>()).at("soundsInUse").get<std::vector<int>>() == kit);

	// A MIDI track playing to it, through its drum map's O-notes.
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	f.call("channel.set", {{"channel", midi.at("channel")}, {"output", drums.at("channel").at("id")}});
	const auto map = f.call("drumMap.add", {{"copy", f.gm()}}).at("map").at("id").get<uint64_t>();
	f.call("drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 40}, {"oNote", 36}}, {{"pitch", 36}, {"oNote", 0}}}}});
	f.call("track.set", {{"track", midi.at("id")}, {"drumMap", map}});
	const auto inUse = open(midi.at("id").get<uint64_t>()).at("soundsInUse").get<std::vector<int>>();
	CHECK(std::find(inUse.begin(), inUse.end(), 40) != inUse.end());
	CHECK(std::find(inUse.begin(), inUse.end(), 36) == inUse.end());
	CHECK(std::find(inUse.begin(), inUse.end(), 38) != inUse.end());

	// The list hides the notes of the other sounds: they leave the selection, so that neither the editor's edits nor
	// Solo Instrument take them.
	const auto part = f.call("editor.get", {{"editor", "window"}}).at("activePart");
	const Json added = f.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 40}, {"velocity", 0.5}},
					{{"position", 120}, {"length", 60}, {"pitch", 36}, {"velocity", 0.5}}}}});
	const Json shown = {{"part", part}, {"note", added.at("notes").at(0).at("id")}};
	const Json hidden = {{"part", part}, {"note", added.at("notes").at(1).at("id")}};
	f.call("editor.set", {{"editor", "window"}, {"selection", {shown, hidden}}, {"visibleSounds", "all"}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("selection").size() == 2);
	const Json view =
		f.call("editor.set", {{"editor", "window"}, {"pitchVisibility", true}, {"visibleSounds", "inUse"}});
	CHECK(view.at("selection") == Json::array({shown}));
	CHECK(f.call("editor.set", {{"editor", "window"}, {"selection", {shown, hidden}}}).at("selection") ==
		Json::array({shown}));
}

TEST_CASE("Solo Instrument follows the sounds in use when the instrument's pads change", "[unit]")
{
	// p. 1234: a selected note whose sound Show Drum Sounds in Use by Instrument hides leaves the selection, also when
	// the pads change after it was selected, and then no longer solos its sound.
	Fixture f;
	const auto drums = f.call("drum.create").at("track").at("id").get<uint64_t>();
	f.call("track.set", {{"track", drums}, {"drumMap", f.gm()}});
	const auto part = f.call("midiPart.add", {{"track", drums}, {"position", 0}, {"length", g_bar}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	const Json added = f.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 120}, {"length", 60}, {"pitch", 38}, {"velocity", 0.5}}}}});
	const Json snare = {{"part", part}, {"note", added.at("notes").at(1).at("id")}};
	const auto pitches = [&]
	{
		std::vector<int> played;
		for (const engine::RenderChannel& channel : f.engine.renderSnapshots().acquire().channels)
			if (channel.track == drums)
				for (const engine::RenderNote& note : channel.notes)
					played.push_back(note.pitch);
		return played;
	};
	f.call("editor.open", {{"editor", "window"}, {"parts", {part}}, {"content", "drum"}});
	f.call("editor.set",
		{{"editor", "window"}, {"pitchVisibility", true}, {"visibleSounds", "inUse"}, {"selection", {snare}},
			{"soloInstrument", true}});
	CHECK(pitches() == std::vector<int>{38});

	f.call("drum.resetPad", {{"track", drums}, {"pad", 38}}); // the snare's pad plays nothing now
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("selection") == Json::array());
	CHECK(pitches() == std::vector<int>{36, 38});
	f.call("history.undo"); // its pad back, the note is selected again
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("selection") == Json::array({snare}));
	CHECK(pitches() == std::vector<int>{38});
}

TEST_CASE("Solo Instrument silences the other sounds played live too", "[integration]")
{
	// p. 1223 (#1838): what comes in through the I-notes plays only the soloed sounds, as the parts do; the drum
	// editor's auditions (drumSounds) still play every sound that isn't muted.
	engine::Engine engine(audio::makeBackends(), {}, std::vector<std::unique_ptr<midi::Backend>>());
	engine::Client client(engine);
	const auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json added = run("track.add", {{"type", "instrument"}});
	const Json track = added.at("track").at("id");
	const Json channel = added.at("channel").at("id");
	run("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"monitor", true}});
	// The snare's and the electric snare's I-notes swapped, so the solo goes by the sound an I-note plays.
	const Json map =
		run("drumMap.add", {{"copy", run("project.get").at("drumMaps").at(0).at("id")}}).at("map").at("id");
	run("drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 38}, {"iNote", 40}}, {{"pitch", 40}, {"iNote", 38}}}}});
	run("track.set", {{"track", track}, {"drumMap", map}});
	const Json part = run("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}}).at("part").at("id");
	const Json snare = run(
		"note.add", {{"part", part}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 38}, {"velocity", 0.5}}}}})
						   .at("notes")
						   .at(0)
						   .at("id");
	run("editor.open", {{"editor", "window"}, {"parts", {part}}, {"content", "drum"}});
	run("editor.set",
		{{"editor", "window"}, {"selection", {{{"part", part}, {"note", snare}}}}, {"soloInstrument", true}});
	run("audio.render", {{"frames", 64}}); // the new graph
	run("midi.capture", {{"start", true}});
	const auto play = [&](int pitch, bool sounds = false)
	{
		run("midi.inject",
			{{"channel", channel}, {"drumSounds", sounds},
				{"messages",
					{{{"position", 0}, {"bytes", {0x90, pitch, 100}}},
						{{"position", 0}, {"bytes", {0x80, pitch, 0}}}}}});
		run("audio.render", {{"frames", 64}});
		return notesPlayed(run("midi.capture"));
	};
	CHECK(play(36).empty());                                                        // the bass drum, soloed out
	CHECK(play(40) == std::vector<std::vector<int>>{{0x99, 38}, {0x89, 38}});       // the snare's I-note
	CHECK(play(38).empty());                                                        // the electric snare's
	CHECK(play(36, true) == std::vector<std::vector<int>>{{0x99, 36}, {0x89, 36}}); // auditioned
	run("editor.set", {{"editor", "window"}, {"soloInstrument", false}});
	run("audio.render", {{"frames", 64}});
	CHECK(play(36) == std::vector<std::vector<int>>{{0x99, 36}, {0x89, 36}});
	CHECK(play(38) == std::vector<std::vector<int>>{{0x99, 40}, {0x89, 40}});
}

TEST_CASE("updateSoloNotes asks the editor views for the soloed notes once", "[unit]")
{
	// #1838: it compared the source's answer with the project's and then asked again to publish it.
	engine::ProjectModel model;
	int calls = 0;
	using SoloNotes = std::vector<std::pair<engine::ObjectId, engine::ObjectId>>;
	model.setSoloNotesSource(
		[&calls]
		{
			++calls;
			return SoloNotes{{1, 2}};
		});
	model.updateSoloNotes();
	CHECK(calls == 1);
	CHECK(model.project().soloNotes == SoloNotes{{1, 2}});
	model.updateSoloNotes(); // unchanged: only the comparison
	CHECK(calls == 2);
}

TEST_CASE("the editor view names the active track's drum sounds", "[unit]")
{
	// p. 1239: the names the editors show, so that an MCP or Lua client has them too.
	Fixture f;
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}}).at("soundNames").is_null());
	f.call("track.set", {{"track", f.track}, {"nameList", "gm"}});
	Json names = f.call("editor.get", {{"editor", "window"}}).at("soundNames");
	REQUIRE(names.size() == 128);
	CHECK(names.at(36) == "Bass Drum 1");
	CHECK(names.at(0) == "");
	const auto map = f.call("drumMap.add", {{"name", "Kit"}}).at("map").at("id");
	f.call("track.set", {{"track", f.track}, {"drumMap", map}});
	names = f.call("editor.get", {{"editor", "window"}}).at("soundNames");
	CHECK(names.at(36) == "Sound 37");

	// The pads' names (#1838, p. 1239): those of the drum machine the track plays, for the pads that play something;
	// null for an instrument without pads.
	f.call("track.set", {{"track", f.track}, {"drumMap", 0}, {"nameList", "pads"}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("soundNames").is_null());
	const Json drums = f.call("drum.create");
	const auto drumTrack = drums.at("track").at("id").get<uint64_t>();
	f.call("drum.setPad", {{"track", drumTrack}, {"pad", 38}, {"name", "Snare"}});
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	f.call("channel.set", {{"channel", midi.at("channel")}, {"output", drums.at("channel").at("id")}});
	f.call("track.set", {{"track", midi.at("id")}, {"nameList", "pads"}});
	f.call("track.set", {{"track", drumTrack}, {"nameList", "pads"}});
	for (const uint64_t track : {drumTrack, midi.at("id").get<uint64_t>()})
	{
		const auto part = f.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}}).at("part");
		f.call("editor.open", {{"editor", "window"}, {"parts", {part.at("id")}}});
		names = f.call("editor.get", {{"editor", "window"}}).at("soundNames");
		REQUIRE(names.size() == 128);
		CHECK(names.at(38) == "Snare");
		CHECK(names.at(36) == "Bass Drum 1"); // the default kit's pads go by their General MIDI sounds
		CHECK(names.at(37) == "");            // plays nothing
	}
}

TEST_CASE("a MIDI device's patches name a track's drum sounds", "[unit]")
{
	// p. 1239: the device the track plays, its patches by program from the bank its MIDI channel uses.
	Fixture f;
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	const auto midiTrack = midi.at("id").get<uint64_t>();
	const auto channel = midi.at("channel").get<uint64_t>();
	const auto part = f.call("midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", g_bar}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	f.call("editor.open", {{"editor", "window"}, {"parts", {part}}});
	f.call("track.set", {{"track", midiTrack}, {"nameList", "device"}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("soundNames").is_null());

	const Json banks = Json::array({Json{{"name", "Kit"},
										{"patches",
											Json::array({Json{{"name", "Deep Kick"}, {"program", 36}},
												Json{{"name", "Tight Snare"}, {"program", 38}}})}},
		Json{{"name", "Alt"},
			{"patches",
				Json::array(
					{Json{{"name", "Other Kick"}, {"program", 36}}, Json{{"name", "Rim"}, {"program", 37}}})}}});
	f.call("midiDevice.install", {{"name", "Drum Module"}});
	f.call("midiDevice.set", {{"name", "Drum Module"}, {"banks", banks}});
	f.call("channel.set", {{"channel", channel}, {"device", "Drum Module"}});
	Json names = f.call("editor.get", {{"editor", "window"}}).at("soundNames");
	REQUIRE(names.size() == 128);
	CHECK(names.at(0) == "");
	CHECK(names.at(36) == "Deep Kick");
	CHECK(names.at(37) == "Rim");
	CHECK(names.at(38) == "Tight Snare");
	// The bank Bank Assignment gives the track's MIDI channel, else all banks.
	f.call("midiDevice.set", {{"name", "Drum Module"}, {"banks", banks}, {"bankAssignment", {{"10", 1}}}});
	f.call("channel.set", {{"channel", channel}, {"midiChannel", 9}});
	names = f.call("editor.get", {{"editor", "window"}}).at("soundNames");
	CHECK(names.at(36) == "Other Kick");
	CHECK(names.at(37) == "Rim");
	CHECK(names.at(38) == "");
	// A device that isn't installed names none, and the choice is saved with the project.
	f.call("midiDevice.remove", {{"name", "Drum Module"}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("soundNames").is_null());
	const test::TempDir dir;
	const std::string file = (dir.path() / "device-names.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	const Json saved = f.call("project.get");
	Json savedTrack;
	for (const Json& track : saved.at("tracks"))
		if (track.at("type") == "midi")
			savedTrack = track;
	CHECK(savedTrack.at("nameList") == "device");
}

TEST_CASE("Create Drum Map from Instrument makes a map of the sounds the drum machine plays", "[unit]")
{
	Fixture f;
	const Json drums = f.call("drum.create", {{"name", "Kit"}});
	const auto drumTrack = drums.at("track").at("id").get<uint64_t>();
	f.call("drum.setPad", {{"track", drumTrack}, {"pad", 36}, {"name", "Thump"}});

	// A drum track: the pads that play something at the top, named as they are, each on its own note.
	const Json added = f.call("drumMap.fromInstrument", {{"track", drumTrack}}).at("map");
	CHECK(added.at("name") == "Kit");
	const std::vector<int> kit = {36, 38, 39, 42, 44, 45, 46, 48, 49, 50, 56};
	const auto order = added.at("order").get<std::vector<int>>();
	CHECK(std::vector<int>(order.begin(), order.begin() + 11) == kit);
	CHECK(std::set<int>(order.begin(), order.end()).size() == 128);
	CHECK(added.at("sounds").at(36).at("name") == "Thump");
	CHECK(added.at("sounds").at(38).at("name") == "Acoustic Snare");
	CHECK(added.at("sounds").at(38).at("oNote") == 38);
	// The instrument types are mapped (p. 1237): by the sounds' names, or for a name that says none by General MIDI's
	// sound on the note; the other pitches have none.
	CHECK(added.at("sounds").at(38).at("instrumentType") == "snareDrum");
	CHECK(added.at("sounds").at(36).at("instrumentType") == "bassDrum");
	CHECK(added.at("sounds").at(36).at("voice") == "down1");
	CHECK(added.at("sounds").at(37).at("instrumentType") == "none");
	CHECK(added.at("sounds").at(37).at("name") == "Sound 38");
	CHECK(f.map(added.at("id").get<uint64_t>()) == added);
	f.call("history.undo");
	CHECK(f.maps().size() == 1);

	// A MIDI track playing to the drum track, which then uses the map in the same undo step.
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	f.call("channel.set", {{"channel", midi.at("channel")}, {"output", drums.at("channel").at("id")}});
	const auto midiTrack = midi.at("id").get<uint64_t>();
	const Json used = f.call("drumMap.fromInstrument", {{"track", midiTrack}, {"use", true}}).at("map");
	CHECK(used.at("name") == "Kit");
	f.track = midiTrack;
	CHECK(f.trackJson().at("drumMap") == used.at("id"));
	f.call("history.undo");
	CHECK(f.trackJson().at("drumMap") == 0);
	CHECK(f.maps().size() == 1);

	// Refused: an instrument that can't tell, no sounds, no track and an audio track.
	const auto plain = f.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	CHECK_THAT(f.fails("drumMap.fromInstrument", {{"track", plain}}), ContainsSubstring("tells its sounds"));
	f.call("drum.create", {{"name", "Empty"}, {"kit", false}});
	const Json tracks = f.call("project.get").at("tracks");
	CHECK_THAT(f.fails("drumMap.fromInstrument", {{"track", tracks.back().at("id")}}), ContainsSubstring("no sounds"));
	CHECK_THAT(f.fails("drumMap.fromInstrument", {{"track", 999}}), ContainsSubstring("no track 999"));
	const auto audio = f.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	CHECK_THAT(f.fails("drumMap.fromInstrument", {{"track", audio}}), ContainsSubstring("MIDI and instrument"));
	CHECK(f.maps().size() == 1);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("a plugin instrument's named keys are its sounds in use", "[integration]")
{
	// p. 1234: the test synth names a kick on 36 and a snare on 38 (NoteNames), here without a host process.
	Fixture f;
	f.engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:synth";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.synth";
	descriptor.name = "GNUbase Test Synth";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"instrument"};
	f.engine.pluginManager().noteLoaded({"test:synth", "", "GNUbase"}, descriptor);
	f.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	f.call("track.set", {{"track", f.track}, {"name", "Kit"}, {"nameList", "pads"}});
	const Json opened = f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "drum"}});
	CHECK(opened.at("soundsInUse").is_null());

	// The plugin is made on its own thread: the open editor announces its view once the names are there.
	const Json channel = f.trackJson().at("channel");
	f.call("channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
	const auto announced = gnubase::test::waitForEvent(
		f.client, "editor.changed", [](const Json& view) { return view.at("soundsInUse").is_array(); });
	REQUIRE(announced.has_value());
	const Json view = announced.value_or(Json());
	CHECK(view.at("soundsInUse") == Json::array({36, 38}));
	CHECK(view.at("soundNames").at(36) == "Kick");
	CHECK(view.at("soundNames").at(38) == "Snare");
	CHECK(view.at("soundNames").at(40) == "");

	// Create Drum Map from Instrument (p. 1238), for a MIDI track playing to it.
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	f.call("channel.set", {{"channel", midi.at("channel")}, {"output", channel}});
	const Json map = f.call("drumMap.fromInstrument", {{"track", midi.at("id")}}).at("map");
	CHECK(map.at("name") == "Kit");
	CHECK(map.at("sounds").at(36).at("name") == "Kick");
	CHECK(map.at("sounds").at(38).at("name") == "Snare");
	CHECK(map.at("order").at(0) == 36);
	CHECK(map.at("order").at(1) == 38);
	CHECK(map.at("order").at(2) == 0);

	// A preset that names other keys brings them too: the plugin asks for its rescan while the load is pending.
	const Json loading = f.call("plugin.loadPreset", {{"slot", channel}, {"name", "Soft"}, {"key", "soft"}});
	// The view may be announced before the job: waiting for the job first would drop the event.
	const auto other = gnubase::test::waitForEvent(f.client, "editor.changed",
		[](const Json& changed) { return changed.at("soundsInUse") == Json::array({36, 37}); });
	REQUIRE(other.has_value());
	REQUIRE(gnubase::test::waitForJob(f.client, loading.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(other.value_or(Json()).at("soundNames").at(36) == "Brush Kick");
	CHECK(other.value_or(Json()).at("soundNames").at(37) == "Rim");

	// Another instrument's names don't count.
	f.call("channel.set", {{"channel", channel}, {"instrument", ""}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("soundsInUse").is_null());
}

TEST_CASE("a plugin instrument that only reports changed key names brings its new sounds", "[integration]")
{
	// The patch synth names a key after the patch its editor chooses and tells that with HostNoteNames alone.
	const bool hosted = GENERATE(false, true);
	CAPTURE(hosted);
	Fixture f;
	if (hosted)
		f.engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	else
		f.engine.setRenderPluginFactory(
			[](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
			{ return gnubase::testformat::createTestPlugin(plugin, host); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:patchsynth";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.patchsynth";
	descriptor.name = "GNUbase Test Patch Synth";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"instrument"};
	f.engine.pluginManager().noteLoaded({"test:patchsynth", "", "GNUbase"}, descriptor);
	f.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	f.call("track.set", {{"track", f.track}, {"nameList", "pads"}});
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "drum"}});
	const Json channel = f.trackJson().at("channel");
	f.call("channel.set", {{"channel", channel}, {"instrument", "test:patchsynth"}});
	const auto sounds = [&f](const Json& keys)
	{
		return gnubase::test::waitForEvent(
			f.client, "editor.changed", [&keys](const Json& view) { return view.at("soundsInUse") == keys; });
	};
	REQUIRE(sounds(Json::array({36, 38})).has_value());

	f.call("plugin.openEditor", {{"slot", channel}});
	const auto announced = sounds(Json::array({41}));
	REQUIRE(announced.has_value());
	CHECK(announced.value_or(Json()).at("soundNames").at(41) == "Patch 1");
}
#endif

TEST_CASE("a plugin instrument without parameters takes its key names back", "[integration]")
{
	// It names a kick until forget, which it reports with HostNoteNames alone.
	class NamedKick final : public gnubase::plugin::Plugin, public gnubase::plugin::NoteNames
	{
	public:
		explicit NamedKick(gnubase::plugin::Host& host) : m_host(host) {}
		void forget()
		{
			m_named = false;
			gnubase::plugin::extension<gnubase::plugin::HostNoteNames>(m_host)->noteNamesChanged();
		}
		const gnubase::plugin::Descriptor& descriptor() const override
		{
			static const gnubase::plugin::Descriptor descriptor{
				"test:kick", "test", "kick", "Kick", "GNUbase", "1", {"instrument"}};
			return descriptor;
		}
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& /*process*/) noexcept override
		{
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::NoteNames>(this, id);
		}
		std::vector<gnubase::plugin::NoteName> noteNames() override
		{
			if (!m_named)
				return {};
			return {gnubase::plugin::NoteName{"Kick", -1, -1, 36}};
		}

	private:
		gnubase::plugin::Host& m_host;
		bool m_named = true;
	};

	NamedKick* kick = nullptr; // on the plugin job thread
	Fixture f;
	f.engine.setRenderPluginFactory(
		[&kick](const std::string& /*plugin*/, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{
			auto plugin = std::make_unique<NamedKick>(host);
			kick = plugin.get();
			return plugin;
		});
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:kick";
	descriptor.format = "test";
	descriptor.formatId = "kick";
	descriptor.name = "Kick";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"instrument"};
	f.engine.pluginManager().noteLoaded({"test:kick", "", "GNUbase"}, descriptor);
	f.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	f.call("track.set", {{"track", f.track}, {"nameList", "pads"}});
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "drum"}});
	f.call("channel.set", {{"channel", f.trackJson().at("channel")}, {"instrument", "test:kick"}});
	REQUIRE(gnubase::test::waitForEvent(f.client, "editor.changed",
		[](const Json& view)
		{
			return view.at("soundsInUse") == Json::array({36});
		}).has_value());

	f.engine.pluginHosts().run([&kick] { kick->forget(); }).get();
	const auto announced = gnubase::test::waitForEvent(
		f.client, "editor.changed", [](const Json& view) { return view.at("soundsInUse").is_null(); });
	REQUIRE(announced.has_value());
	CHECK(announced.value_or(Json()).at("soundNames").is_null());
}
