// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/document.h"
#include "engine/document/projectrules.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	// 120 BPM at 48 kHz: project ticks per quarter note, and per tick of 480 to a quarter note.
	constexpr int64_t g_beatTicks = 1720320;
	constexpr int64_t g_tick = g_beatTicks / 480;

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

	Json filter(const char* target, const char* condition, Json p1 = "", double p2 = 0.0)
	{
		return {{"target", target}, {"condition", condition}, {"parameter1", std::move(p1)}, {"parameter2", p2}};
	}

	Json action(const char* target, const char* operation, Json p1 = "", Json p2 = 0)
	{
		return {
			{"target", target}, {"operation", operation}, {"parameter1", std::move(p1)}, {"parameter2", std::move(p2)}};
	}

	Json rules(std::vector<Json> filters, const char* function, std::vector<Json> actions = {})
	{
		return {{"filters", Json(std::move(filters))}, {"function", function}, {"actions", Json(std::move(actions))}};
	}

	Json readJson(const std::filesystem::path& path)
	{
		std::ifstream in(path);
		return Json::parse(in);
	}

	// A folder with an audio track "Vocals" in it, a MIDI track "Keys" with a part of notes at a quarter note and an
	// empty muted one at two, and a marker track with a cycle marker from a quarter note to two.
	struct Fixture
	{
		explicit Fixture(const std::filesystem::path& settings = {}) : engine(gnubase::audio::makeBackends(), settings)
		{
			folder = add({{"type", "folder"}, {"name", "Band"}});
			vocals = add({{"type", "audio"}, {"name", "Vocals"}, {"parent", folder}});
			keys = add({{"type", "midi"}, {"name", "Keys"}});
			full = part(1, "Chords");
			run(client, "note.add",
				{{"part", full},
					{"notes",
						Json::array({{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.8}}})}});
			empty = part(2, "Empty");
			run(client, "event.set", {{"events", {empty}}, {"mute", true}});
			markers = add({{"type", "marker"}, {"timeBase", "musical"}});
			marker = run(client, "marker.add",
				{{"type", "cycle"}, {"track", markers}, {"position", g_beatTicks}, {"end", 2 * g_beatTicks},
					{"name", "Verse"}})
						 .at("marker")
						 .at("id")
						 .get<ObjectId>();
		}

		ObjectId add(const Json& parameters)
		{
			return run(client, "track.add", parameters).at("track").at("id").get<ObjectId>();
		}

		ObjectId part(int beat, const char* name)
		{
			return run(client, "midiPart.add",
				{{"track", keys}, {"position", beat * g_beatTicks}, {"length", g_beatTicks}, {"name", name}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		}

		// An audio event on the audio track at a beat. They share a clip.
		ObjectId audio(int beat)
		{
			if (clip == 0)
			{
				const Json media = run(client, "media.add",
					{{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
									   .at("media");
				clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<ObjectId>();
			}
			return run(client, "audioEvent.add",
				{{"track", vocals}, {"clip", clip}, {"position", beat * g_beatTicks}, {"length", 24000}})
				.at("event")
				.at("id")
				.get<ObjectId>();
		}

		ObjectId audioPart(const std::vector<ObjectId>& events)
		{
			return run(client, "event.toPart", {{"events", events}}).at("events").at(0).get<ObjectId>();
		}

		Json find(const Json& parameters) { return run(client, "project.findByRules", parameters); }

		Json object(const char* list, ObjectId id)
		{
			const Json project = run(client, "project.get");
			for (const Json& item : project.at(list))
				if (item.at("id") == id)
					return item;
			return nullptr;
		}

		Engine engine;
		Client client{engine};
		ObjectId folder = 0;
		ObjectId vocals = 0;
		ObjectId keys = 0;
		ObjectId full = 0;
		ObjectId empty = 0;
		ObjectId markers = 0;
		ObjectId marker = 0;
		ObjectId clip = 0;
	};

	// The filters that find every part and event.
	std::vector<Json> partsAndEvents()
	{
		Json parts = filter("containerType", "equal", "part");
		parts["join"] = "or";
		return {std::move(parts), filter("containerType", "equal", "event")};
	}

	// The marker tracks marker.trackActivated announced to a client since it last looked, in order.
	std::vector<ObjectId> activatedMarkerTracks(Client& client)
	{
		std::vector<ObjectId> tracks;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				if (event->name == "marker.trackActivated")
					tracks.push_back(event->data.at("track").get<ObjectId>());
		return tracks;
	}
}

TEST_CASE("Audio project rules do not match or delete standalone instrument returns", "[unit]")
{
	Fixture fixture;
	const ObjectId rack = fixture.add({{"type", "rackInstrument"}, {"instrument", "testSynth"}});
	const Json audio = {{"rules", rules({filter("mediaType", "equal", "audio")}, "delete")}};
	CHECK(fixture.find(audio).at("tracks") == Json{fixture.vocals});
	run(fixture.client, "project.applyRules", audio);
	CHECK(fixture.object("tracks", fixture.vocals).is_null());
	CHECK(!fixture.object("tracks", rack).is_null());
	run(fixture.client, "history.undo");
	CHECK(!fixture.object("tracks", fixture.vocals).is_null());
	CHECK(!fixture.object("tracks", rack).is_null());
}

TEST_CASE("project rules as JSON: factory presets round-trip, and wrong rules are refused", "[unit]")
{
	for (const ProjectRulePreset& preset : factoryProjectRulePresets())
	{
		INFO(preset.name);
		CHECK(projectRulesFromJson(toJson(preset.rules)) == preset.rules);
	}
	const Json commands = {{"pre", Json::array({{{"command", "edit.selectAll"}}})},
		{"post", Json::array({{{"command", "history.undo"}, {"parameters", {{"steps", 1}}}}})}};
	Json withCommands = rules({}, "select");
	withCommands.update(commands);
	const ProjectRules parsed = projectRulesFromJson(withCommands);
	REQUIRE(parsed.pre.size() == 1);
	CHECK(parsed.post.at(0).parameters == Json{{"steps", 1}});
	CHECK(toJson(parsed).at("post") == commands.at("post"));

	const auto refused = [](const Json& json)
	{
		try
		{
			projectRulesFromJson(json);
		}
		catch (const std::invalid_argument& error)
		{
			return std::string(error.what());
		}
		return std::string("accepted");
	};
	CHECK_THAT(refused(rules({filter("mediaType", "contains", "audio")}, "select")),
		ContainsSubstring("no condition contains"));
	CHECK_THAT(refused(rules({filter("mediaType", "equal", "video")}, "select")), ContainsSubstring("no media type"));
	CHECK_THAT(
		refused(rules({filter("property", "propertyIsSet", "isPurple")}, "select")), ContainsSubstring("no property"));
	CHECK_THAT(refused(rules({filter("position", "less", "x")}, "select")), ContainsSubstring("must be a number"));
	// The conditions that need the transport are for positions, and the time base for positions and lengths.
	CHECK_THAT(refused(rules({filter("length", "insideCycle", 0)}, "select")), ContainsSubstring("no condition"));
	Json inSeconds = filter("position", "equal", 0.5);
	inSeconds["timeBase"] = "seconds";
	const ProjectRules timed = projectRulesFromJson(rules({inSeconds}, "select"));
	REQUIRE(timed.filters.size() == 1);
	CHECK(timed.filters[0].timeBase == midi::LogicalTimeBase::Seconds);
	CHECK(toJson(timed).at("filters").at(0).at("timeBase") == "seconds");
	Json nameInSeconds = filter("name", "equal", "x");
	nameInSeconds["timeBase"] = "seconds";
	CHECK_THAT(refused(rules({nameInSeconds}, "select")),
		ContainsSubstring("time base is for the position and the length only"));
	Json open = filter("containerType", "equal", "part");
	open["open"] = 1;
	CHECK_THAT(refused(rules({open}, "select")), ContainsSubstring("not closed"));
	// Brackets nest at most 3 deep, as the MIDI rules' do (#1143).
	Json deep = filter("containerType", "equal", "part");
	deep["open"] = 3;
	Json deeper = filter("containerType", "equal", "part");
	deeper["open"] = 1;
	deeper["close"] = 3;
	Json last = filter("containerType", "equal", "part");
	last["close"] = 1;
	CHECK_THAT(refused(rules({deep, deeper, last}, "select")), ContainsSubstring("nest at most 3 deep"));
	deeper["open"] = 0;
	deeper["close"] = 2;
	CHECK(refused(rules({deep, deeper, last}, "select")) == "accepted");
	CHECK_THAT(refused(rules({}, "transform", {action("name", "add", "x")})), ContainsSubstring("no operation add"));
	// Trim changes the values of automation points in dB with five operations: the others change nothing, so the
	// rules are refused rather than finding the points and leaving them as they are (p. 1443).
	for (const char* operation : {"multiplyBy", "divideBy", "roundBy", "setRandom", "setRelativeRandom"})
	{
		INFO(operation);
		CHECK_THAT(refused(rules({}, "transform", {action("trim", operation, 2.0)})),
			ContainsSubstring("trim has no operation " + std::string(operation)));
	}
	for (const char* operation : {"add", "subtract", "setFixed", "incrementVolume", "decrementVolume"})
	{
		INFO(operation);
		CHECK(refused(rules({}, "transform", {action("trim", operation, 3.0)})) == "accepted");
	}
	CHECK_THAT(refused(rules({}, "transform", {action("trackOperation", "mute", "maybe")})),
		ContainsSubstring("on, off or toggle"));
	Json many = rules({}, "select");
	many["pre"] = Json::array();
	for (int i = 0; i < 5; ++i)
		many["pre"].push_back({{"command", "edit.selectAll"}});
	CHECK(refused(many) != "accepted");
}

TEST_CASE("the project rule commands tell callers how deep brackets nest", "[integration]")
{
	// The generated Lua and MCP references show the refusal callers can get (#1203).
	const Fixture f;
	std::vector<std::string> described;
	for (const CommandInfo& info : f.engine.commands())
		if (info.description.find("nest at most 3 deep") != std::string::npos)
			described.push_back(info.name);
	for (const char* name : {"project.applyRules", "project.findByRules"})
	{
		INFO(name);
		CHECK(std::find(described.begin(), described.end(), name) != described.end());
	}
}

TEST_CASE("project.findByRules finds tracks, parts and events", "[integration]")
{
	Fixture f;
	using Ids = std::vector<ObjectId>;
	const auto found = [&f](const Json& parameters, const char* list)
	{ return f.find(parameters).at(list).get<Ids>(); };

	CHECK(found({{"preset", "Select/MIDI parts"}}, "events") == Ids{f.full, f.empty});
	CHECK(found({{"preset", "Select/MIDI parts"}}, "tracks").empty());
	CHECK(found({{"preset", "Select/Muted parts and events"}}, "events") == Ids{f.empty});
	CHECK(found({{"preset", "Select/Tracks named Vocals"}}, "tracks") == Ids{f.vocals});
	CHECK(found({{"preset", "Select/Parts of the selected tracks"}, {"selected", {f.keys}}}, "events") ==
		Ids{f.full, f.empty});
	CHECK(found({{"preset", "Select/Parts of the selected tracks"}}, "events").empty());
	// Tracks from top to bottom; a folder is a container of its own.
	CHECK(found({{"rules", rules({filter("containerType", "allTypes")}, "select")}}, "tracks") ==
		Ids{f.folder, f.vocals, f.keys, f.markers});
	CHECK(found({{"rules", rules({filter("containerType", "equal", "track")}, "select")}}, "tracks") ==
		Ids{f.vocals, f.keys, f.markers});
	// Positions and lengths in ticks of 480 to a quarter note; tracks have neither.
	const Json later = rules({filter("position", "biggerOrEqual", 480)}, "select");
	CHECK(found({{"rules", later}}, "events") == Ids{f.full, f.empty});
	CHECK(found({{"rules", later}}, "markers") == Ids{f.marker});
	CHECK(found({{"rules", later}}, "tracks").empty());
	CHECK(found({{"rules", rules({filter("position", "insideRange", 400, 500)}, "select")}}, "events") == Ids{f.full});
	CHECK(found({{"rules", rules({filter("length", "equal", 480)}, "select")}}, "markers") == Ids{f.marker});
	// Names, color names and properties.
	CHECK(found({{"rules", rules({filter("name", "contains", "e")}, "select")}}, "markers") == Ids{f.marker});
	CHECK(found({{"rules", rules({filter("name", "contains", "and")}, "select")}}, "tracks") == Ids{f.folder});
	CHECK(found({{"rules", rules({filter("name", "containsNot", "and")}, "select")}}, "tracks").size() == 3);
	run(f.client, "track.set", {{"track", f.keys}, {"color", "#4caf50"}});
	CHECK(found({{"rules", rules({filter("colorName", "equal", "Green")}, "select")}}, "tracks") == Ids{f.keys});
	CHECK(found({{"rules", rules({filter("colorName", "equal", "Green")}, "select")}}, "events") ==
		Ids{f.full, f.empty}); // parts follow their track's color
	CHECK(found({{"preset", "Delete/Empty parts"}}, "events") == Ids{f.empty});
	CHECK(found({{"preset", "Delete/Empty tracks"}}, "tracks") == Ids{f.vocals});
	CHECK(found({{"rules", rules({filter("property", "propertyIsSet", "isSelected")}, "select")},
					{"selected", {f.vocals, f.marker}}},
			  "tracks") == Ids{f.vocals});
	CHECK(found({{"rules", rules({filter("property", "propertyIsSet", "isSelected")}, "select")},
					{"selected", {f.vocals, f.marker}}},
			  "markers") == Ids{f.marker});
	CHECK(found({{"rules", rules({filter("property", "propertyIsSet", "parentIsSelected")}, "select")},
					{"selected", {f.markers}}},
			  "markers") == Ids{f.marker});
	CHECK(found({{"rules", rules({filter("property", "propertyIsSet", "parentIsSelected")}, "select")},
					{"selected", {f.folder}}},
			  "tracks") == Ids{f.vocals});
	// and binds more tightly than or; brackets come first.
	Json first = filter("containerType", "equal", "track");
	first["join"] = "or";
	Json bracketed = first;
	bracketed["open"] = 1;
	const Json second = filter("containerType", "equal", "part");
	Json closed = second;
	closed["close"] = 1;
	const Json muted = filter("property", "propertyIsSet", "isMuted");
	const Json loose = f.find({{"rules", rules({first, second, muted}, "select")}});
	CHECK(loose.at("tracks").size() == 3);
	CHECK(loose.at("events") == Json{f.empty});
	const Json tight = f.find({{"rules", rules({bracketed, closed, muted}, "select")}});
	CHECK(tight.at("tracks").empty());
	CHECK(tight.at("events") == Json{f.empty});
	// Select finds without changing; applying refuses select.
	CHECK_THAT(reject(f.client, "project.applyRules", {{"preset", "Select/MIDI parts"}}),
		ContainsSubstring("project.findByRules"));
	CHECK_THAT(reject(f.client, "project.findByRules", {{"preset", "Nope"}}),
		ContainsSubstring("no project rule preset Nope"));
	CHECK_THAT(reject(f.client, "project.findByRules", Json::object()), ContainsSubstring("rules or preset"));
}

TEST_CASE("project rules read positions by the transport and in other time bases", "[integration]")
{
	// 120 BPM at 48 kHz: a quarter note (480 ticks) is half a second, 24000 samples and 12.5 frames. The parts are at
	// a quarter note and at two, and the cycle marker runs from the first to the second.
	Fixture f;
	using Ids = std::vector<ObjectId>;
	const auto found = [&f](const Json& line, Json extra = Json::object())
	{
		extra["rules"] = rules({filter("containerType", "equal", "part"), line}, "select");
		return f.find(extra).at("events").get<Ids>();
	};
	const auto inBase = [](const char* condition, double p1, double p2, const char* base)
	{
		Json line = filter("position", condition, p1, p2);
		line["timeBase"] = base;
		return line;
	};

	SECTION("a time base other than ticks")
	{
		CHECK(found(inBase("equal", 0.5, 0, "seconds")) == Ids{f.full});
		CHECK(found(inBase("equal", 24000, 0, "samples")) == Ids{f.full});
		CHECK(found(inBase("equal", 12.5, 0, "frames")) == Ids{f.full});
		CHECK(found(inBase("insideRange", 0.4, 0.6, "seconds")) == Ids{f.full});
		CHECK(found(inBase("insideRange", 0.6, 0.7, "seconds")).empty());
		// Lengths are read in the base too: the parts are a quarter note long.
		Json length = filter("length", "equal", 0.5);
		length["timeBase"] = "seconds";
		CHECK(found(length) == Ids{f.full, f.empty});
	}

	SECTION("bar ranges")
	{
		// 4/4: the parts are on the second and third beats of the first bar, at 480 and 960 ticks into it.
		CHECK(found(filter("position", "insideBarRange", 480, 480)) == Ids{f.full});
		CHECK(found(filter("position", "insideBarRange", 960, 960)) == Ids{f.empty});
		CHECK(found(filter("position", "outsideBarRange", 480, 480)) == Ids{f.empty});
	}

	SECTION("the cursor")
	{
		run(f.client, "transport.locate", {{"position", 24000}});
		CHECK(found(filter("position", "beforeCursor", 0)).empty());
		CHECK(found(filter("position", "beyondCursor", 0)) == Ids{f.empty});
	}

	SECTION("the locators")
	{
		run(f.client, "transport.set", {{"left", 24000}, {"right", 48000}});
		CHECK(found(filter("position", "insideCycle", 0)) == Ids{f.full});
		CHECK(found(filter("position", "outsideCycle", 0)) == Ids{f.empty});
		CHECK(found(filter("position", "exactlyMatchingCycle", 0)) == Ids{f.full});
	}

	SECTION("the cycle marker the command names")
	{
		CHECK(found(filter("position", "insideSelectedMarker", 0)).empty());
		const Json withMarker = filter("position", "insideSelectedMarker", 0);
		CHECK(found(withMarker, {{"marker", f.marker}}) == Ids{f.full});
		// Only a cycle marker has a zone.
		const ObjectId position = run(
			f.client, "marker.add", {{"type", "position"}, {"track", f.markers}, {"position", 0}, {"name", "Start"}})
									  .at("marker")
									  .at("id")
									  .get<ObjectId>();
		CHECK(found(withMarker, {{"marker", position}}).empty());
	}

	SECTION("a tempo that puts the positions between samples")
	{
		// 137 BPM at 48 kHz: a quarter note is 21021.8978 samples, so the part at 480 lies at 21021.898, which the
		// cursor, the locators and the marker that sit there round to 21022, as TempoMap::toSamples does; the part's
		// end, at 960, is at 42043.796, which is 42044.
		run(f.client, "project.set", {{"tempo", 137.0}});
		run(f.client, "transport.locate", {{"position", 21022}});
		CHECK(found(filter("position", "beforeCursor", 0)).empty());
		CHECK(found(filter("position", "beyondCursor", 0)) == Ids{f.empty});
		run(f.client, "transport.set", {{"left", 21022}, {"right", 42044}});
		CHECK(found(filter("position", "insideCycle", 0)) == Ids{f.full});
		CHECK(found(filter("position", "outsideCycle", 0)) == Ids{f.empty});
		CHECK(found(filter("position", "exactlyMatchingCycle", 0)) == Ids{f.full});
		CHECK(found(filter("position", "insideSelectedMarker", 0), {{"marker", f.marker}}) == Ids{f.full});
	}

	SECTION("an audio event between the grid's lines keeps its exact position")
	{
		// A track in linear time: its event at 24001 samples lies 6.695 ticks of 480 to a quarter note in, which
		// rounding the position to a tick would move a sample back, to 24000.
		const ObjectId linear = f.add({{"type", "audio"}, {"timeBase", "linear"}, {"name", "Linear"}});
		const Json media = run(f.client, "media.add",
			{{"path", "offGrid.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
							   .at("media");
		const ObjectId clip =
			run(f.client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<ObjectId>();
		const ObjectId event =
			run(f.client, "audioEvent.add", {{"track", linear}, {"clip", clip}, {"position", 24001}, {"length", 24000}})
				.at("event")
				.at("id")
				.get<ObjectId>();
		const auto events = [&f](const Json& line)
		{
			return f
				.find({{"rules",
					rules({filter("mediaType", "equal", "audio"), filter("containerType", "equal", "event"), line},
						"select")}})
				.at("events")
				.get<Ids>();
		};
		CHECK(events(inBase("equal", 24001, 0, "samples")) == Ids{event});
		CHECK(events(inBase("equal", 24000, 0, "samples")).empty());
		// In ticks the position is the whole tick, as the rule editor shows it: the event is 480 ticks into the first
		// bar, a fifth of a tick in.
		CHECK(events(filter("position", "insideBarRange", 480, 480)) == Ids{event});
	}

	SECTION("a length converts from where the element starts")
	{
		// The tempo stays 120 BPM for a bar and is 60 BPM from there on: the part at 1920, a bar in, starts at 2 s
		// and its quarter note lasts a second there, while a quarter note of its own lasts half a second. Converting
		// the length alone would count from the project's start.
		run(f.client, "project.set", {{"tempoTrackActive", true}});
		run(f.client, "tempo.add", {{"position", 4 * g_beatTicks}, {"bpm", 60.0}, {"ramp", false}});
		const ObjectId later = f.part(4, "Later");
		Json seconds = filter("length", "equal", 1.0);
		seconds["timeBase"] = "seconds";
		CHECK(found(seconds) == Ids{later});
		Json half = filter("length", "equal", 0.5);
		half["timeBase"] = "seconds";
		CHECK(found(half) == Ids{f.full, f.empty});
		Json samples = filter("length", "equal", 48000);
		samples["timeBase"] = "samples";
		CHECK(found(samples) == Ids{later});
	}
}

TEST_CASE("project.applyRules transforms and deletes in one undo step", "[integration]")
{
	Fixture f;
	const auto history = [&f] { return run(f.client, "history.get").at("steps").size(); };
	const size_t steps = history();

	SECTION("parts and markers move and resize, tracks and parts are renamed and colored")
	{
		const Json result = run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("position", "bigger", 0)}, "transform",
					{action("position", "add", 240), action("length", "multiplyBy", 2), action("name", "append", "!"),
						action("color", "setFixed", "Red")})}});
		CHECK(result.at("events") == Json{f.full, f.empty});
		CHECK(f.object("midiParts", f.full).at("position") == g_beatTicks + (240 * g_tick));
		CHECK(f.object("midiParts", f.full).at("length") == 2 * g_beatTicks);
		CHECK(f.object("midiParts", f.full).at("name") == "Chords!");
		CHECK(f.object("midiParts", f.full).at("color") == "#d0453e");
		const Json marker = run(f.client, "marker.list", {{"track", f.markers}}).at("markers").at(0);
		CHECK(marker.at("position") == g_beatTicks + (240 * g_tick));
		CHECK(marker.at("end") == (3 * g_beatTicks) + (240 * g_tick));
		CHECK(marker.at("name") == "Verse!");
		CHECK(history() == steps + 1);
		run(f.client, "history.undo");
		CHECK(f.object("midiParts", f.full).at("name") == "Chords");
		CHECK(f.object("midiParts", f.full).at("position") == g_beatTicks);
	}
	SECTION("Move to Cursor moves the parts and the markers found to the transport's cursor")
	{
		// Three quarter notes in: 72000 samples at 120 BPM are 1440 ticks of 480 to a quarter note.
		run(f.client, "transport.locate", {{"position", 72000}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("containerType", "equal", "part")}, "transform", {action("position", "moveToCursor")})}});
		CHECK(f.object("midiParts", f.full).at("position") == 3 * g_beatTicks);
		CHECK(f.object("midiParts", f.empty).at("position") == 3 * g_beatTicks);
		CHECK(history() == steps + 1);
		run(f.client, "history.undo");
		CHECK(f.object("midiParts", f.full).at("position") == g_beatTicks);
		CHECK(f.object("midiParts", f.empty).at("position") == 2 * g_beatTicks);
		// A marker moves too, and keeps its length.
		run(f.client, "project.applyRules",
			{{"rules",
				rules(
					{filter("containerType", "equal", "event")}, "transform", {action("position", "moveToCursor")})}});
		const Json marker = run(f.client, "marker.list", {{"track", f.markers}}).at("markers").at(0);
		CHECK(marker.at("position") == 3 * g_beatTicks);
		CHECK(marker.at("end") == 4 * g_beatTicks);
	}

	SECTION("track names, colors and operations")
	{
		const Json selected = {{"selected", {f.vocals, f.keys}}};
		Json parameters = {{"preset", "Transform/Number the selected tracks"}};
		parameters.update(selected);
		run(f.client, "project.applyRules", parameters);
		CHECK(f.object("tracks", f.vocals).at("name") == "Track 1");
		CHECK(f.object("tracks", f.keys).at("name") == "Track 2");
		parameters["preset"] = "Transform/Mute the selected tracks";
		run(f.client, "project.applyRules", parameters);
		const ObjectId vocalChannel = f.object("tracks", f.vocals).at("channel").get<ObjectId>();
		CHECK(f.object("channels", vocalChannel).at("mute") == true);
		run(f.client, "project.applyRules", {{"preset", "Transform/Unmute all tracks"}});
		CHECK(f.object("channels", vocalChannel).at("mute") == false);
		run(f.client, "track.set", {{"track", f.vocals}, {"color", "#d0453e"}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("name", "equal", "Track 1")}, "transform",
					{action("trackOperation", "solo", "toggle"), action("trackOperation", "timeDomain", "linear"),
						action("name", "replaceSearchString", "Track", "Lead"), action("color", "decrement")})}});
		CHECK(f.object("channels", vocalChannel).at("solo") == true);
		CHECK(f.object("tracks", f.vocals).at("timeBase") == "linear");
		CHECK(f.object("tracks", f.vocals).at("name") == "Lead 1");
		CHECK(f.object("tracks", f.vocals).at("color") == "#8c8c8c"); // before the first color, the last
		parameters["preset"] = "Transform/Next color for the selected tracks";
		run(f.client, "project.applyRules", parameters);
		CHECK(f.object("tracks", f.vocals).at("color") == "#d0453e");
	}
	SECTION("delete removes what is found; a folder takes its tracks")
	{
		run(f.client, "project.applyRules", {{"preset", "Delete/Muted parts and events"}});
		CHECK(f.object("midiParts", f.empty).is_null());
		CHECK(!f.object("midiParts", f.full).is_null());
		run(f.client, "project.applyRules",
			{{"rules", rules({filter("name", "equal", "Band", 0), filter("name", "equal", "Vocals")}, "delete")}});
		CHECK(!f.object("tracks", f.folder).is_null()); // both lines must hold
		Json band = filter("name", "equal", "Band");
		band["join"] = "or";
		run(f.client, "project.applyRules", {{"rules", rules({band, filter("name", "equal", "Vocals")}, "delete")}});
		CHECK(f.object("tracks", f.folder).is_null());
		CHECK(f.object("tracks", f.vocals).is_null());
		run(f.client, "project.applyRules", {{"rules", rules({filter("mediaType", "equal", "marker")}, "delete")}});
		CHECK(f.object("tracks", f.markers).is_null());
		CHECK(history() == steps + 3);
		run(f.client, "history.undo", {{"steps", 3}});
		CHECK(!f.object("tracks", f.vocals).is_null());
		CHECK(!f.object("midiParts", f.empty).is_null());
	}
	SECTION("locked parts stay; random values repeat with the seed")
	{
		run(f.client, "event.set", {{"events", {f.full}}, {"lock", true}});
		run(f.client, "project.applyRules", {{"preset", "Delete/Empty parts"}});
		const Json move = {{"rules",
							   rules({filter("containerType", "equal", "part")}, "transform",
								   {action("position", "setRandom", 0, 4800)})},
			{"seed", 3}};
		run(f.client, "project.applyRules", move);
		CHECK(f.object("midiParts", f.full).at("position") == g_beatTicks);
		CHECK(f.object("midiParts", f.empty).is_null());
		run(f.client, "event.set", {{"events", {f.full}}, {"lock", false}});
		run(f.client, "project.applyRules", move);
		const Json first = f.object("midiParts", f.full).at("position");
		CHECK(first != g_beatTicks);
		run(f.client, "history.undo");
		run(f.client, "project.applyRules", move);
		CHECK(f.object("midiParts", f.full).at("position") == first);
	}
	SECTION("without a seed, each Apply gives new random values")
	{
		// Two random positions out of 480001 agree about once in 480000: of three Applies, the last two agree with
		// the first about once in 10^11 (#1203).
		const Json move = {{"rules",
			rules({filter("containerType", "equal", "part")}, "transform",
				{action("position", "setRandom", 0, 480000)})}};
		std::vector<Json> positions;
		for (int i = 0; i < 3; ++i)
		{
			run(f.client, "project.applyRules", move);
			positions.push_back(f.object("midiParts", f.full).at("position"));
			run(f.client, "history.undo");
		}
		CHECK(std::any_of(positions.begin() + 1, positions.end(),
			[&positions](const Json& position) { return position != positions.front(); }));
	}
	SECTION("generated names count only what is renamed")
	{
		// A locked part takes no number: the found part after it has the first one.
		run(f.client, "event.set", {{"events", {f.full}}, {"lock", true}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("containerType", "equal", "part")}, "transform",
					{action("name", "generateName", "Part ", 1)})}});
		CHECK(f.object("midiParts", f.full).at("name") == "Chords");
		CHECK(f.object("midiParts", f.empty).at("name") == "Part 1");
		// An audio event takes a name of its own (#1313), and the marker after it the next number.
		const ObjectId event = f.audio(3);
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("containerType", "equal", "event")}, "transform",
					{action("name", "generateName", "Cue ", 7)})}});
		CHECK(f.object("audioEvents", event).at("name") == "Cue 7");
		CHECK(run(f.client, "marker.list", {{"track", f.markers}}).at("markers").at(0).at("name") == "Cue 8");
	}
	SECTION("an audio event is found by its own name and renamed")
	{
		// #1313: the name filter sees the name event.get shows, the event's own or else its clip's.
		const ObjectId named = f.audio(2);
		const ObjectId plain = f.audio(3);
		run(f.client, "event.set", {{"events", {named}}, {"name", "Lead"}});
		CHECK(f.find({{"rules", rules({filter("name", "equal", "Lead")}, "select")}}).at("events") == Json{named});
		run(f.client, "project.applyRules",
			{{"rules", rules({filter("name", "equal", "Lead")}, "transform", {action("name", "append", " vocal")})}});
		CHECK(f.object("audioEvents", named).at("name") == "Lead vocal");
		CHECK(run(f.client, "event.get", {{"events", {named}}}).at("events").at(0).at("name") == "Lead vocal");
		CHECK(f.object("audioEvents", plain).at("name") == "");
		// A locked one keeps its name.
		run(f.client, "event.set", {{"events", {named}}, {"lock", true}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("containerType", "equal", "event")}, "transform", {action("name", "replace", "X")})}});
		CHECK(f.object("audioEvents", named).at("name") == "Lead vocal");
		CHECK(f.object("audioEvents", plain).at("name") == "X");
	}
	SECTION("an audio part that holds a locked event stays, and the found events in it go")
	{
		const ObjectId locked = f.audio(2);
		const ObjectId loose = f.audio(3);
		const ObjectId part = f.audioPart({locked, loose});
		run(f.client, "event.set", {{"events", {locked}}, {"lock", true}});
		const auto exists = [&f](const char* list, ObjectId id) { return !f.object(list, id).is_null(); };

		// Found alone, the part stays with all it holds.
		run(f.client, "project.applyRules", {{"rules", rules({filter("containerType", "equal", "part")}, "delete")}});
		CHECK(exists("audioParts", part));
		CHECK(exists("audioEvents", locked));
		CHECK(exists("audioEvents", loose));
		// Found with its events, only the unlocked event goes.
		run(f.client, "project.applyRules", {{"rules", rules(partsAndEvents(), "delete")}});
		CHECK(exists("audioParts", part));
		CHECK(exists("audioEvents", locked));
		CHECK(!exists("audioEvents", loose));
		// Undo brings the unlocked event back, redo takes it again.
		run(f.client, "history.undo");
		CHECK(exists("audioEvents", loose));
		CHECK(f.object("audioEvents", loose).at("part") == part);
		run(f.client, "history.redo");
		CHECK(exists("audioParts", part));
		CHECK(exists("audioEvents", locked));
		CHECK(!exists("audioEvents", loose));
		// Unlocked, the part goes and its events with it.
		run(f.client, "event.set", {{"events", {locked}}, {"lock", false}});
		run(f.client, "project.applyRules", {{"rules", rules({filter("containerType", "equal", "part")}, "delete")}});
		CHECK(!exists("audioParts", part));
		CHECK(!exists("audioEvents", locked));
	}
	SECTION("a locked audio part keeps its events as they are")
	{
		const ObjectId first = f.audio(2);
		const ObjectId second = f.audio(3);
		const ObjectId part = f.audioPart({first, second});
		run(f.client, "event.set", {{"events", {part}}, {"lock", true}});
		const auto events = [&f] { return run(f.client, "project.get").at("audioEvents"); };
		const Json before = events();
		REQUIRE(before.size() == 2);
		const Json change = {{"rules",
			rules({filter("containerType", "equal", "event")}, "transform",
				{action("position", "add", 480), action("length", "multiplyBy", 0.5),
					action("color", "setFixed", "Red")})}};

		// Found alone or with the part, the unlocked events in it neither go nor change.
		run(f.client, "project.applyRules", {{"rules", rules({filter("containerType", "equal", "event")}, "delete")}});
		run(f.client, "project.applyRules", {{"rules", rules(partsAndEvents(), "delete")}});
		run(f.client, "project.applyRules", change);
		CHECK(events() == before);
		CHECK(!f.object("audioParts", part).is_null());

		// Unlocked, the part lets the rules change its events, in one undo step that redo makes again.
		run(f.client, "event.set", {{"events", {part}}, {"lock", false}});
		const size_t unlocked = history();
		run(f.client, "project.applyRules", change);
		CHECK(history() == unlocked + 1);
		const Json changed = events();
		for (const ObjectId id : {first, second})
		{
			const Json event = f.object("audioEvents", id);
			const Json old = [&before, id]
			{
				for (const Json& item : before)
					if (item.at("id") == id)
						return item;
				return Json();
			}();
			CHECK(event.at("part") == part);
			CHECK(event.at("position").get<int64_t>() == old.at("position").get<int64_t>() + g_beatTicks);
			CHECK(event.at("length") == 12000);
			CHECK(event.at("color") == "#d0453e");
		}
		run(f.client, "history.undo");
		CHECK(events() == before);
		run(f.client, "history.redo");
		CHECK(events() == changed);
		run(f.client, "project.applyRules", {{"rules", rules({filter("containerType", "equal", "event")}, "delete")}});
		CHECK(f.object("audioEvents", first).is_null());
		CHECK(f.object("audioEvents", second).is_null());
	}
	SECTION("positions and lengths stop at the longest project")
	{
		// In project ticks. The way through ticks of 480 to a quarter note is exact to a few at this size.
		const int64_t longest = gnubase::time::TempoMap(120.0).toTicks(gnubase::time::g_maxPosition, 48000.0);
		const auto atLongest = [longest](const Json& value) { return std::abs(value.get<int64_t>() - longest) <= 16; };
		const Json later = filter("position", "bigger", 0);

		run(f.client, "project.applyRules",
			{{"rules",
				rules({later}, "transform",
					{action("position", "multiplyBy", 1e12), action("length", "multiplyBy", 1e12)})}});
		CHECK(atLongest(f.object("midiParts", f.full).at("position")));
		CHECK(atLongest(f.object("midiParts", f.full).at("length")));
		// The cycle marker ends at the longest project and starts a sample before it.
		const Json cycle = run(f.client, "marker.list", {{"track", f.markers}}).at("markers").at(0);
		CHECK(atLongest(cycle.at("end")));
		CHECK(cycle.at("position").get<int64_t>() < cycle.at("end").get<int64_t>());
		CHECK(cycle.at("position").get<int64_t>() > longest - g_beatTicks);
		run(f.client, "history.undo");
		CHECK(f.object("midiParts", f.full).at("position") == g_beatTicks);
		run(f.client, "history.redo");
		CHECK(atLongest(f.object("midiParts", f.full).at("position")));
		CHECK(atLongest(f.object("midiParts", f.full).at("length")));
		run(f.client, "history.undo");

		// On a linear track the limit is in samples.
		const ObjectId linear = f.add({{"type", "marker"}, {"timeBase", "linear"}});
		run(f.client, "marker.add", {{"type", "position"}, {"track", linear}, {"position", 48000}});
		run(f.client, "project.applyRules",
			{{"rules", rules({later}, "transform", {action("position", "multiplyBy", 1e12)})}});
		const int64_t samples =
			run(f.client, "marker.list", {{"track", linear}}).at("markers").at(0).at("position").get<int64_t>();
		CHECK(std::abs(samples - gnubase::time::g_maxPosition) <= 2);
		run(f.client, "history.undo");

		// Multiplied past what a double holds, then by zero: no infinity to make a NaN of.
		std::vector<Json> actions(30, action("position", "multiplyBy", 1e12));
		actions.push_back(action("position", "multiplyBy", 0));
		run(f.client, "project.applyRules", {{"rules", rules({later}, "transform", actions)}});
		CHECK(f.object("midiParts", f.full).at("position") == 0);
	}
	SECTION("a cycle marker's length stops at one sample")
	{
		// On a musical track one sample is about 72 ticks at 48 kHz and 430 at 8 kHz; at 1 BPM a tick is longer
		// than a sample.
		const bool linear = GENERATE(false, true);
		const double rate = GENERATE(48000.0, g_lowestSampleRate);
		const int tempo = GENERATE(0, 1, 2); // 120 BPM, a tempo change at the marker, 1 BPM
		const Json zero = GENERATE(as<Json>{}, action("length", "setFixed", 0), action("length", "multiplyBy", 0),
			action("length", "subtract", 1e9));
		CAPTURE(linear, rate, tempo, zero);
		run(f.client, "project.set", {{"sampleRate", rate}});
		if (tempo == 1)
		{
			run(f.client, "project.set", {{"tempoTrackActive", true}});
			run(f.client, "tempo.add", {{"position", g_beatTicks}, {"bpm", 37.0}, {"ramp", false}});
		}
		else if (tempo == 2)
		{
			run(f.client, "project.set", {{"tempo", 1}});
		}
		ObjectId track = f.markers;
		if (linear)
		{
			track = f.add({{"type", "marker"}, {"timeBase", "linear"}});
			run(f.client, "marker.add",
				{{"type", "cycle"}, {"track", track}, {"position", 48000}, {"end", 96000}, {"name", "Chorus"}});
		}
		const Json before = run(f.client, "marker.list", {{"track", track}}).at("markers").at(0);
		const size_t undoSteps = history();
		run(f.client, "project.applyRules",
			{{"rules", rules({filter("mediaType", "equal", "marker")}, "transform", {zero})}});
		const Json marker = run(f.client, "marker.list", {{"track", track}}).at("markers").at(0);
		const Project project = projectFromJson(run(f.client, "project.get"));
		Marker expected = project.markers.at(marker.at("id").get<ObjectId>());
		CHECK(expected.position.value == before.at("position"));
		// One sample after the position, the nearest tick to it on a musical track.
		expected.end = expected.position;
		REQUIRE(keepMinimumLength(project, expected));
		CHECK(marker.at("end") == expected.end.value);
		CHECK(gnubase::time::toSamples(expected.end, project.tempo, rate) >
			gnubase::time::toSamples(expected.position, project.tempo, rate));
		CHECK(history() == undoSteps + 1);
	}
	SECTION("a marker track that changes its time domain takes its moved markers in the new one")
	{
		const Json markers = filter("mediaType", "equal", "marker");
		const auto cycle = [&f] { return run(f.client, "marker.list", {{"track", f.markers}}).at("markers").at(0); };
		const size_t undoSteps = history();
		// Musical to linear at 120 BPM and 48 kHz: from one beat to two, a beat later, is 1 s to 1.5 s.
		run(f.client, "project.applyRules",
			{{"rules",
				rules({markers}, "transform",
					{action("trackOperation", "timeDomain", "linear"), action("position", "add", 480)})}});
		CHECK(f.object("tracks", f.markers).at("timeBase") == "linear");
		CHECK(cycle().at("position") == 48000);
		CHECK(cycle().at("end") == 72000);
		// Linear to musical without a length: one sample long in ticks.
		run(f.client, "project.applyRules",
			{{"rules",
				rules({markers}, "transform",
					{action("trackOperation", "timeDomain", "musical"), action("length", "setFixed", 0)})}});
		CHECK(f.object("tracks", f.markers).at("timeBase") == "musical");
		CHECK(cycle().at("position") == 2 * g_beatTicks);
		const gnubase::time::TempoMap tempo(120.0);
		CHECK(tempo.toSamples(cycle().at("end").get<int64_t>(), 48000.0) == 48001);
		CHECK(history() == undoSteps + 2);
		run(f.client, "history.undo", {{"steps", 2}});
		CHECK(f.object("tracks", f.markers).at("timeBase") == "musical");
		CHECK(cycle().at("position") == g_beatTicks);
		CHECK(cycle().at("end") == 2 * g_beatTicks);
	}
	SECTION("a cycle marker moved before the project's start keeps its length, as a part does")
	{
		const bool linear = GENERATE(false, true);
		const double earlier = GENERATE(720.0, 1440.0); // 1.5 and 3 beats
		CAPTURE(linear, earlier);
		ObjectId track = f.markers;
		if (linear)
		{
			run(f.client, "track.remove", {{"track", f.markers}});
			track = f.add({{"type", "marker"}, {"timeBase", "linear"}});
			run(f.client, "marker.add", {{"type", "cycle"}, {"track", track}, {"position", 24000}, {"end", 48000}});
		}
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("position", "bigger", 0)}, "transform", {action("position", "subtract", earlier)})}});
		const Json marker = run(f.client, "marker.list", {{"track", track}}).at("markers").at(0);
		CHECK(marker.at("position") == 0);
		CHECK(marker.at("end") == (linear ? 24000 : g_beatTicks));
		CHECK(f.object("midiParts", f.full).at("position") == 0);
		CHECK(f.object("midiParts", f.full).at("length") == g_beatTicks);
	}
	SECTION("positions stop at the longest project at the lowest sample rate")
	{
		// At 999 BPM g_maxPosition samples at 8 kHz are about 10^18 ticks, which still fit an int64_t.
		run(f.client, "project.set", {{"sampleRate", g_lowestSampleRate}});
		run(f.client, "project.set", {{"tempo", 999}});
		const ObjectId linear = f.add({{"type", "marker"}, {"timeBase", "linear"}});
		run(f.client, "marker.add", {{"type", "position"}, {"track", linear}, {"position", 8000}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("position", "bigger", 0)}, "transform",
					{action("position", "multiplyBy", 1e12), action("length", "multiplyBy", 1e12)})}});
		const int64_t longest = gnubase::time::TempoMap(999.0).toTicks(
			static_cast<double>(gnubase::time::g_maxPosition) / g_lowestSampleRate);
		const auto atLongest = [longest](const Json& value)
		{ return std::abs(value.get<int64_t>() - longest) <= 1024; };
		const int64_t position = f.object("midiParts", f.full).at("position").get<int64_t>();
		CHECK(atLongest(position));
		CHECK(atLongest(f.object("midiParts", f.full).at("length")));
		// The cycle marker ends at the longest project and starts a sample before it.
		const Json cycle = run(f.client, "marker.list", {{"track", f.markers}}).at("markers").at(0);
		CHECK(atLongest(cycle.at("end")));
		CHECK(cycle.at("position").get<int64_t>() < cycle.at("end").get<int64_t>());
		CHECK(cycle.at("position").get<int64_t>() > longest - g_beatTicks);
		const int64_t samples =
			run(f.client, "marker.list", {{"track", linear}}).at("markers").at(0).at("position").get<int64_t>();
		CHECK(std::abs(samples - gnubase::time::g_maxPosition) <= 2);
		run(f.client, "history.undo");
		CHECK(f.object("midiParts", f.full).at("position") == g_beatTicks);
		run(f.client, "history.redo");
		CHECK(f.object("midiParts", f.full).at("position") == position);
	}
	SECTION("audio events in a part that moves keep their place in it")
	{
		const ObjectId first = f.audio(2);
		const ObjectId second = f.audio(3);
		const ObjectId part = f.audioPart({first, second});
		// Where an event is in the part, in ticks.
		const auto inPart = [&](ObjectId event)
		{
			const Json json = f.object("audioEvents", event);
			CHECK(json.at("part") == part);
			return json.at("position").get<int64_t>() - f.object("audioParts", part).at("position").get<int64_t>();
		};
		REQUIRE(inPart(first) == 0);
		REQUIRE(inPart(second) == g_beatTicks);
		for (const Json& move :
			{action("position", "add", 480), action("position", "multiplyBy", 2), action("position", "setFixed", 0)})
		{
			const int64_t before = f.object("audioParts", part).at("position").get<int64_t>();
			run(f.client, "project.applyRules",
				{{"rules", rules({filter("mediaType", "equal", "audio")}, "transform", {move})}});
			CHECK(f.object("audioParts", part).at("position") != before);
			CHECK(inPart(first) == 0);
			CHECK(inPart(second) == g_beatTicks);
		}
		// A locked event keeps its part in place, as it keeps it from going, and from getting shorter, which would
		// cut the event off: the part's other changes apply.
		run(f.client, "event.set", {{"events", {first}}, {"lock", true}});
		const Json held = f.object("audioParts", part);
		const Json locked = f.object("audioEvents", first);
		const auto heldLength = [&f, part] { return f.object("audioParts", part).at("length").get<int64_t>(); };
		REQUIRE(heldLength() == 2 * g_beatTicks);
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("containerType", "equal", "part")}, "transform",
					{action("position", "add", 480), action("name", "append", "!"),
						action("length", "multiplyBy", 0.25), action("color", "setFixed", "Red")})}});
		CHECK(f.object("audioParts", part).at("position") == held.at("position"));
		CHECK(f.object("audioParts", part).at("name") == held.at("name").get<std::string>() + "!");
		CHECK(heldLength() == 2 * g_beatTicks);
		CHECK(f.object("audioParts", part).at("color") == "#d0453e");
		CHECK(f.object("audioEvents", first) == locked);
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("containerType", "equal", "part")}, "transform", {action("length", "multiplyBy", 2)})}});
		CHECK(heldLength() == 4 * g_beatTicks);
		// Found with its events, the unlocked event moves in it alone, in one undo step that redo makes again.
		const Json loose = f.object("audioEvents", second);
		const size_t moves = history();
		run(f.client, "project.applyRules",
			{{"rules", rules(partsAndEvents(), "transform", {action("position", "add", 480)})}});
		CHECK(history() == moves + 1);
		CHECK(f.object("audioParts", part).at("position") == held.at("position"));
		CHECK(f.object("audioEvents", first) == locked);
		CHECK(inPart(second) == g_beatTicks + (480 * g_tick));
		run(f.client, "history.undo");
		CHECK(f.object("audioEvents", second) == loose);
		run(f.client, "history.redo");
		CHECK(inPart(second) == g_beatTicks + (480 * g_tick));
		// Unlocked, the part moves again and takes its events along.
		run(f.client, "event.set", {{"events", {first}}, {"lock", false}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("containerType", "equal", "part")}, "transform", {action("position", "add", 480)})}});
		CHECK(f.object("audioParts", part).at("position") != held.at("position"));
		CHECK(inPart(first) == 0);
	}
}

TEST_CASE("project.applyRules removes the active marker track after the other marker tracks", "[integration]")
{
	Fixture f;
	Client listener(f.engine);
	using Ids = std::vector<ObjectId>;
	run(f.client, "track.remove", {{"track", f.markers}});
	const ObjectId first = f.add({{"type", "marker"}});
	const ObjectId second = f.add({{"type", "marker"}});
	const ObjectId holding = f.add({{"type", "marker"}, {"timeBase", "musical"}});
	run(f.client, "marker.add", {{"type", "position"}, {"track", holding}, {"position", g_beatTicks}});

	SECTION("the marker track that stays takes over, whichever of the others was active")
	{
		const ObjectId active = GENERATE(0, 1) == 0 ? first : second;
		run(f.client, "marker.activateTrack", {{"track", active}});
		activatedMarkerTracks(listener); // drops what adding the tracks announced
		run(f.client, "project.applyRules", {{"preset", "Delete/Empty tracks"}});
		CHECK(f.object("tracks", first).is_null());
		CHECK(f.object("tracks", second).is_null());
		CHECK(run(f.client, "project.get").at("activeMarkerTrack") == holding);
		CHECK(activatedMarkerTracks(listener) == Ids{holding});
		run(f.client, "history.undo");
		CHECK(run(f.client, "project.get").at("activeMarkerTrack") == active);
		activatedMarkerTracks(listener);
		// Redo removes them again: the marker track that stays is active again, announced once. Redo restores the
		// stored change rather than running the removals again, so this checks the outcome, not their order.
		run(f.client, "history.redo");
		CHECK(f.object("tracks", first).is_null());
		CHECK(f.object("tracks", second).is_null());
		CHECK(run(f.client, "project.get").at("activeMarkerTrack") == holding);
		CHECK(activatedMarkerTracks(listener) == Ids{holding});
	}
	SECTION("without a marker track left, none is active")
	{
		run(f.client, "marker.activateTrack", {{"track", first}});
		activatedMarkerTracks(listener);
		run(f.client, "project.applyRules", {{"rules", rules({filter("mediaType", "equal", "marker")}, "delete")}});
		CHECK(run(f.client, "project.get").at("activeMarkerTrack") == 0);
		CHECK(activatedMarkerTracks(listener) == Ids{0});
	}
}

TEST_CASE("event.set renames MIDI parts", "[integration]")
{
	Fixture f;
	run(f.client, "event.set", {{"events", {f.full, f.empty}}, {"name", "Piano"}});
	CHECK(f.object("midiParts", f.full).at("name") == "Piano");
	CHECK(f.object("midiParts", f.empty).at("name") == "Piano");
}

TEST_CASE("project rule presets: factory presets, and the user's kept in the settings folder", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "project-rule-presets.json";
	Json mine = rules({filter("containerType", "equal", "part")}, "select");
	mine["post"] = Json::array({{{"command", "edit.zoomToSelection"}}});
	{
		Fixture f(dir.path());
		const Json listed = run(f.client, "projectRules.presets");
		CHECK(listed.at("presets").size() == factoryProjectRulePresets().size());
		CHECK(listed.at("presets")[0].at("name") == "Init");
		CHECK(listed.at("presets")[0].at("factory") == true);
		CHECK(!std::filesystem::exists(file));

		run(f.client, "projectRules.savePreset", {{"name", "Mine/Parts"}, {"rules", mine}});
		run(f.client, "projectRules.savePreset", {{"name", "Gone"}, {"rules", rules({}, "delete")}});
		run(f.client, "projectRules.removePreset", {{"name", "Gone"}});
		CHECK_THAT(reject(f.client, "projectRules.savePreset", {{"name", "Init"}, {"rules", mine}}),
			ContainsSubstring("factory preset"));
		CHECK_THAT(reject(f.client, "projectRules.removePreset", {{"name", "Init"}}), ContainsSubstring("factory"));
		CHECK_THAT(reject(f.client, "projectRules.removePreset", {{"name", "Gone"}}),
			ContainsSubstring("no project rule preset"));
		CHECK_THAT(reject(f.client, "projectRules.savePreset",
					   {{"name", "Bad"}, {"rules", rules({filter("mediaType", "equal", "video")}, "delete")}}),
			ContainsSubstring("no media type"));
		CHECK(f.find({{"preset", "Mine/Parts"}}).at("events") == Json{f.full, f.empty});
	}
	const Json stored = readJson(file).at("values").at("projectRules.presets");
	REQUIRE(stored.size() == 1);
	CHECK(stored[0].at("name") == "Mine/Parts");

	Json document = readJson(file);
	document["values"]["projectRules.presets"].push_back({{"name", "Broken"}, {"rules", {{"function", "shuffle"}}}});
	std::ofstream(file) << document.dump();
	{
		Fixture next(dir.path());
		const Json listed = run(next.client, "projectRules.presets");
		const Json& last = listed.at("presets").back();
		CHECK(last.at("name") == "Mine/Parts");
		CHECK(last.at("factory") == false);
		CHECK(last.at("rules") == toJson(projectRulesFromJson(mine))); // with its post command
		REQUIRE(listed.at("problems").size() == 1);
		CHECK_THAT(listed.at("problems")[0].get<std::string>(), ContainsSubstring("skipped preset 2"));
		run(next.client, "projectRules.savePreset", {{"name", "Mine/Again"}, {"rules", mine}});
	}
	CHECK(readJson(file).at("values").at("projectRules.presets").size() == 3); // Broken stays
}

// #1533, #1622: isHidden is set for the tracks the track visibility hides, those inside a hidden folder too, and no
// longer for one that left the folder.
TEST_CASE("project.findByRules finds the hidden tracks, those inside a hidden folder too", "[integration]")
{
	Fixture f;
	using Ids = std::vector<ObjectId>;
	const auto hidden = [&f]
	{
		return f.find({{"rules", rules({filter("property", "propertyIsSet", "isHidden")}, "select")}})
			.at("tracks")
			.get<Ids>();
	};
	CHECK(hidden().empty());
	run(f.client, "trackVisibility.set", {{"hidden", {f.folder}}});
	CHECK(hidden() == Ids{f.folder, f.vocals});
	run(f.client, "track.move", {{"track", f.vocals}, {"parent", 0}, {"index", 0}});
	CHECK(hidden() == Ids{f.folder});
}

// #2745: a folder without a group channel has a mute and solo of its own (track.set), which isMuted finds and the Mute
// and Solo track operations switch.
TEST_CASE("the project rules see a folder's own mute and switch its mute and solo", "[integration]")
{
	Fixture f;
	using Ids = std::vector<ObjectId>;
	const auto muted = [&f]
	{
		return f.find({{"rules", rules({filter("property", "propertyIsSet", "isMuted")}, "select")}})
			.at("tracks")
			.get<Ids>();
	};
	const auto folderIs = [&f](const char* state) { return f.object("tracks", f.folder).at(state).get<bool>(); };
	CHECK(muted().empty());
	run(f.client, "track.set", {{"track", f.folder}, {"mute", true}});
	CHECK(muted() == Ids{f.folder});

	// Operations on the folder, which has no channel: on, off and toggle, one undo step each time.
	const auto folderRules = [](const char* operation, const char* how)
	{
		return rules(
			{filter("containerType", "equal", "folder")}, "transform", {action("trackOperation", operation, how)});
	};
	run(f.client, "project.applyRules", {{"rules", folderRules("mute", "off")}});
	CHECK_FALSE(folderIs("mute"));
	CHECK(muted().empty());
	run(f.client, "project.applyRules", {{"rules", folderRules("solo", "on")}});
	CHECK(folderIs("solo"));
	run(f.client, "project.applyRules", {{"rules", folderRules("solo", "toggle")}});
	CHECK_FALSE(folderIs("solo"));
	run(f.client, "project.applyRules", {{"rules", folderRules("mute", "toggle")}});
	CHECK(folderIs("mute"));
	run(f.client, "history.undo");
	CHECK_FALSE(folderIs("mute"));

	// A folder with a group channel uses the channel's buttons, as before.
	run(f.client, "track.set", {{"track", f.folder}, {"groupChannel", true}});
	const ObjectId channel = f.object("tracks", f.folder).at("channel").get<ObjectId>();
	run(f.client, "project.applyRules", {{"rules", folderRules("mute", "on")}});
	CHECK(f.object("channels", channel).at("mute") == true);
	CHECK(muted() == Ids{f.folder});
}
// Folder, Read and Write (reference manual p. 1443) are track operations with on, off and toggle, as Mute has them:
// Folder opens, closes or switches the fold state of the folders found (trackLayout.set, a setting without an undo step
// of its own), Read switches every automation lane of the tracks found (automationLane.set, as the track list's Read
// button does) and Write their Write Automation (track.set's writeAutomation).
TEST_CASE("Folder folds the folders the rules find, and Read and Write switch a track's automation", "[integration]")
{
	Fixture f;
	using Ids = std::vector<ObjectId>;
	const auto folded = [&f] { return run(f.client, "trackLayout.get").at("folded").get<Ids>(); };
	const auto apply = [&f](const char* target, const char* value, const char* operation, const char* how)
	{
		return run(f.client, "project.applyRules",
			{{"rules",
				rules({filter(target, "equal", value)}, "transform", {action("trackOperation", operation, how)})}});
	};
	const auto folder = [](const char* how)
	{
		return rules(
			{filter("containerType", "equal", "folder")}, "transform", {action("trackOperation", "folder", how)});
	};

	SECTION("Folder")
	{
		CHECK(folded().empty());
		apply("containerType", "folder", "folder", "close");
		CHECK(folded() == Ids{f.folder});
		// Closing it again changes nothing, and a track that isn't a folder has no fold state.
		apply("containerType", "folder", "folder", "close");
		CHECK(folded() == Ids{f.folder});
		apply("name", "Keys", "folder", "close");
		CHECK(folded() == Ids{f.folder});
		apply("containerType", "folder", "folder", "toggle");
		CHECK(folded().empty());
		// Folding is the track list's setting and no undo step of its own, as hiding tracks is.
		const Json history = run(f.client, "history.get");
		apply("containerType", "folder", "folder", "close");
		CHECK(folded() == Ids{f.folder});
		CHECK(run(f.client, "history.get").at("position") == history.at("position"));
		run(f.client, "history.undo");
		CHECK(folded() == Ids{f.folder});
	}

	SECTION("Read and Write")
	{
		const auto lane = [&f](ObjectId track, const char* target)
		{
			return run(f.client, "automationLane.add", {{"track", track}, {"target", {{"type", target}}}})
				.at("lane")
				.at("id")
				.get<ObjectId>();
		};
		const ObjectId volume = lane(f.vocals, "volume");
		const ObjectId pan = lane(f.vocals, "pan");
		const auto laneJson = [&f](ObjectId id) { return f.object("automation", id); };
		const auto writes = [&f] { return f.object("tracks", f.vocals).at("writeAutomation").get<bool>(); };
		CHECK(laneJson(volume).at("read") == true);
		CHECK_FALSE(writes());

		// Read switches every lane of the tracks found, one undo step.
		apply("name", "Vocals", "read", "off");
		CHECK_FALSE(laneJson(volume).at("read").get<bool>());
		CHECK_FALSE(laneJson(pan).at("read").get<bool>());
		run(f.client, "history.undo");
		CHECK(laneJson(volume).at("read") == true);
		apply("name", "Vocals", "read", "toggle");
		CHECK_FALSE(laneJson(pan).at("read").get<bool>());
		apply("name", "Vocals", "read", "toggle");
		CHECK(laneJson(pan).at("read") == true);

		// Write is the track's Write Automation, which turns reading on for its lanes as track.set does.
		apply("name", "Vocals", "write", "on");
		CHECK(writes());
		run(f.client, "automationLane.set", {{"lane", pan}, {"read", false}});
		apply("name", "Vocals", "write", "off");
		CHECK_FALSE(writes());
		apply("name", "Vocals", "write", "on");
		CHECK(writes());
		CHECK(laneJson(pan).at("read") == true);
		apply("name", "Vocals", "write", "toggle");
		CHECK_FALSE(writes());
		// A track without a channel writes none, and a track without lanes reads none.
		apply("containerType", "folder", "write", "on");
		CHECK_FALSE(f.object("tracks", f.folder).at("writeAutomation").get<bool>());
		apply("name", "Keys", "read", "off");
		CHECK(laneJson(volume).at("read") == true);

		// Write on and Read off in one rule: Write turns the reading on as track.set does, and Read compares with what
		// the rule's own commands leave, so it turns the lanes off again.
		run(f.client, "automationLane.set", {{"lane", volume}, {"read", false}});
		run(f.client, "automationLane.set", {{"lane", pan}, {"read", false}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("name", "equal", "Vocals")}, "transform",
					{action("trackOperation", "write", "on"), action("trackOperation", "read", "off")})}});
		CHECK(writes());
		CHECK_FALSE(laneJson(volume).at("read").get<bool>());
		CHECK_FALSE(laneJson(pan).at("read").get<bool>());

		// The lines go in order: Read off, then Write on ends with the lanes reading, as Write turns reading on
		// when it comes last.
		run(f.client, "automationLane.set", {{"lane", volume}, {"read", true}});
		run(f.client, "automationLane.set", {{"lane", pan}, {"read", true}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("name", "equal", "Vocals")}, "transform",
					{action("trackOperation", "read", "off"), action("trackOperation", "write", "on")})}});
		CHECK(writes());
		CHECK(laneJson(volume).at("read") == true);
		CHECK(laneJson(pan).at("read") == true);

		// Write on, then Read toggle starts from the reading that Write turned on, so it turns it off again, also on
		// lanes that didn't read before.
		run(f.client, "automationLane.set", {{"lane", volume}, {"read", false}});
		run(f.client, "automationLane.set", {{"lane", pan}, {"read", false}});
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("name", "equal", "Vocals")}, "transform",
					{action("trackOperation", "write", "on"), action("trackOperation", "read", "toggle")})}});
		CHECK(writes());
		CHECK_FALSE(laneJson(volume).at("read").get<bool>());
		CHECK_FALSE(laneJson(pan).at("read").get<bool>());
	}

	SECTION("a folder is opened, closed or switched, or the rule is refused")
	{
		CHECK_THROWS_WITH(
			projectRulesFromJson(folder("shut")), Catch::Matchers::ContainsSubstring("open, close or toggle"));
		// Read and Write are switches: a folder opens and closes, and no other word.
		CHECK_THROWS_WITH(projectRulesFromJson(rules({}, "transform", {action("trackOperation", "read", "closed")})),
			Catch::Matchers::ContainsSubstring("on, off or toggle"));
	}
}

// Hide Track (reference manual p. 1444) sets the project window's hidden tracks, as trackVisibility.set does, with on,
// off and toggle: a setting, with no undo step of its own, whose own undo is Undo Visibility Change
// (trackVisibility.undoVisibility).
TEST_CASE("Hide Track hides and shows the tracks the rules find", "[integration]")
{
	Fixture f;
	using Ids = std::vector<ObjectId>;
	// What the project window hides: a hidden folder with the tracks inside it, and those hidden on their own.
	const auto hidden = [&f] { return run(f.client, "trackVisibility.get").at("hidden").get<Ids>(); };
	const auto apply = [&f](const char* target, const char* value, const char* how)
	{
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter(target, "equal", value)}, "transform", {action("trackOperation", "hideTrack", how)})}});
	};
	CHECK(hidden().empty());

	// A hidden folder hides the track inside it, and the project window lists both.
	apply("containerType", "folder", "on");
	CHECK(hidden() == Ids{f.folder, f.vocals});
	// Another track hides on its own, and toggle shows it again: the folder keeps what it hides.
	apply("name", "Keys", "on");
	CHECK(hidden() == Ids{f.folder, f.vocals, f.keys});
	apply("name", "Keys", "toggle");
	CHECK(hidden() == Ids{f.folder, f.vocals});
	// The folder shows again, which shows the track inside it too.
	apply("containerType", "folder", "off");
	CHECK(hidden().empty());

	// A track hidden on its own before its folder was keeps hiding when the folder shows again.
	apply("name", "Vocals", "on");
	apply("containerType", "folder", "on");
	CHECK(hidden() == Ids{f.folder, f.vocals});
	apply("containerType", "folder", "off");
	CHECK(hidden() == Ids{f.vocals});

	// Hiding is the project window's setting and no undo step of its own, so the undo of the edit doesn't show the
	// tracks again: their own undo is Undo Visibility Change (#3424).
	const Json history = run(f.client, "history.get");
	apply("name", "Keys", "on");
	CHECK(hidden() == Ids{f.vocals, f.keys});
	CHECK(run(f.client, "history.get").at("position") == history.at("position"));
	run(f.client, "trackVisibility.undoVisibility");
	CHECK(hidden() == Ids{f.vocals});
}

// Automation is a media type of its own (reference manual pp. 1431-1432): with the container type track the rules find
// a track's automation tracks, one for each lane of it, named after their parameter, and with the container type event
// its automation points, which have where they lie and no length. Delete and select find both, Transform moves the
// points, and Trim changes the values of the points of volume and send level lanes in dB (p. 1441), through
// automationLane.remove, automationPoint.remove and automationPoint.set, in the edit's one undo step.
TEST_CASE("project rules find, delete, select and trim automation tracks and their points", "[integration]")
{
	Fixture f;
	using Ids = std::vector<ObjectId>;
	const auto lane = [&f](const char* target)
	{
		return run(f.client, "automationLane.add", {{"track", f.vocals}, {"target", {{"type", target}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	};
	const auto addPoints = [&f](ObjectId id, std::vector<Json> list)
	{
		const Json added =
			run(f.client, "automationPoint.add", {{"lane", id}, {"points", std::move(list)}}).at("points");
		Ids ids;
		for (const Json& point : added)
			ids.push_back(point.at("id").get<ObjectId>());
		return ids;
	};
	// A lane's points as project.get has them, by position.
	const auto curve = [&f](ObjectId id) { return f.object("automation", id).at("points"); };
	const auto valueOf = [&f](ObjectId id, ObjectId point)
	{
		const Json points = f.object("automation", id).at("points");
		for (const Json& each : points)
			if (each.at("id") == point)
				return each.at("value").get<double>();
		return 0.0;
	};
	const auto positionOf = [&f](ObjectId id, ObjectId point)
	{
		const Json points = f.object("automation", id).at("points");
		for (const Json& each : points)
			if (each.at("id") == point)
				return each.at("position").get<int64_t>();
		return int64_t{-1};
	};
	const ObjectId volume = lane("volume");
	const Ids loud =
		addPoints(volume, {{{"position", 0}, {"value", 0.0}}, {{"position", g_beatTicks}, {"value", -6.0}}});
	const ObjectId pan = lane("pan");
	const Ids sides = addPoints(pan, {{{"position", 0}, {"value", 0.0}}});

	SECTION("the filters find the automation tracks and their points")
	{
		// The media type with the container type track finds each track's automation tracks, by their parameter's
		// name: the manual's example finds those whose name holds vol (p. 1432).
		Json found = f.find({{"rules",
			rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "track")}, "select")}});
		CHECK(found.at("tracks") == Json::array({volume, pan}));
		CHECK(found.at("events") == Json::array());
		found = f.find({{"rules", rules({filter("name", "contains", "Vol")}, "select")}});
		CHECK(found.at("tracks") == Json::array({volume}));
		// Its points are events, where they lie, and they have no length.
		found = f.find({{"rules",
			rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event")}, "select")}});
		CHECK(found.at("events") == Json::array({loud[0], loud[1], sides[0]}));
		found = f.find({{"rules",
			rules({filter("containerType", "equal", "event"), filter("position", "equal", 480)}, "select")}});
		CHECK(found.at("events") == Json::array({loud[1]}));
		found = f.find(
			{{"rules", rules({filter("containerType", "equal", "event"), filter("length", "equal", 0)}, "select")}});
		CHECK(found.at("events") == Json::array());
		// A lane or a point that the project window selects, as the command gives it, is an element of its own, and a
		// point of a selected track has a selected parent.
		found = f.find({{"rules", rules({filter("property", "propertyIsSet", "isSelected")}, "select")},
			{"selected", {volume, loud[1]}}});
		CHECK(found.at("tracks") == Json::array({volume}));
		CHECK(found.at("events") == Json::array({loud[1]}));
		found = f.find({{"rules", rules({filter("property", "propertyIsSet", "parentIsSelected")}, "select")},
			{"selected", {f.vocals}}});
		CHECK(found.at("tracks") == Json::array({volume, pan}));
		CHECK(found.at("events") == Json::array({loud[0], loud[1], sides[0]}));
	}

	SECTION("delete removes the points found, and an automation track with its points, in one undo step")
	{
		const Json history = run(f.client, "history.get");
		Json result = run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event"),
						  filter("position", "equal", 480)},
					"delete")}});
		CHECK(curve(volume).size() == 1);
		CHECK(result.at("events") == Json::array({loud[1]}));
		result = run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("name", "contains", "Pan")}, "delete")}});
		CHECK(f.object("automation", pan) == nullptr);
		CHECK(f.object("automation", volume) != nullptr);
		CHECK(result.at("tracks") == Json::array({pan}));
		// The two edits are two undo steps, and each brings back what it removed.
		run(f.client, "history.undo");
		CHECK(f.object("automation", pan) != nullptr);
		CHECK(curve(volume).size() == 1);
		run(f.client, "history.undo");
		CHECK(curve(volume).size() == 2);
		CHECK(run(f.client, "history.get").at("position") == history.at("position"));
	}

	SECTION("transform moves the points found")
	{
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event")},
					"transform", {action("position", "add", 480)})}});
		// A quarter note is 480 ticks of 480 to a quarter note, and the track's time base is musical here.
		CHECK(positionOf(volume, loud[0]) == g_beatTicks);
		CHECK(positionOf(volume, loud[1]) == 2 * g_beatTicks);
		// Every point that was found moves, those of the other lanes too: nothing narrows the rules to one lane.
		CHECK(positionOf(pan, sides[0]) == g_beatTicks);
	}

	SECTION("Trim changes the values of volume and send level points in dB only")
	{
		// Add, Subtract, Set to Fixed Value and the volume's increment and decrement are the same in dB, and the result
		// says how many points Trim found but left alone.
		Json applied = run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event")},
					"transform", {action("trim", "incrementVolume", 3.0)})}});
		CHECK(valueOf(volume, loud[0]) == 3.0);
		CHECK(valueOf(volume, loud[1]) == -3.0);
		CHECK(valueOf(pan, sides[0]) == 0.0);
		CHECK(applied.at("unchanged") == 1);
		run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event")},
					"transform", {action("trim", "subtract", 5.0)})}});
		CHECK(valueOf(volume, loud[0]) == -2.0);
		CHECK(valueOf(volume, loud[1]) == -8.0);

		// The values stop at the parameter's range: at the project's maximum volume here.
		run(f.client, "automationPoint.set",
			{{"lane", volume}, {"points", {{{"id", loud[0]}, {"value", 5.0}}, {{"id", loud[1]}, {"value", -140.0}}}}});
		applied = run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event")},
					"transform", {action("trim", "setFixed", 100.0)})}});
		CHECK(valueOf(volume, loud[0]) == 6.0);
		CHECK(valueOf(volume, loud[1]) == 6.0);
		CHECK(applied.at("unchanged") == 1); // the pan lane's point, which Trim leaves alone
		// A point at silence (-infinity) stays there, and counts as left alone, while the others go down.
		run(f.client, "automationPoint.set",
			{{"lane", volume}, {"points", {{{"id", loud[1]}, {"value", g_minChannelVolume}}}}});
		applied = run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event")},
					"transform", {action("trim", "decrementVolume", 3.0)})}});
		CHECK(valueOf(volume, loud[0]) == 3.0);
		CHECK(valueOf(volume, loud[1]) == g_minChannelVolume);
		CHECK(applied.at("unchanged") == 2); // the point at silence, and the pan lane's
		// A locked track's points are found and left as they are, and count as unchanged too.
		run(f.client, "track.set", {{"track", f.vocals}, {"lock", true}});
		applied = run(f.client, "project.applyRules",
			{{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event")},
					"transform", {action("trim", "incrementVolume", 3.0)})}});
		CHECK(valueOf(volume, loud[0]) == 3.0);
		CHECK(valueOf(volume, loud[1]) == g_minChannelVolume);
		CHECK(applied.at("unchanged") == 3); // both of the volume lane's, and the pan lane's
	}

	SECTION("a locked track keeps its automation tracks and their points")
	{
		run(f.client, "track.set", {{"track", f.vocals}, {"lock", true}});
		// The automation tracks and their points are found, but those of a locked track stay as they are, as its parts
		// and its events do: the rules check the lock for the points too (reference manual p. 276).
		const Json history = run(f.client, "history.get");
		Json result = run(f.client, "project.applyRules",
			{{"rules", rules({filter("mediaType", "equal", "automation")}, "delete")}});
		CHECK(result.at("tracks") == Json::array({volume, pan}));
		CHECK(result.at("events") == Json::array({loud[0], loud[1], sides[0]}));
		CHECK(f.object("automation", volume) != nullptr);
		CHECK(curve(volume).size() == 2);
		CHECK(f.object("automation", pan) != nullptr);
		CHECK(run(f.client, "history.get").at("position") == history.at("position")); // nothing changed
		// A rule that finds the track with its points removes them with it, in one undo step, rather than sending the
		// points of a lane that goes to automationPoint.remove.
		run(f.client, "track.set", {{"track", f.vocals}, {"lock", false}});
		Json points = filter("mediaType", "equal", "automation");
		points["join"] = "or";
		result = run(f.client, "project.applyRules",
			{{"rules", rules({points, filter("name", "contains", "Vocals")}, "delete")}});
		CHECK(result.at("tracks") == Json::array({f.vocals, volume, pan}));
		CHECK(f.object("tracks", f.vocals) == nullptr);
		CHECK(f.object("automation", volume) == nullptr);
		CHECK(f.object("automation", pan) == nullptr);
		run(f.client, "history.undo");
		CHECK(f.object("automation", volume) != nullptr);
		CHECK(curve(volume).size() == 2);
		CHECK(f.object("automation", pan) != nullptr);
		CHECK(f.object("tracks", f.vocals) != nullptr);
	}

	SECTION("the automation tracks are named after their parameters")
	{
		// The names are the channel's parameters' (parameter.list, which channelParameters fills once per channel): a
		// strip parameter's, a built-in insert's and a send's, and "Controller 7" for a MIDI track's controller.
		const ObjectId channel = f.object("tracks", f.vocals).at("channel").get<ObjectId>();
		run(f.client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}});
		const Json parameters = run(f.client, "parameter.list", {{"channel", channel}}).at("parameters");
		const auto listed = [&parameters](const char* type)
		{
			for (const Json& each : parameters)
				if (each.at("target").at("type") == type)
					return each;
			return Json(nullptr);
		};
		CHECK(listed("sendLevel").at("name") == "Send 1 level"); // as the track list names it
		struct Named
		{
			ObjectId id = 0;
			std::string name;
		};
		std::vector<Named> lanes;
		for (const char* type : {"strip", "plugin", "sendLevel"})
		{
			const Json parameter = listed(type);
			INFO(type);
			REQUIRE(parameter.is_object());
			const ObjectId id = run(f.client, "automationLane.add", {{"track", f.vocals}, {"target", parameter.at("target")}})
				.at("lane").at("id").get<ObjectId>();
			lanes.push_back({id, parameter.at("name").get<std::string>()});
		}
		// Without the send's own parameter, the send's name is the track list's, not "Send Level 1".
		CHECK(lanes[2].name == "Send 1 level");
		for (const Named& each : lanes)
		{
			INFO(each.name);
			const Json found = f.find({{"rules",
				rules({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "track"),
						  filter("name", "equal", each.name)},
					"select")}});
			CHECK(found.at("tracks") == Json::array({each.id}));
		}
		// A MIDI track's controller lane is named by its number, as automationLane.targets names it.
		const ObjectId controller =
			run(f.client, "automationLane.add",
				{{"track", f.keys}, {"target", {{"type", "controller"}, {"number", 7}}}})
				.at("lane")
				.at("id")
				.get<ObjectId>();
		Json found = f.find({{"rules", rules({filter("name", "equal", "Controller 7")}, "select")}});
		CHECK(found.at("tracks") == Json::array({controller}));
		found = f.find({{"rules", rules({filter("name", "equal", "Send Level 1")}, "select")}});
		CHECK(found.at("tracks") == Json::array());
	}
}

// A last event line reads a place in the run, not a value of an element (reference manual pp. 1397, 1411, 1415): its
// condition, every other event, is true for every x-th of the elements that reach it, x its parameter 2, and its
// parameter 1 names the counter it reads (`eventCounter`). Each line has a counter of its own, counting from 1 with
// each call, and the lines before it in its And group let an element through or stop it, so the order of the lines
// matters (our reading: the manual doesn't say how the project rules count).
TEST_CASE("project rules count the elements that reach a last event line", "[integration]")
{
	Fixture f;
	using Ids = std::vector<ObjectId>;
	// The fixture's parts at a beat and at two beats, and three more at 3, 4 and 6, in the order the rules find them.
	const ObjectId third = f.part(3, "Third");
	const ObjectId fourth = f.part(4, "Fourth");
	const ObjectId sixth = f.part(6, "Sixth");
	const auto lastEvent = [](double every) { return filter("lastEvent", "everyOther", "eventCounter", every); };
	const auto found = [&f](std::vector<Json> filters)
	{ return f.find({{"rules", rules(std::move(filters), "select")}}).at("events").get<Ids>(); };

	// Every 2nd and every 3rd of the parts that reach the line.
	CHECK(found({filter("containerType", "equal", "part"), lastEvent(2)}) == Ids{f.empty, fourth});
	CHECK(found({filter("containerType", "equal", "part"), lastEvent(3)}) == Ids{third});
	// The lines go from left to right: a line before the count that doesn't hold leaves the element out, so it never
	// reaches the count. Only the first part reaches it here, which is no 2nd.
	CHECK(found({filter("containerType", "equal", "part"), filter("name", "equal", "Chords"), lastEvent(2)}).empty());
	// The four that pass the name line count as 1 to 4, so every 2nd of them is the third and the sixth part.
	CHECK(found({filter("containerType", "equal", "part"), filter("name", "unequal", "Chords"), lastEvent(2)}) ==
		Ids{third, sixth});
	// A count before the name line counts all five parts, and the name line then leaves two of the count's.
	CHECK(found({filter("containerType", "equal", "part"), lastEvent(2), filter("name", "unequal", "Chords")}) ==
		Ids{f.empty, fourth});
	// The count starts at 0 again with each call.
	CHECK(found({filter("containerType", "equal", "part"), lastEvent(2)}) == Ids{f.empty, fourth});
	// It counts the automation points too, which are events of their own.
	const ObjectId lane = run(f.client, "automationLane.add", {{"track", f.vocals}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	const Json added = run(f.client, "automationPoint.add",
		{{"lane", lane},
			{"points", {{{"position", 0}, {"value", 0.0}}, {{"position", g_beatTicks}, {"value", -3.0}}}}});
	Ids points;
	for (const Json& point : added.at("points"))
		points.push_back(point.at("id").get<ObjectId>());
	CHECK(found({filter("mediaType", "equal", "automation"), filter("containerType", "equal", "event"),
			  lastEvent(2)}) == Ids{points[1]});
}

TEST_CASE("a last event line whose values are not a count is refused", "[unit]")
{
	// Its condition is every other event only, its parameter 1 names the counter the rules read, and its parameter 2
	// is a whole number of at least 1.
	CHECK_THROWS_WITH(projectRulesFromJson(rules({filter("lastEvent", "equal", "eventCounter", 2)}, "select")),
		ContainsSubstring("lastEvent has no condition equal"));
	CHECK_THROWS_WITH(projectRulesFromJson(rules({filter("lastEvent", "everyOther", "events", 2)}, "select")),
		ContainsSubstring("is no counter"));
	CHECK_THROWS_WITH(projectRulesFromJson(rules({filter("lastEvent", "everyOther", "eventCounter", 0)}, "select")),
		ContainsSubstring("whole number of at least 1"));
	// An action line has no last event target.
	CHECK_THROWS_WITH(projectRulesFromJson(rules({}, "transform", {action("lastEvent", "add", 1)})),
		ContainsSubstring("must be one of"));
}
