// SPDX-License-Identifier: GPL-3.0-or-later
// Per-note expression (#176, reference manual pp. 1293-1318): notes carry expression points that move with them, MPE
// input records into them (tests/mpeinput_tests.cpp), and playback sends them to the instrument, to an MPE instrument
// as MPE.
#include "engine/audio/recorder.h"
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	// 120 BPM at 48 kHz: a sample is 71.68 ticks.
	constexpr int64_t g_beatTicks = 1720320;

	int64_t ticksOf(int64_t samples)
	{
		return samples * g_beatTicks / 24000;
	}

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

	Json message(int64_t position, std::vector<int> bytes)
	{
		return {{"position", position}, {"bytes", std::move(bytes)}};
	}

	Json waitFor(Client& client, const std::string& name)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> next = client.wait(std::chrono::milliseconds(50));
			const auto* event = next ? std::get_if<Event>(&*next) : nullptr;
			if (event != nullptr && event->name == name)
				return event->data;
		}
		return nullptr;
	}

	// The data of the events since the last call, by name.
	std::map<std::string, std::vector<Json>> events(Client& client)
	{
		std::map<std::string, std::vector<Json>> found;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				found[event->name].push_back(event->data);
		return found;
	}

	// An instrument track playing the note probe, record-enabled, on the dummy device.
	struct Setup
	{
		Setup() : engine(gnubase::audio::makeBackends(), {}, {})
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			const Json added = run(client, "track.add", {{"type", "instrument"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"recordEnable", true}});
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
	};

	// A note expression setup as project.get lists it: the default one with these members.
	Json expressionSetup(const Json& members)
	{
		Json setup = {{"bypass", false}, {"recordMidi", false}, {"overdub", false}, {"latchBuffer", false},
			{"inputs", Json::array()}, {"hidden", Json::array()}, {"colors", Json::array()}};
		setup.update(members);
		return setup;
	}

	// A note's expression points as [type, position, value * 1000 rounded], sorted.
	using Points = std::vector<std::tuple<std::string, int64_t, int64_t>>;

	Points pointsOf(const Json& note)
	{
		Points points;
		for (const Json& point : note.value("expressions", Json::array()))
			points.emplace_back(point.at("type").get<std::string>(), point.at("position").get<int64_t>(),
				std::llround(point.at("value").get<double>() * 1000.0));
		std::sort(points.begin(), points.end());
		return points;
	}

	// What the instruments played since capturing started, as [position from start, bytes].
	std::vector<std::vector<int64_t>> capturedFrom(Client& client, int64_t start)
	{
		std::vector<std::vector<int64_t>> played;
		const Json capture = run(client, "midi.capture");
		for (const Json& captured : capture.at("captured"))
		{
			std::vector<int64_t> each{captured.at("position").get<int64_t>() - start};
			for (const Json& byte : captured.at("bytes"))
				each.push_back(byte.get<int64_t>());
			played.push_back(std::move(each));
		}
		return played;
	}

	ObjectId addPart(Client& client, ObjectId track)
	{
		return run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	}

	Json point(const char* type, int64_t position, double value)
	{
		return {{"type", type}, {"position", position}, {"value", value}};
	}
}

TEST_CASE("MIDI recording keeps every MIDI expression kind on its sounding note", "[unit]")
{
	MidiTakeBuilder take;
	graph::ProcessEvent event;
	event.type = graph::ProcessEvent::Type::NoteOn;
	event.channel = 2;
	event.key = 60;
	event.velocity = 0x8000;
	take.add(100, event);
	std::vector<std::string> types = {"pitchBend", "aftertouch", "polyPressure"};
	for (int controller = 0; controller < 128; ++controller)
		types.push_back("cc" + std::to_string(controller));
	event.type = graph::ProcessEvent::Type::NoteExpression;
	event.parameterValue = 0.75;
	for (size_t i = 0; i < types.size(); ++i)
	{
		event.parameter =
			gnubase::plugin::expressionId(gnubase::plugin::NoteExpression::MidiPitchBend) + static_cast<uint32_t>(i);
		take.add(200 + static_cast<int64_t>(i), event);
	}
	// An unknown kind and expression for a key without a sounding note do not become points.
	event.parameter += 1;
	take.add(500, event);
	event.parameter = gnubase::plugin::expressionId(gnubase::plugin::NoteExpression::MidiPolyPressure);
	event.key = 61;
	take.add(600, event);
	event.type = graph::ProcessEvent::Type::NoteOff;
	event.key = 60;
	take.add(2000, event);
	REQUIRE(take.notes().size() == 1);
	const Json points = take.notes().at(0).value("expressions", Json::array());
	REQUIRE(points.size() == types.size());
	for (size_t i = 0; i < types.size(); ++i)
	{
		CHECK(points.at(i).at("type") == types.at(i));
		CHECK(points.at(i).at("position") == 200 + static_cast<int64_t>(i));
		CHECK(points.at(i).at("value") == 0.75);
	}
	CHECK(take.controllers().empty());
}

TEST_CASE("MIDI note expressions round trip every message kind through commands and project files", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	Json points = {point("pitchBend", 0, 0.5), point("aftertouch", 10, 0.25), point("polyPressure", 20, 0.75)};
	for (int number = 0; number < 128; ++number)
		points.push_back(point(("cc" + std::to_string(number)).c_str(), 30 + number, number / 127.0));
	const Json note = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 4},
					{"expressions", points}}}}})
						  .at("notes")
						  .at(0);
	CHECK(note.at("expressions") == points);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "midi-expressions.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("midiParts").at(0).at("notes").at(0) == note);

	for (const Json& each : points)
	{
		const Json changed = run(client, "note.replaceExpression",
			{{"part", part}, {"type", each.at("type")},
				{"notes",
					{{{"id", note.at("id")}, {"from", 0}, {"to", g_beatTicks},
						{"points", {{{"position", 200}, {"value", 0.125}}}}}}}})
								 .at("notes")
								 .at(0);
		Json expected = points;
		expected.erase(std::find(expected.begin(), expected.end(), each));
		expected.push_back(point(each.at("type").get<std::string>().c_str(), 200, 0.125));
		CHECK(changed.at("expressions") == expected);
		run(client, "history.undo");
	}
	const Json changed = run(client, "note.set",
		{{"part", part},
			{"notes", {{{"id", note.at("id")}, {"expressions", {point("cc74", 0, 1.0), point("tuning", 10, -2.0)}}}}}})
							 .at("notes")
							 .at(0);
	CHECK(pointsOf(changed) == Points{{"cc74", 0, 1000}, {"tuning", 10, -2000}});
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("midiParts").at(0).at("notes").at(0) == note);
}

TEST_CASE("MIDI note expressions validate atomically and clamp saved values when loading", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json note = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {point("cc1", 0, 0.5)}}}}}})
						  .at("notes")
						  .at(0);
	const Json before = run(client, "project.get");
	for (const char* type : {"cc0", "cc127", "pitchBend", "aftertouch", "polyPressure", "cc128", "cc-1"})
		for (const double value : {-0.1, 1.1})
		{
			CHECK(!client
					.call("note.set",
						{{"part", part},
							{"notes",
								{{{"id", note.at("id")}, {"expressions", {point("cc1", 0, 0.25)}}},
									{{"id", note.at("id")}, {"expressions", {point(type, 0, value)}}}}}})
					.ok());
			CHECK(run(client, "project.get") == before);
			CHECK(!client
					.call("note.replaceExpression",
						{{"part", part}, {"type", type},
							{"notes",
								{{{"id", note.at("id")}, {"from", 0}, {"to", 10},
									{"points", {{{"position", 0}, {"value", value}}}}}}}})
					.ok());
			CHECK(run(client, "project.get") == before);
		}
	Json saved = before;
	saved["midiParts"][0]["notes"][0]["expressions"] = {point("pitchBend", 0, -0.5), point("aftertouch", 1, 2.0),
		point("polyPressure", 2, 0.25), point("cc127", 3, 5.0), point("cc128", 4, 0.5)};
	CHECK(pointsOf(toJson(projectFromJson(saved).midiParts.at(part).notes.at(note.at("id").get<ObjectId>()))) ==
		Points{{"aftertouch", 1, 1000}, {"cc127", 3, 1000}, {"pitchBend", 0, 0}, {"polyPressure", 2, 250}});
}

TEST_CASE("MIDI note expressions play as MIDI on the played note channel only while it sounds", "[integration]")
{
	const auto& [type, bytes] = GENERATE(std::pair<std::string, std::vector<int>>{"cc0", {0xB6, 0}},
		std::pair<std::string, std::vector<int>>{"cc74", {0xB6, 74}},
		std::pair<std::string, std::vector<int>>{"cc127", {0xB6, 127}},
		std::pair<std::string, std::vector<int>>{"pitchBend", {0xE6}},
		std::pair<std::string, std::vector<int>>{"aftertouch", {0xD6}},
		std::pair<std::string, std::vector<int>>{"polyPressure", {0xA6, 72}});
	const bool bypass = GENERATE(false, true);
	Setup setup;
	Client& client = setup.client;
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	const ObjectId track = midi.at("track").at("id").get<ObjectId>();
	run(client, "channel.set",
		{{"channel", midi.at("channel").at("id")}, {"output", setup.channel}, {"midiChannel", 6},
			{"modifiers", {{"transpose", 12}}}});
	run(client, "noteExpression.set", {{"track", track}, {"bypass", bypass}});
	const ObjectId part = addPart(client, track);
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", ticksOf(100)}, {"length", ticksOf(1000)}, {"pitch", 60}, {"channel", 2},
					 {"velocity", 0.5},
					 {"expressions",
						 {point(type.c_str(), 0, 0.0), point(type.c_str(), ticksOf(500), 0.5),
							 point(type.c_str(), ticksOf(900), 1.0), point(type.c_str(), ticksOf(1000), 0.25),
							 point(type.c_str(), ticksOf(1200), 0.75)}}},
					{{"position", ticksOf(1200)}, {"length", ticksOf(500)}, {"pitch", 60}, {"velocity", 0.5}}}}});
	run(client, "audio.render", {{"frames", 64}});
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 2000}});
	std::vector<std::vector<int64_t>> actual;
	for (const auto& each : capturedFrom(client, start))
		if (each[1] == bytes[0])
			actual.push_back(each);
	std::vector<std::vector<int64_t>> expected;
	constexpr std::array<int64_t, 3> positions = {100, 600, 1000};
	constexpr std::array<int64_t, 3> values = {0, 64, 127};
	if (!bypass)
		for (size_t i = 0; i < positions.size(); ++i)
		{
			std::vector<int64_t> each{positions.at(i)};
			each.insert(each.end(), bytes.begin(), bytes.end());
			if (type == "pitchBend")
				each.push_back(i == 2 ? 127 : 0);
			each.push_back(values.at(i));
			expected.push_back(std::move(each));
		}
	CHECK(actual == expected);
}

TEST_CASE("MIDI note expressions keep their held values when a note is split, glued and resized", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json note = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions",
						{point("cc74", 0, 0.25), point("pitchBend", 0, 0.5), point("aftertouch", 0, 0.75),
							point("polyPressure", 0, 1.0), point("cc74", g_beatTicks, 0.5)}}}}}})
						  .at("notes")
						  .at(0);
	const Json rest = run(client, "note.split", {{"part", part}, {"notes", {note.at("id")}}, {"position", g_beatTicks}})
						  .at("notes")
						  .at(0);
	CHECK(pointsOf(rest) ==
		Points{{"aftertouch", 0, 750}, {"cc74", 0, 500}, {"pitchBend", 0, 500}, {"polyPressure", 0, 1000}});
	const Json glued =
		run(client, "note.glue", {{"part", part}, {"note", note.at("id")}, {"next", rest.at("id")}}).at("note");
	CHECK(pointsOf(glued) == pointsOf(note));
	run(client, "history.undo");
	run(client, "history.undo");
	const Json resized = run(client, "note.set",
		{{"part", part}, {"notes", {{{"id", note.at("id")}, {"position", g_beatTicks}, {"length", g_beatTicks}}}}})
							 .at("notes")
							 .at(0);
	CHECK(pointsOf(resized) == pointsOf(rest));
}

TEST_CASE("without MPE input, MIDI on every channel records as controller events", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "transport.record");
	run(client, "midi.inject",
		{{"channel", setup.channel},
			{"messages",
				{message(1000, {0x91, 60, 100}), message(2000, {0xE1, 0, 80}), message(3000, {0x81, 60, 0})}}});
	run(client, "audio.render", {{"frames", 4000}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitFor(client, "recording.added").is_object());
	const Json part = run(client, "project.get").at("midiParts").at(0);
	CHECK(pointsOf(part.at("notes").at(0)).empty());
	REQUIRE(part.at("controllers").size() == 1);
	CHECK(part.at("controllers")[0].at("type") == "pitchBend");
}

TEST_CASE(
	"notes take expression points through note.add and note.set, and keep them in the project file", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part =
		run(client, "midiPart.add", {{"track", setup.track}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions",
						{{{"type", "tuning"}, {"position", 100}, {"value", -2.5}},
							{{"type", "volume"}, {"position", 0}, {"value", 2.0}}}}}}}});
	const Json note = added.at("notes").at(0);
	// Sorted by position.
	CHECK(note.at("expressions") == Json::parse(R"([{"type": "volume", "position": 0, "value": 2.0},
			{"type": "tuning", "position": 100, "value": -2.5}])"));

	// Each expression has its range; positions are from the note's start.
	const auto invalid = [&](Json point)
	{
		return reject(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", 10}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions", Json::array({std::move(point)})}}}}});
	};
	CHECK_THAT(invalid({{"type", "tuning"}, {"position", 0}, {"value", 121.0}}), ContainsSubstring("-120 to 120"));
	CHECK_THAT(invalid({{"type", "volume"}, {"position", 0}, {"value", 4.5}}), ContainsSubstring("0 to 4"));
	CHECK_THAT(invalid({{"type", "pressure"}, {"position", 0}, {"value", -0.1}}), ContainsSubstring("0 to 1"));
	CHECK_THAT(invalid({{"type", "pressure"}, {"position", -1}, {"value", 0.1}}), ContainsSubstring("negative"));
	CHECK(reject(client, "note.add",
			  {{"part", part},
				  {"notes",
					  {{{"position", 0}, {"length", 10}, {"pitch", 60}, {"velocity", 0.5},
						  {"expressions", {{{"type", "wobble"}, {"position", 0}, {"value", 0.0}}}}}}}})
			  .size() > 0);

	// note.set replaces them; undo brings them back.
	const Json set = run(client, "note.set",
		{{"part", part},
			{"notes",
				{{{"id", note.at("id")}, {"expressions", {{{"type", "pan"}, {"position", 5}, {"value", 0.25}}}}}}}});
	CHECK(pointsOf(set.at("notes").at(0)) == Points{{"pan", 5, 250}});
	run(client, "history.undo");
	CHECK(
		run(client, "project.get").at("midiParts").at(0).at("notes").at(0).at("expressions") == note.at("expressions"));

	// Moving a note moves its expression with it: the points are from its start.
	run(client, "note.set", {{"part", part}, {"notes", {{{"id", note.at("id")}, {"position", 960}}}}});
	const Json moved = run(client, "project.get").at("midiParts").at(0).at("notes").at(0);
	CHECK(moved.at("expressions") == note.at("expressions"));

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "expressions.dawproject").u8string();
	const Json before = run(client, "project.get").at("midiParts");
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("midiParts") == before);
}

TEST_CASE(
	"a plugin's own note expressions are reported with their names and ranges, and notes carry them", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "channel.set", {{"channel", setup.channel}, {"instrument", "testSynth"}});
	const Json listed = run(client, "plugin.noteExpressions", {{"slot", setup.channel}});
	const Json& expressions = listed.at("expressions");
	REQUIRE(expressions.size() == 2);
	CHECK(expressions.at(0).at("id") == 6);
	CHECK(expressions.at(0).at("type") == "pressure");
	CHECK(expressions.at(0).at("name") == "Pressure");
	CHECK(expressions.at(0).at("minimum") == 0.0);
	CHECK(expressions.at(0).at("maximum") == 1.0);
	CHECK(expressions.at(1).at("id") == static_cast<uint32_t>(gnubase::plugin::g_firstPluginExpression));
	CHECK(expressions.at(1).at("type") == "plugin65536");
	CHECK(expressions.at(1).at("name") == "Own");
	CHECK(expressions.at(1).at("shortName") == "Own");
	CHECK(expressions.at(1).at("minimum") == -2.0);
	CHECK(expressions.at(1).at("maximum") == 2.0);
	CHECK(expressions.at(1).at("default") == 0.0);
	CHECK(expressions.at(1).at("bipolar") == true);
	CHECK_THAT(reject(client, "plugin.noteExpressions", {{"slot", 999999}}), ContainsSubstring("no slot 999999"));

	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions",
						{point("plugin65536", 0, 0.5), point("plugin65536", g_beatTicks, 1.5),
							point("pressure", 0, 0.25)}}}}}});
	const ObjectId id = added.at("notes").at(0).at("id").get<ObjectId>();
	CHECK(pointsOf(added.at("notes").at(0)) ==
		Points{{"plugin65536", 0, 500}, {"plugin65536", g_beatTicks, 1500}, {"pressure", 0, 250}});

	// note.set and note.replaceExpression address it by its type name and keep a value beyond 0-1: only the
	// plugin knows its range.
	const Json changed = run(client, "note.replaceExpression",
		{{"part", part}, {"type", "plugin65536"},
			{"notes",
				{{{"id", id}, {"from", 0}, {"to", g_beatTicks}, {"points", {{{"position", 10}, {"value", 3.5}}}}}}}});
	CHECK(pointsOf(changed.at("notes").at(0)) == Points{{"plugin65536", 10, 3500}, {"pressure", 0, 250}});
	run(client, "history.undo");
	CHECK(pointsOf(run(client, "project.get").at("midiParts").at(0).at("notes").at(0)) ==
		Points{{"plugin65536", 0, 500}, {"plugin65536", g_beatTicks, 1500}, {"pressure", 0, 250}});

	// The project file keeps it in GNUbase's entry; project.xml, which other applications read, has no type for a
	// plugin's own expression.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "plugin-expression.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	const std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	CHECK(entries.at("gnubase.json").find("plugin65536") != std::string::npos);
	CHECK(entries.at("project.xml").find("plugin65536") == std::string::npos);
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json loadedProject = run(client, "project.get");
	CHECK(pointsOf(loadedProject.at("midiParts").at(0).at("notes").at(0)) ==
		Points{{"plugin65536", 0, 500}, {"plugin65536", g_beatTicks, 1500}, {"pressure", 0, 250}});

	// A note split keeps the plugin expression in time, its rest starting with the value at the cut.
	const ObjectId loadedPart = loadedProject.at("midiParts").at(0).at("id").get<ObjectId>();
	run(client, "event.split", {{"events", {loadedPart}}, {"positions", {24000}}, {"splitNotes", true}});
	const Json parts = run(client, "project.get").at("midiParts");
	REQUIRE(parts.size() == 2);
	Json left = parts.at(0);
	Json right = parts.at(1);
	if (left.at("position") != 0)
		std::swap(left, right);
	CHECK(pointsOf(left.at("notes").at(0)) == Points{{"plugin65536", 0, 500}, {"pressure", 0, 250}});
	CHECK(pointsOf(right.at("notes").at(0)) == Points{{"plugin65536", 0, 1500}, {"pressure", 0, 250}});
}

TEST_CASE("note expressions name a plugin's own only by a valid plugin id, and load them unclamped", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const auto invalid = [&](const char* type, double value)
	{
		return reject(client, "note.add",
			{{"part", part},
				{"notes",
					Json::array({{{"position", 0}, {"length", 10}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions", Json::array({point(type, 0, value)})}}})}})
			.size();
	};
	CHECK(invalid("wobble", 0.0) > 0);
	CHECK(invalid("plugin", 0.0) > 0);
	CHECK(invalid("plugin65535", 0.0) > 0);
	CHECK(invalid("plugin065536", 0.0) > 0);
	CHECK(invalid("plugin65536x", 0.0) > 0);
	CHECK_THAT(reject(client, "note.replaceExpression",
				   {{"part", part}, {"type", "plugin65535"},
					   {"notes", Json::array({{{"id", 1}, {"from", 0}, {"to", 10}, {"points", Json::array()}}})}}),
		ContainsSubstring("no expression"));

	Json saved = run(client, "project.get");
	saved["midiParts"][0]["notes"] = Json::array();
	saved["midiParts"][0]["notes"].push_back(
		{{"id", 1234}, {"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 0},
			{"expressions", {point("plugin65536", 10, 100.0), point("plugin123", 0, 0.5), point("wobble", 0, 0.5)}}});
	const Project loaded = projectFromJson(saved);
	const std::vector<ExpressionPoint>& points = loaded.midiParts.at(part).notes.begin()->second.expressions;
	REQUIRE(points.size() == 1);
	CHECK(points[0].type == 65536);
	CHECK(points[0].value == 100.0); // not clamped: only the plugin knows its range
}

TEST_CASE("playback sends a note's expression points inside the note, as MIDI 1.0 its initial ones before its note-on",
	"[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	// 1000 samples long on channel 3; a point at the note's end and one past it don't play. The next note on the
	// channel has no points: it starts at MPE's initial values of what the channel's notes express.
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", ticksOf(100)}, {"length", ticksOf(1000)}, {"pitch", 62}, {"velocity", 0.5},
					 {"channel", 3},
					 {"expressions",
						 {point("tuning", 0, -48.0), point("brightness", ticksOf(500), 1.0),
							 point("volume", ticksOf(600), 1.0), point("pressure", ticksOf(1000), 1.0),
							 point("pressure", ticksOf(5000), 1.0)}}},
					{{"position", ticksOf(2000)}, {"length", ticksOf(500)}, {"pitch", 64}, {"velocity", 0.5},
						{"channel", 3}}}}});
	run(client, "audio.render", {{"frames", 64}});
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 7000}});
	std::vector<std::vector<int64_t>> played;
	for (const std::vector<int64_t>& each : capturedFrom(client, start))
		played.push_back({each[0], each[1], each.size() > 2 ? each[2] : -1});
	// Volume has no MPE message. MPE puts a note's initial pitch bend, pressure and CC 74 before its note-on, the
	// note's own or MPE's initial ones (bend centered, CC 74 at 64), so that its voice doesn't start at the bend
	// that the channel's previous note left.
	CHECK(played ==
		std::vector<std::vector<int64_t>>{{100, 0xE3, 0}, {100, 0xB3, 74}, {100, 0x93, 62}, {600, 0xB3, 74},
			{1100, 0x83, 62}, {2000, 0xE3, 0}, {2000, 0xB3, 74}, {2000, 0x93, 64}, {2500, 0x83, 64}});
}

TEST_CASE("a note's point within its first sample, not at its start, is its initial one", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	// Its tuning point lies 10 ticks after its start, within the sample it starts at, and it has none at 0.
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", ticksOf(100)}, {"length", ticksOf(1000)}, {"pitch", 62}, {"velocity", 0.5},
					{"channel", 3}, {"expressions", {point("tuning", 10, -48.0)}}}}}});
	run(client, "audio.render", {{"frames", 64}});
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 2000}});
	std::vector<std::vector<int64_t>> played;
	for (const std::vector<int64_t>& each : capturedFrom(client, start))
		if (each.size() > 3 && (each[1] == 0xE3 || each[1] == 0x93))
			played.push_back({each[0], each[1], each[1] == 0xE3 ? each[2] : 0, each[1] == 0xE3 ? each[3] : 0});
	// Its own bend, all the way down, before its note-on, and no centered one after it.
	CHECK(played == std::vector<std::vector<int64_t>>{{100, 0xE3, 0, 0}, {100, 0x93, 0, 0}});
}

TEST_CASE("splitting a part's notes keeps their expression where it was", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions",
						{point("tuning", 0, 0.0), point("pressure", 0, 0.5), point("tuning", g_beatTicks / 2, 2.0),
							point("brightness", g_beatTicks, 1.0), point("tuning", 3 * g_beatTicks / 2, 4.0)}}}}}});
	// At the first beat, 24000 samples.
	run(client, "event.split", {{"events", {part}}, {"positions", {24000}}, {"splitNotes", true}});
	const Json parts = run(client, "project.get").at("midiParts");
	REQUIRE(parts.size() == 2);
	Json left = parts[0];
	Json right = parts[1];
	if (left.at("position") != 0)
		std::swap(left, right);
	CHECK(pointsOf(left.at("notes").at(0)) ==
		Points{{"pressure", 0, 500}, {"tuning", 0, 0}, {"tuning", g_beatTicks / 2, 2000}});
	// The rest starts with the values at the split and goes on from there.
	CHECK(pointsOf(right.at("notes").at(0)) ==
		Points{{"brightness", 0, 1000}, {"pressure", 0, 500}, {"tuning", 0, 2000}, {"tuning", g_beatTicks / 2, 4000}});
}

TEST_CASE("note.split cuts notes with their expression where it was, note.glue joins it again", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 2},
					 {"probability", 0.5},
					 {"expressions",
						 {point("tuning", 0, 0.0), point("pressure", 0, 0.5), point("tuning", g_beatTicks / 2, 2.0),
							 point("brightness", g_beatTicks, 1.0), point("tuning", 3 * g_beatTicks / 2, 4.0)}}},
					{{"position", 3 * g_beatTicks}, {"length", g_beatTicks}, {"pitch", 62}, {"velocity", 0.5}}}}});
	const Json note = added.at("notes").at(0);
	const Json other = added.at("notes").at(1);
	// The cut at the first beat cuts the first note only; the rest keeps its values.
	const Json rests = run(
		client, "note.split", {{"part", part}, {"notes", {note.at("id"), other.at("id")}}, {"position", g_beatTicks}})
						   .at("notes");
	REQUIRE(rests.size() == 1);
	const Json& rest = rests[0];
	CHECK(rest.at("position") == g_beatTicks);
	CHECK(rest.at("length") == g_beatTicks);
	CHECK(rest.at("pitch") == 60);
	CHECK(rest.at("channel") == 2);
	CHECK(rest.at("probability") == 0.5);
	CHECK(pointsOf(rest) ==
		Points{{"brightness", 0, 1000}, {"pressure", 0, 500}, {"tuning", 0, 2000}, {"tuning", g_beatTicks / 2, 4000}});
	const auto notes = [&]
	{
		Json all = run(client, "project.get").at("midiParts").at(0).at("notes");
		std::sort(all.begin(), all.end(), [](const Json& a, const Json& b)
			{ return a.at("position").get<int64_t>() < b.at("position").get<int64_t>(); });
		return all;
	};
	Json now = notes();
	REQUIRE(now.size() == 3);
	CHECK(now[0].at("length") == g_beatTicks);
	CHECK(pointsOf(now[0]) == Points{{"pressure", 0, 500}, {"tuning", 0, 0}, {"tuning", g_beatTicks / 2, 2000}});
	CHECK(now[2].at("length") == g_beatTicks);

	// Glued, the note plays what the two played: its own points up to the rest's start, then the rest's, without the
	// points of the rest that only repeat the value that plays there. That is the expression the note had before the
	// cut, as it has no point that changes nothing.
	const Json glued =
		run(client, "note.glue", {{"part", part}, {"note", note.at("id")}, {"next", rest.at("id")}}).at("note");
	CHECK(glued.at("length") == 2 * g_beatTicks);
	CHECK(pointsOf(glued) ==
		Points{{"brightness", g_beatTicks, 1000}, {"pressure", 0, 500}, {"tuning", 0, 0},
			{"tuning", g_beatTicks / 2, 2000}, {"tuning", 3 * g_beatTicks / 2, 4000}});
	now = notes();
	REQUIRE(now.size() == 2);
	CHECK(now[0] == glued);
	CHECK_THAT(reject(client, "note.glue", {{"part", part}, {"note", other.at("id")}, {"next", note.at("id")}}),
		ContainsSubstring("must start after"));
}

TEST_CASE("glued after a split, a note loses only points at the cut that repeated the value before it", "[integration]")
{
	// Review of #1608: glue leaves out only the rest's points at its start that repeat what plays; one elsewhere that
	// repeats the value before it, in the first part or later in the rest, stays a point through the split and glue.
	// Review of #1676: at its start is within its first sample, so the point ten ticks after the cut goes too.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json note = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions",
						{point("tuning", 0, 0.0), point("tuning", g_beatTicks / 4, 0.0),
							point("tuning", g_beatTicks / 2, 2.0), point("tuning", g_beatTicks, 2.0),
							point("tuning", g_beatTicks + 10, 2.0), point("tuning", 3 * g_beatTicks / 2, 2.0)}}}}}})
						  .at("notes")
						  .at(0);
	const Json rest = run(client, "note.split", {{"part", part}, {"notes", {note.at("id")}}, {"position", g_beatTicks}})
						  .at("notes")
						  .at(0);
	const Json glued =
		run(client, "note.glue", {{"part", part}, {"note", note.at("id")}, {"next", rest.at("id")}}).at("note");
	CHECK(pointsOf(glued) ==
		Points{{"tuning", 0, 0}, {"tuning", g_beatTicks / 4, 0}, {"tuning", g_beatTicks / 2, 2000},
			{"tuning", 3 * g_beatTicks / 2, 2000}});
}

TEST_CASE("a note.split that cuts nothing leaves the project unmodified", "[integration]")
{
	// Review of #1480: no revision, so no modified project without an undo step to take it back.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json note = run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}}}}})
						  .at("notes")
						  .at(0);
	const Json before = run(client, "project.revision");
	for (const int64_t position : {int64_t{0}, g_beatTicks, 2 * g_beatTicks})
		CHECK(run(client, "note.split", {{"part", part}, {"notes", {note.at("id")}}, {"position", position}})
				.at("notes")
				.empty());
	CHECK(run(client, "project.revision") == before);
}

TEST_CASE("note.glue leaves out the next note's points from its end on: they didn't play", "[integration]")
{
	// Review of #1480: the next note ends after the first, and has points at and past its end, e.g. after a trim.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"expressions", {point("tuning", 0, 0.0)}}},
					{{"position", g_beatTicks / 2}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions",
							{point("tuning", 0, 1.0), point("tuning", g_beatTicks / 2, 2.0),
								point("tuning", g_beatTicks, 3.0), point("pressure", 2 * g_beatTicks, 0.5)}}}}}});
	const Json glued = run(client, "note.glue",
		{{"part", part}, {"note", added.at("notes").at(0).at("id")}, {"next", added.at("notes").at(1).at("id")}})
						   .at("note");
	CHECK(glued.at("length") == 3 * g_beatTicks / 2);
	CHECK(
		pointsOf(glued) == Points{{"tuning", 0, 0}, {"tuning", g_beatTicks / 2, 1000}, {"tuning", g_beatTicks, 2000}});
}

TEST_CASE(
	"note.glue gives the join the defaults of what the next note doesn't express, across a gap too", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"expressions",
						 {point("tuning", 0, 0.0), point("vibrato", 0, 0.5), point("tuning", g_beatTicks / 2, 2.0),
							 point("pressure", g_beatTicks / 2, 0.8), point("volume", g_beatTicks / 2, 2.0)}}},
					{{"position", 2 * g_beatTicks}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions", {point("pressure", 0, 0.3), point("brightness", g_beatTicks / 2, 1.0)}}}}}});
	const Json glued = run(client, "note.glue",
		{{"part", part}, {"note", added.at("notes").at(0).at("id")}, {"next", added.at("notes").at(1).at("id")}})
						   .at("note");
	CHECK(glued.at("length") == 3 * g_beatTicks);
	// Bent up and louder before the gap, the next note played unbent at unity gain: the join goes back to that.
	// Vibrato has no default, so the note keeps its own; the next note's pressure at its start is its own.
	CHECK(pointsOf(glued) ==
		Points{{"brightness", 5 * g_beatTicks / 2, 1000}, {"pressure", g_beatTicks / 2, 800},
			{"pressure", 2 * g_beatTicks, 300}, {"tuning", 0, 0}, {"tuning", g_beatTicks / 2, 2000},
			{"tuning", 2 * g_beatTicks, 0}, {"vibrato", 0, 500}, {"volume", g_beatTicks / 2, 2000},
			{"volume", 2 * g_beatTicks, 1000}});
}

TEST_CASE("note.glue of a note inside the first one goes on with the first one's expression after it", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 4 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"expressions",
						 {point("tuning", 0, 1.0), point("vibrato", 0, 0.3), point("tuning", 2 * g_beatTicks, 2.0),
							 point("tuning", 3 * g_beatTicks, 3.0)}}},
					{{"position", g_beatTicks}, {"length", 3 * g_beatTicks / 2}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions", {point("brightness", 0, 1.0), point("tuning", g_beatTicks / 2, -1.0)}}}}}});
	const Json glued = run(client, "note.glue",
		{{"part", part}, {"note", added.at("notes").at(0).at("id")}, {"next", added.at("notes").at(1).at("id")}})
						   .at("note");
	CHECK(glued.at("length") == 4 * g_beatTicks);
	// Up to the next note's end its expression, unbent at its start; then the first one's again, as it was there.
	// The vibrato that the next note doesn't express goes on through it, without a point after it.
	CHECK(pointsOf(glued) ==
		Points{{"brightness", g_beatTicks, 1000}, {"brightness", 5 * g_beatTicks / 2, 500}, {"tuning", 0, 1000},
			{"tuning", g_beatTicks, 0}, {"tuning", 3 * g_beatTicks / 2, -1000}, {"tuning", 5 * g_beatTicks / 2, 2000},
			{"tuning", 3 * g_beatTicks, 3000}, {"vibrato", 0, 300}});
}

TEST_CASE("note.glue gives pan and pressure their defaults at the join, and no point where the value plays already",
	"[integration]")
{
	// Review of #1470.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"expressions",
						 {point("pan", 0, 0.2), point("pressure", 0, 0.6), point("volume", 0, 1.0),
							 point("tuning", 0, 0.0), point("brightness", g_beatTicks / 2, 0.5)}}},
					{{"position", g_beatTicks}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions", {point("tuning", 0, 0.0), point("tuning", g_beatTicks / 2, 1.0)}}}}}});
	const Json glued = run(client, "note.glue",
		{{"part", part}, {"note", added.at("notes").at(0).at("id")}, {"next", added.at("notes").at(1).at("id")}})
						   .at("note");
	CHECK(glued.at("length") == 2 * g_beatTicks);
	// Panned and pressed before the join, the next note played centered without pressure. Volume, brightness and
	// tuning already have the value the next note starts with.
	CHECK(pointsOf(glued) ==
		Points{{"brightness", g_beatTicks / 2, 500}, {"pan", 0, 200}, {"pan", g_beatTicks, 500}, {"pressure", 0, 600},
			{"pressure", g_beatTicks, 0}, {"tuning", 0, 0}, {"tuning", 3 * g_beatTicks / 2, 1000},
			{"volume", 0, 1000}});
}

TEST_CASE("note.glue of a next note that starts inside the first one and ends after it", "[integration]")
{
	// Review of #1470: both notes have expression where they overlap.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"expressions",
						 {point("brightness", 0, 0.8), point("tuning", 0, 0.0),
							 point("tuning", 3 * g_beatTicks / 2, 1.0)}}},
					{{"position", g_beatTicks}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions", {point("tuning", 0, 2.0), point("pressure", g_beatTicks / 2, 0.5)}}}}}});
	const Json glued = run(client, "note.glue",
		{{"part", part}, {"note", added.at("notes").at(0).at("id")}, {"next", added.at("notes").at(1).at("id")}})
						   .at("note");
	CHECK(glued.at("length") == 3 * g_beatTicks);
	// From the next note's start on its expression: the first one's tuning point inside it never played.
	CHECK(pointsOf(glued) ==
		Points{{"brightness", 0, 800}, {"brightness", g_beatTicks, 500}, {"pressure", 3 * g_beatTicks / 2, 500},
			{"tuning", 0, 0}, {"tuning", g_beatTicks, 2000}});
}

TEST_CASE("note.glue takes a point within the next note's first sample as one it starts with", "[integration]")
{
	// Review of #1470: as playback does (RenderNote::startsWith), so the join gets no default before it.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"expressions", {point("tuning", 0, 2.0), point("pressure", 0, 0.4)}}},
					{{"position", g_beatTicks}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions", {point("tuning", 10, -1.0), point("pressure", ticksOf(2), 0.7)}}}}}});
	const Json glued = run(client, "note.glue",
		{{"part", part}, {"note", added.at("notes").at(0).at("id")}, {"next", added.at("notes").at(1).at("id")}})
						   .at("note");
	// The pressure point two samples in is not at its start: the next note started without pressure.
	CHECK(pointsOf(glued) ==
		Points{{"pressure", 0, 400}, {"pressure", g_beatTicks, 0}, {"pressure", g_beatTicks + ticksOf(2), 700},
			{"tuning", 0, 2000}, {"tuning", g_beatTicks + 10, -1000}});
}

TEST_CASE("note.glue leaves out a point within the next note's first sample only where its value already plays",
	"[integration]")
{
	// Review of #1519: what plays changes with each point the join keeps, and a point a few ticks in is at the start.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"expressions", {point("tuning", 0, 2.0), point("pressure", 0, 0.4)}}},
					{{"position", g_beatTicks}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
						{"expressions",
							{point("tuning", 0, 1.0), point("tuning", 10, 2.0), point("pressure", 10, 0.4)}}}}}});
	const Json glued = run(client, "note.glue",
		{{"part", part}, {"note", added.at("notes").at(0).at("id")}, {"next", added.at("notes").at(1).at("id")}})
						   .at("note");
	// Tuning 1 at the join changes what plays, so tuning 2 ten ticks later changes it again. The pressure ten ticks in
	// is within the first sample and repeats what plays: no point, and no default before it.
	CHECK(pointsOf(glued) ==
		Points{{"pressure", 0, 400}, {"tuning", 0, 2000}, {"tuning", g_beatTicks, 1000},
			{"tuning", g_beatTicks + 10, 2000}});
}

TEST_CASE("note.split and note.glue refuse notes the part doesn't have, and undo in one step", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_beatTicks}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}}}}});
	const Json first = added.at("notes").at(0).at("id");
	const Json second = added.at("notes").at(1).at("id");
	const auto notes = [&] { return run(client, "project.get").at("midiParts").at(0).at("notes"); };
	const Json before = notes();
	CHECK_THAT(
		reject(client, "note.split", {{"part", part}, {"notes", {first, 999999}}, {"position", g_beatTicks / 2}}),
		ContainsSubstring("no note 999999"));
	CHECK_THAT(reject(client, "note.glue", {{"part", part}, {"note", first}, {"next", 999999}}),
		ContainsSubstring("no note 999999"));
	CHECK_THAT(reject(client, "note.glue", {{"part", part}, {"note", 999999}, {"next", second}}),
		ContainsSubstring("no note 999999"));
	CHECK(notes() == before);

	// Both notes cut at once, then put back by one undo.
	CHECK(run(client, "note.split", {{"part", part}, {"notes", {first, second}}, {"position", 3 * g_beatTicks / 2}})
			  .at("notes")
			  .size() == 2);
	CHECK(notes().size() == 4);
	run(client, "history.undo");
	CHECK(notes() == before);

	// Overlapping notes glue to the later end, and one undo brings both back.
	const Json glued = run(client, "note.glue", {{"part", part}, {"note", first}, {"next", second}}).at("note");
	CHECK(glued.at("length") == 3 * g_beatTicks);
	CHECK(notes().size() == 1);
	run(client, "history.undo");
	CHECK(notes() == before);
}

TEST_CASE("resizing a note's start keeps its expression where it was", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json note = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", g_beatTicks}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {point("tuning", 0, 1.0), point("tuning", g_beatTicks / 2, 3.0)}}}}}})
						  .at("notes")
						  .at(0);
	const auto resize = [&](int64_t position)
	{
		return run(client, "note.set",
			{{"part", part},
				{"notes", {{{"id", note.at("id")}, {"position", position}, {"length", (2 * g_beatTicks) - position}}}}})
			.at("notes")
			.at(0);
	};
	// Later: the points before the new start become its initial values.
	CHECK(pointsOf(resize(5 * g_beatTicks / 4)) == Points{{"tuning", 0, 1000}, {"tuning", g_beatTicks / 4, 3000}});
	run(client, "history.undo");
	// Earlier: the initial values start at the new start, the other points stay where they were.
	CHECK(pointsOf(resize(g_beatTicks / 2)) == Points{{"tuning", 0, 1000}, {"tuning", g_beatTicks, 3000}});
}

TEST_CASE("sends before the modifiers get the notes' expression", "[integration]")
{
	for (const auto& [pre, bypass] : {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}})
	{
		Setup setup;
		Client& client = setup.client;
		const ObjectId part = addPart(client, setup.track);
		run(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", g_beatTicks / 4}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 2},
						{"expressions", {point("tuning", ticksOf(100), 12.0)}}}}}});
		// A send to another instrument track, which gets every event the send plays.
		const ObjectId other =
			run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", other}, {"instrument", "noteProbe"}});
		run(client, "channel.set",
			{{"channel", setup.channel}, {"recordEnable", false}, {"modifiers", {{"transpose", 12}}},
				{"midiSends",
					{{"pre", pre},
						{"slots", {{{"effect", "transformer"}, {"parameters", {{"value", 1}}}, {"output", other}}}}}}});
		run(client, "noteExpression.set", {{"track", setup.track}, {"bypass", bypass}});
		run(client, "audio.render", {{"frames", 64}});
		const auto start = run(client, "audio.get").at("position").get<int64_t>();
		run(client, "midi.capture", {{"start", true}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 1000}});
		std::vector<std::vector<int64_t>> sent; // what the other track's instrument played
		const Json capture = run(client, "midi.capture");
		for (const Json& captured : capture.at("captured"))
			if (captured.at("channel") == other)
				sent.push_back({captured.at("position").get<int64_t>() - start,
					captured.at("bytes").at(0).get<int64_t>(), captured.at("bytes").at(1).get<int64_t>()});
		INFO("sends " << (pre ? "pre" : "post") << (bypass ? ", expression bypassed" : ""));
		// The transformer moves the note with its expression (#1618), whose initial point comes before it; with the
		// track's expression bypassed, also the sends before the modifiers get the note alone.
		if (bypass)
			CHECK(sent == std::vector<std::vector<int64_t>>{{0, 0x92, 61}});
		else
			CHECK(sent == std::vector<std::vector<int64_t>>{{0, 0xE2, 0}, {0, 0x92, pre ? 61 : 73}, {100, 0xE2, 0}});
	}
}

TEST_CASE(
	"a project loads with expression points out of range clamped and unknown expressions left out", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {point("tuning", 10, 0.0)}}}}}});
	Json json = run(client, "project.get");
	json["midiParts"][0]["notes"][0]["expressions"] =
		Json::array({point("tuning", 10, 200.0), point("pressure", -5, -1.0), point("wobble", 0, 0.5)});
	const Project loaded = projectFromJson(json);
	const std::vector<ExpressionPoint>& points = loaded.midiParts.at(part).notes.begin()->second.expressions;
	REQUIRE(points.size() == 2);
	CHECK(points[0].type == gnubase::plugin::expressionId(gnubase::plugin::NoteExpression::Pressure));
	CHECK(points[0].position == 0);
	CHECK(points[0].value == 0.0);
	CHECK(points[1].type == gnubase::plugin::expressionId(gnubase::plugin::NoteExpression::Tuning));
	CHECK(points[1].value == 120.0);
}

TEST_CASE("expression points lie at most the longest project's end after their note's start", "[integration]")
{
	// #1831: so that a note's start plus a point's position can't overflow, as for positions and lengths (#1906).
	// Points past the note's end stay possible, as a note shortened by the trim tool keeps them.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	Json project = run(client, "project.get");
	const int64_t longest = longestProjectTicks(projectFromJson(project));
	const auto note = [](Json expressions)
	{
		return Json{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
			{"expressions", std::move(expressions)}};
	};
	const std::string bound = "must be at most " + std::to_string(longest);
	CHECK_THAT(reject(client, "note.add",
				   {{"part", part}, {"notes", Json::array({note(Json::array({point("tuning", longest + 1, 1.0)}))})}}),
		ContainsSubstring("notes[0].expressions[0].position " + bound));
	const Json id = run(client, "note.add",
		{{"part", part},
			{"notes",
				Json::array({note(Json::array({point("tuning", 2 * g_beatTicks, 1.0), point("pan", longest, 0.5)}))})}})
						.at("notes")
						.at(0)
						.at("id");
	CHECK_THAT(reject(client, "note.set",
				   {{"part", part},
					   {"notes",
						   Json::array({{{"id", id},
							   {"expressions", {point("pan", 0, 0.5), point("tuning", longest + 1, 1.0)}}}})}}),
		ContainsSubstring("notes[0].expressions[1].position " + bound));
	CHECK_THAT(reject(client, "note.replaceExpression",
				   {{"part", part}, {"type", "tuning"},
					   {"notes",
						   Json::array({{{"id", id}, {"from", 0}, {"to", longest + 1},
							   {"points", Json::array({{{"position", longest + 1}, {"value", 1.0}}})}}})}}),
		ContainsSubstring("notes[0].points[0].position " + bound));
	const Json changed = run(client, "note.replaceExpression",
		{{"part", part}, {"type", "tuning"},
			{"notes",
				Json::array({{{"id", id}, {"from", 0}, {"to", longest},
					{"points", Json::array({{{"position", longest}, {"value", 2.0}}})}}})}});
	CHECK(pointsOf(changed.at("notes").at(0)) == Points{{"pan", longest, 500}, {"tuning", longest, 2000}});

	// A project file can hold any position: loading cuts its points at the longest project.
	project = run(client, "project.get");
	project["midiParts"][0]["notes"][0]["expressions"] =
		Json::array({point("tuning", 10, 1.0), point("pan", std::numeric_limits<int64_t>::max(), 0.5)});
	const Project loaded = projectFromJson(project);
	const std::vector<ExpressionPoint>& points = loaded.midiParts.at(part).notes.begin()->second.expressions;
	REQUIRE(points.size() == 2);
	CHECK(points[0].position == 10);
	CHECK(points[1].position == longest);
}

TEST_CASE("note.replaceExpression replaces one expression's points in a span of each note and keeps the others",
	"[integration]")
{
	// The key editor's expression editor (#1795): an edit names only what its gesture went over, so that it doesn't
	// depend on the points that the editor's copy of the project has.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"expressions",
						 {point("tuning", 0, 1.0), point("tuning", 100, 2.0), point("pressure", 150, 0.5),
							 point("tuning", 200, 3.0), point("tuning", 300, 4.0)}}},
					{{"position", g_beatTicks}, {"length", g_beatTicks}, {"pitch", 62}, {"velocity", 0.5},
						{"expressions", {point("tuning", 0, 5.0)}}}}}});
	const Json first = added.at("notes").at(0).at("id");
	const Json second = added.at("notes").at(1).at("id");
	const auto noteOf = [&](const Json& id)
	{
		const Json project = run(client, "project.get"); // kept: a range-for keeps no temporary it reaches into
		for (const Json& note : project.at("midiParts").at(0).at("notes"))
			if (note.at("id") == id)
				return note;
		return Json();
	};
	const auto replace = [&](Json notes)
	{
		return run(client, "note.replaceExpression", {{"part", part}, {"type", "tuning"}, {"notes", std::move(notes)}});
	};

	// The tuning points from 100 to 200, both ends included, give way to the new ones; the pressure point between
	// them and the tuning points outside the span stay.
	const Json changed = replace(Json::array({{{"id", first}, {"from", 100}, {"to", 200},
		{"points", {{{"position", 150}, {"value", -2.0}}, {{"position", 120}, {"value", 7.0}}}}}}));
	REQUIRE(changed.at("notes").size() == 1);
	CHECK(pointsOf(changed.at("notes").at(0)) ==
		Points{{"pressure", 150, 500}, {"tuning", 0, 1000}, {"tuning", 120, 7000}, {"tuning", 150, -2000},
			{"tuning", 300, 4000}});
	// Sorted by position, a new point after the one of another expression at its position.
	std::vector<std::pair<std::string, int64_t>> order;
	const Json sorted = noteOf(first);
	for (const Json& each : sorted.at("expressions"))
		order.emplace_back(each.at("type").get<std::string>(), each.at("position").get<int64_t>());
	CHECK(order ==
		std::vector<std::pair<std::string, int64_t>>{
			{"tuning", 0}, {"tuning", 120}, {"pressure", 150}, {"tuning", 150}, {"tuning", 300}});
	CHECK(pointsOf(noteOf(second)) == Points{{"tuning", 0, 5000}});
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Change note expression");
	run(client, "history.undo");
	CHECK(pointsOf(noteOf(first)) ==
		Points{{"pressure", 150, 500}, {"tuning", 0, 1000}, {"tuning", 100, 2000}, {"tuning", 200, 3000},
			{"tuning", 300, 4000}});
	run(client, "history.redo");

	// Edits that a client made from the same state both stay (#1795): an erase, a draw elsewhere that knows nothing
	// of the erase, then an erase of the point the draw made.
	replace(Json::array({{{"id", first}, {"from", 290}, {"to", 310}, {"points", Json::array()}}}));
	replace(Json::array(
		{{{"id", first}, {"from", 400}, {"to", 400}, {"points", Json::array({{{"position", 400}, {"value", 9.0}}})}}}));
	CHECK(pointsOf(noteOf(first)) ==
		Points{{"pressure", 150, 500}, {"tuning", 0, 1000}, {"tuning", 120, 7000}, {"tuning", 150, -2000},
			{"tuning", 400, 9000}});
	replace({{{"id", first}, {"from", 390}, {"to", 410}, {"points", Json::array()}},
		{{"id", second}, {"from", 0}, {"to", 0}, {"points", Json::array({{{"position", 0}, {"value", 6.0}}})}}});
	CHECK(pointsOf(noteOf(first)) ==
		Points{{"pressure", 150, 500}, {"tuning", 0, 1000}, {"tuning", 120, 7000}, {"tuning", 150, -2000}});
	CHECK(pointsOf(noteOf(second)) == Points{{"tuning", 0, 6000}});
	// The edit of both notes is one undo step.
	run(client, "history.undo");
	CHECK(pointsOf(noteOf(second)) == Points{{"tuning", 0, 5000}});
	CHECK(pointsOf(noteOf(first)).size() == 5);

	// A note named twice gets both changes in order.
	const Json twice =
		replace({{{"id", second}, {"from", 0}, {"to", 0}, {"points", Json::array({{{"position", 0}, {"value", 8.0}}})}},
			{{"id", second}, {"from", 0}, {"to", 10}, {"points", Json::array({{{"position", 10}, {"value", 9.0}}})}}});
	REQUIRE(twice.at("notes").size() == 1);
	CHECK(pointsOf(twice.at("notes").at(0)) == Points{{"tuning", 10, 9000}});
}

TEST_CASE("noteExpression.trim trims points to the note and its release phase, and noteExpression.remove "
		  "removes all of them",
	"[integration]")
{
	// MIDI > Note Expression > Trim Note Expression to Note Length and Remove Note Expression (reference manual
	// p. 1314).
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const int64_t length = g_beatTicks;
	const int64_t release = 500;
	const Json added = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", length}, {"pitch", 60}, {"velocity", 0.5}, {"releaseLength", release},
					 {"expressions",
						 {point("tuning", 0, 1.0), point("pressure", 100, 0.5), point("tuning", length - 1, 2.0),
							 point("tuning", length, 3.0), point("tuning", length + release - 1, 4.0),
							 point("tuning", length + release, 5.0), point("cc74", length + release + 100, 0.5)}}},
					{{"position", length * 2}, {"length", length}, {"pitch", 62}, {"velocity", 0.5},
						{"expressions", {point("tuning", length, 6.0), point("tuning", 10, 7.0)}}}}}});
	const Json first = added.at("notes").at(0).at("id");
	const Json second = added.at("notes").at(1).at("id");
	const auto noteOf = [&](const Json& id)
	{
		const Json project = run(client, "project.get");
		for (const Json& partJson : project.at("midiParts").at(0).at("notes"))
			if (partJson.at("id") == id)
				return partJson;
		return Json();
	};
	// A point in the release phase stays; those at or after its end go.
	run(client, "noteExpression.trim", {{"parts", {part}}, {"notes", {first}}});
	CHECK(pointsOf(noteOf(first)) ==
		Points{{"pressure", 100, 500}, {"tuning", 0, 1000}, {"tuning", length - 1, 2000}, {"tuning", length, 3000},
			{"tuning", length + release - 1, 4000}});
	CHECK(pointsOf(noteOf(second)).size() == 2);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Trim note expression");
	run(client, "history.undo");
	CHECK(pointsOf(noteOf(first)).size() == 7);
	run(client, "history.redo");
	// The second note has no release phase: its point at the note's end goes too.
	run(client, "noteExpression.trim", {{"parts", {part}}, {"notes", {second}}});
	CHECK(pointsOf(noteOf(second)) == Points{{"tuning", 10, 7000}});
	// Trimming it again changes nothing and records no step.
	const size_t steps = run(client, "history.get").at("steps").size();
	CHECK(run(client, "noteExpression.trim", {{"parts", {part}}}).at("parts").empty());
	CHECK(run(client, "history.get").at("steps").size() == steps);
	// Remove Note Expression clears every note's points, one note or all of a part.
	run(client, "noteExpression.remove", {{"parts", {part}}, {"notes", {second}}});
	CHECK(pointsOf(noteOf(second)).empty());
	CHECK(pointsOf(noteOf(first)).size() == 5);
	run(client, "noteExpression.remove", {{"parts", {part}}});
	CHECK(pointsOf(noteOf(first)).empty());
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Remove note expression");
	run(client, "history.undo");
	CHECK(pointsOf(noteOf(first)).size() == 5);
	CHECK_THAT(reject(client, "noteExpression.remove", {{"parts", {part}}, {"notes", {123456}}}),
		ContainsSubstring("no note"));
}

TEST_CASE("a note.replaceExpression that changes nothing leaves the project unmodified", "[integration]")
{
	// An erase over a span without points of the expression, as the expression editor sends it for each note that its
	// gesture went over: no revision, so no modified project and no undo step.
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json id = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {point("pressure", 100, 0.5), point("tuning", 200, 1.0)}}}}}})
						.at("notes")
						.at(0)
						.at("id");
	const Json before = run(client, "project.revision");
	const size_t steps = run(client, "history.get").at("steps").size();
	CHECK(run(client, "note.replaceExpression",
		{{"part", part}, {"type", "tuning"},
			{"notes", Json::array({{{"id", id}, {"from", 0}, {"to", 150}, {"points", Json::array()}}})}})
			.at("notes")
			.empty());
	// The point that the note has already changes nothing either.
	CHECK(run(client, "note.replaceExpression",
		{{"part", part}, {"type", "tuning"},
			{"notes",
				Json::array({{{"id", id}, {"from", 150}, {"to", 250},
					{"points", Json::array({{{"position", 200}, {"value", 1.0}}})}}})}})
			.at("notes")
			.empty());
	CHECK(run(client, "project.revision") == before);
	CHECK(run(client, "history.get").at("steps").size() == steps);
}

TEST_CASE("note.replaceExpression refuses what it can't do and changes nothing then", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json id = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {point("tuning", 100, 1.0)}}}}}})
						.at("notes")
						.at(0)
						.at("id");
	const auto notes = [&] { return run(client, "project.get").at("midiParts").at(0).at("notes"); };
	const Json before = notes();
	const Json revision = run(client, "project.revision");
	// After a valid change, which the refusal must leave out too.
	const auto replace = [&](Json change, const std::string& type = "tuning")
	{
		Json changes = Json::array({{{"id", id}, {"from", 0}, {"to", 200}, {"points", Json::array()}}});
		changes.push_back(std::move(change));
		return reject(client, "note.replaceExpression", {{"part", part}, {"type", type}, {"notes", changes}});
	};
	CHECK_THAT(replace({{"id", 999999}, {"from", 0}, {"to", 10}, {"points", Json::array()}}),
		ContainsSubstring("no note 999999"));
	CHECK_THAT(replace({{"id", id}, {"from", 10}, {"to", 5}, {"points", Json::array()}}),
		ContainsSubstring("notes[1].to must not be before its from"));
	CHECK_THAT(
		replace({{"id", id}, {"from", 10}, {"to", 20}, {"points", Json::array({{{"position", 30}, {"value", 1.0}}})}}),
		ContainsSubstring("notes[1].points[0].position must be from 10 to 20"));
	CHECK_THAT(replace({{"id", id}, {"from", -20}, {"to", 20},
				   {"points", Json::array({{{"position", -10}, {"value", 1.0}}})}}),
		ContainsSubstring("must not be negative"));
	CHECK_THAT(
		replace({{"id", id}, {"from", 0}, {"to", 20}, {"points", Json::array({{{"position", 10}, {"value", 121.0}}})}}),
		ContainsSubstring("notes[1].points[0].value"));
	CHECK_THAT(
		replace({{"id", id}, {"from", 0}, {"to", 20}, {"points", Json::array({{{"position", 10}, {"value", 2.0}}})}},
			"pressure"),
		ContainsSubstring("notes[1].points[0].value"));
	CHECK_THAT(reject(client, "note.replaceExpression",
				   {{"part", part}, {"type", "wobble"},
					   {"notes", Json::array({{{"id", id}, {"from", 0}, {"to", 10}, {"points", Json::array()}}})}}),
		ContainsSubstring("there is no expression wobble"));
	CHECK_THAT(reject(client, "note.replaceExpression",
				   {{"part", 999999}, {"type", "tuning"},
					   {"notes", Json::array({{{"id", id}, {"from", 0}, {"to", 10}, {"points", Json::array()}}})}}),
		ContainsSubstring("no MIDI part 999999"));
	CHECK(notes() == before);
	CHECK(run(client, "project.revision") == revision);
}

TEST_CASE("note.replaceExpression reaches the shared copies of the part", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const Json id = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {point("tuning", 100, 1.0)}}}}}})
						.at("notes")
						.at(0)
						.at("id");
	run(client, "event.copy", {{"events", {part}}, {"ticks", 4 * g_beatTicks}, {"shared", true}});
	run(client, "note.replaceExpression",
		{{"part", part}, {"type", "volume"},
			{"notes",
				Json::array({{{"id", id}, {"from", 0}, {"to", 0},
					{"points", Json::array({{{"position", 0}, {"value", 3.5}}})}}})}});
	const Json parts = run(client, "project.get").at("midiParts");
	REQUIRE(parts.size() == 2);
	for (const Json& each : parts)
	{
		INFO("part " << each.at("id"));
		REQUIRE(each.at("notes").size() == 1);
		CHECK(pointsOf(each.at("notes").at(0)) == Points{{"tuning", 100, 1000}, {"volume", 0, 3500}});
	}
}

namespace
{
	// The track's note expression setup as project.get lists it with its channel.
	Json setupOf(Client& client, ObjectId channel)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each.at("noteExpression");
		return nullptr;
	}

	Json input(const char* type, const char* message, double min, double max)
	{
		return {{"type", type}, {"input", message}, {"min", min}, {"max", max}};
	}
}

TEST_CASE("MIDI expression input assignments round trip every kind through projects and input files", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	std::vector<std::string> types = {"pitchBend", "aftertouch", "polyPressure"};
	for (int controller = 0; controller < 128; ++controller)
		types.push_back("cc" + std::to_string(controller));
	Json inputs = Json::array();
	for (const std::string& type : types)
		inputs.push_back(input(type.c_str(), type.c_str(), 0.0, 1.0));
	run(client, "noteExpression.set", {{"track", setup.track}, {"inputs", inputs}});
	CHECK(setupOf(client, setup.channel).at("inputs") == inputs);
	const gnubase::test::TempDir dir;
	const std::string projectFile = (dir.path() / "midi-inputs.dawproject").u8string();
	const std::string inputFile = (dir.path() / "midi-inputs.neinput").u8string();
	run(client, "project.save", {{"path", projectFile}});
	run(client, "noteExpression.saveInputs", {{"track", setup.track}, {"path", inputFile}});
	run(client, "noteExpression.set", {{"track", setup.track}, {"inputs", {{{"type", "cc74"}, {"input", "none"}}}}});
	CHECK(setupOf(client, setup.channel).at("inputs").size() == 130);
	run(client, "history.undo");
	CHECK(setupOf(client, setup.channel).at("inputs") == inputs);
	run(client, "project.load", {{"path", projectFile}});
	CHECK(setupOf(client, setup.channel).at("inputs") == inputs);
	const Json other = run(client, "track.add", {{"type", "midi"}});
	const Json loaded =
		run(client, "noteExpression.loadInputs", {{"track", other.at("track").at("id")}, {"path", inputFile}});
	CHECK(loaded.at("noteExpression").at("inputs") == inputs);
	CHECK(!client.call("noteExpression.set", {{"track", setup.track}, {"inputs", {input("cc127", "cc1", 0.0, 2.0)}}})
			.ok());
	CHECK(setupOf(client, setup.channel).at("inputs") == inputs);
}

TEST_CASE("MIDI expression assignments play and record their messages on the notes they address", "[integration]")
{
	const auto& [type, high] = GENERATE(std::pair<std::string, std::vector<int>>{"cc0", {0xB1, 0, 127}},
		std::pair<std::string, std::vector<int>>{"cc74", {0xB1, 74, 127}},
		std::pair<std::string, std::vector<int>>{"cc127", {0xB1, 127, 127}},
		std::pair<std::string, std::vector<int>>{"pitchBend", {0xE1, 127, 127}},
		std::pair<std::string, std::vector<int>>{"aftertouch", {0xD1, 127}},
		std::pair<std::string, std::vector<int>>{"polyPressure", {0xA1, 60, 127}});
	const bool bypass = GENERATE(false, true);
	INFO(type << ", bypass " << bypass);
	std::vector<int> low = high;
	low.back() = 0;
	if (type == "pitchBend")
		low.at(1) = 0;
	Setup setup;
	Client& client = setup.client;
	run(client, "noteExpression.set",
		{{"track", setup.track}, {"bypass", bypass}, {"inputs", {input(type.c_str(), type.c_str(), 0.0, 1.0)}}});
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.record");
	run(client, "midi.inject",
		{{"channel", setup.channel},
			{"messages",
				{message(1000, {0x91, 60, 100}), message(1000, {0x91, 64, 100}), message(1000, {0x92, 60, 100}),
					message(2000, high), message(2500, {0xB1, 2, 64}), message(3000, {0x81, 60, 0}), message(3500, low),
					message(4000, {0x81, 64, 0}), message(4500, {0x82, 60, 0})}}});
	run(client, "audio.render", {{"frames", 5000}});
	std::vector<std::vector<int>> live;
	const Json capture = run(client, "midi.capture");
	for (const Json& played : capture.at("captured"))
	{
		const auto bytes = played.at("bytes").get<std::vector<int>>();
		if (bytes.at(0) == high.at(0) && (type.rfind("cc", 0) != 0 || bytes.at(1) == high.at(1)))
			live.push_back(bytes);
	}
	std::vector<std::vector<int>> expected;
	if (!bypass)
	{
		expected.push_back(high);
		if (type != "polyPressure")
		{
			expected.push_back(high);
			expected.push_back(low);
		}
	}
	CHECK(live == expected);
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitFor(client, "recording.added").is_object());
	const Json part = run(client, "project.get").at("midiParts").at(0);
	REQUIRE(part.at("controllers").size() == 1);
	CHECK(part.at("controllers").at(0).at("number") == 2);
	std::map<std::pair<int, int>, Points> points;
	for (const Json& note : part.at("notes"))
		points[{note.at("channel").get<int>(), note.at("pitch").get<int>()}] = pointsOf(note);
	CHECK(points[{1, 60}] == Points{{type, ticksOf(1000), 1000}});
	CHECK(points[{1, 64}] ==
		(type == "polyPressure" ? Points{} : Points{{type, ticksOf(1000), 1000}, {type, ticksOf(2500), 0}}));
	CHECK(points[{2, 60}].empty());
}

TEST_CASE("MIDI expression conversion keeps channels, poly pressure keys and unmatched controllers", "[integration]")
{
	const auto& [type, controllerType, number] =
		GENERATE(std::tuple<std::string, std::string, int>{"cc0", "controller", 0},
			std::tuple<std::string, std::string, int>{"cc74", "controller", 74},
			std::tuple<std::string, std::string, int>{"cc127", "controller", 127},
			std::tuple<std::string, std::string, int>{"pitchBend", "pitchBend", 0},
			std::tuple<std::string, std::string, int>{"aftertouch", "channelPressure", 0},
			std::tuple<std::string, std::string, int>{"polyPressure", "polyPressure", 60});
	INFO(type);
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	run(client, "noteExpression.set",
		{{"track", setup.track}, {"inputs", {input(type.c_str(), type.c_str(), 1.0, 0.0)}}});
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 1}},
					{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 64}, {"velocity", 0.5}, {"channel", 1}},
					{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
						{"channel", 2}}}}});
	Json controllers = Json::array();
	for (const int64_t at : {g_beatTicks / 2, 3 * g_beatTicks / 2, 3 * g_beatTicks})
	{
		Json controller = {{"position", at}, {"type", controllerType}, {"value", 1.0}, {"channel", 1}};
		if (controllerType == "controller" || controllerType == "polyPressure")
			controller["number"] = number;
		controllers.push_back(controller);
	}
	controllers.push_back({{"position", g_beatTicks / 2}, {"number", 2}, {"value", 0.5}, {"channel", 1}});
	run(client, "controller.add", {{"part", part}, {"controllers", controllers}});
	const Json before = run(client, "project.get").at("midiParts").at(0);
	run(client, "noteExpression.convert", {{"part", part}});
	const Json after = run(client, "project.get").at("midiParts").at(0);
	std::map<std::pair<int, int>, Points> points;
	for (const Json& note : after.at("notes"))
		points[{note.at("channel").get<int>(), note.at("pitch").get<int>()}] = pointsOf(note);
	// The last event comes after every note: into the release phase of those of its channel, or key, that ended last.
	CHECK(points[{1, 60}] ==
		(type == "polyPressure"
				? Points{{type, g_beatTicks / 2, 0}, {type, 3 * g_beatTicks / 2, 0}, {type, 3 * g_beatTicks, 0}}
				: Points{{type, g_beatTicks / 2, 0}}));
	CHECK(points[{1, 64}] ==
		(type == "polyPressure"
				? Points{}
				: Points{{type, g_beatTicks / 2, 0}, {type, 3 * g_beatTicks / 2, 0}, {type, 3 * g_beatTicks, 0}}));
	CHECK(points[{2, 60}].empty());
	CHECK(after.at("controllers").size() == 1);
	const Json revision = run(client, "project.revision");
	CHECK(run(client, "noteExpression.convert", {{"part", part}}).at("notes").empty());
	CHECK(run(client, "project.revision") == revision);
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("midiParts").at(0) == before);
}

TEST_CASE("noteExpression.set sets a track's bypass and input assignments, which the project keeps", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	CHECK(setupOf(client, setup.channel) == expressionSetup({{"bypass", false}}));

	events(client);
	const Json set = run(client, "noteExpression.set",
		{{"track", setup.track}, {"bypass", true},
			{"inputs", {input("tuning", "pitchBend", -12.0, 12.0), input("brightness", "cc74", 0.25, 0.75)}}});
	const Json expected = expressionSetup({{"bypass", true},
		{"inputs", {input("tuning", "pitchBend", -12.0, 12.0), input("brightness", "cc74", 0.25, 0.75)}}});
	CHECK(set == Json{{"track", setup.track}, {"noteExpression", expected}});
	// Clients that follow events, like the inspector, see the new setup.
	const std::vector<Json> changes = events(client)["channel.changed"];
	REQUIRE(changes.size() == 1);
	CHECK(changes[0].at("channel").at("id") == setup.channel);
	CHECK(changes[0].at("channel").at("noteExpression") == expected);
	CHECK(setupOf(client, setup.channel) == expected);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Change note expression setup");

	// What a call leaves out stays; an expression back at no input and its full range is no longer listed.
	run(client, "noteExpression.set",
		{{"track", setup.track},
			{"inputs",
				{{{"type", "brightness"}, {"max", 1.0}}, {{"type", "tuning"}, {"input", "none"}, {"min", -120.0}},
					{{"type", "tuning"}, {"max", 120.0}}, {{"type", "pressure"}, {"input", "aftertouch"}}}}});
	const Json changed = expressionSetup({{"bypass", true},
		{"inputs", {input("brightness", "cc74", 0.25, 1.0), input("pressure", "aftertouch", 0.0, 1.0)}}});
	CHECK(setupOf(client, setup.channel) == changed);

	// Saved and loaded with the project.
	const Project loaded = projectFromJson(run(client, "project.get"));
	CHECK(toJson(loaded.channels.at(setup.channel)).at("noteExpression") == changed);

	run(client, "history.undo");
	CHECK(setupOf(client, setup.channel) == expected);
	run(client, "history.undo");
	CHECK(setupOf(client, setup.channel) == expressionSetup({{"bypass", false}}));
}

TEST_CASE(
	"a project loads a note expression setup out of range clamped and what it doesn't know left out", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	Json json = run(client, "project.get");
	for (Json& each : json.at("channels"))
		if (each.at("id") == setup.channel)
			each["noteExpression"] = {{"bypass", true},
				{"inputs",
					{input("volume", "cc7", -1.0, 9.0), input("wobble", "cc1", 0.0, 1.0),
						input("pan", "cc200", 0.0, 0.5)}},
				{"hidden", {"wobble", "tuning"}},
				{"colors",
					{{{"type", "pan"}, {"color", "green"}}, {{"type", "wobble"}, {"color", "#ff0000"}},
						{{"type", "tuning"}, {"color", "#0000ff"}}}}};
	const Project loaded = projectFromJson(json);
	CHECK(toJson(loaded.channels.at(setup.channel)).at("noteExpression") ==
		expressionSetup(
			{{"bypass", true}, {"inputs", {input("volume", "cc7", 0.0, 4.0), input("pan", "none", 0.0, 0.5)}},
				{"hidden", Json::array({"tuning"})}, {"colors", {{{"type", "tuning"}, {"color", "#0000ff"}}}}}));
}

TEST_CASE("noteExpression.set hides expressions from the editors, which the project keeps", "[integration]")
{
	// The inspector's visibility (#2120, reference manual p. 1301): hidden lists them in the expressions' order.
	Setup setup;
	Client& client = setup.client;
	events(client);
	run(client, "noteExpression.set", {{"track", setup.track}, {"hidden", {"vibrato", "pan"}}});
	const auto hidden = [&] { return setupOf(client, setup.channel).at("hidden"); };
	CHECK(hidden() == Json{"pan", "vibrato"});
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Change note expression setup");
	// The editors read the notes again after it: not only channel.changed.
	CHECK(events(client)["noteExpression.changed"].size() == 1);
	// A call without it keeps it; saved and loaded with the project.
	run(client, "noteExpression.set", {{"track", setup.track}, {"bypass", true}});
	CHECK(hidden() == Json{"pan", "vibrato"});
	CHECK(events(client)["noteExpression.changed"].empty());
	const Project loaded = projectFromJson(run(client, "project.get"));
	CHECK(toJson(loaded.channels.at(setup.channel)).at("noteExpression").at("hidden") == Json{"pan", "vibrato"});
	CHECK_THAT(reject(client, "noteExpression.set", {{"track", setup.track}, {"hidden", {"pan", "wobble"}}}),
		ContainsSubstring("hidden"));
	run(client, "noteExpression.set", {{"track", setup.track}, {"hidden", Json::array()}});
	CHECK(hidden() == Json::array());
	run(client, "history.undo");
	CHECK(hidden() == Json{"pan", "vibrato"});
}

TEST_CASE("noteExpression.set gives expressions their parameter colors, which the project keeps", "[integration]")
{
	// Parameter Color (#2120, reference manual p. 1301): colors lists them in the expressions' order.
	Setup setup;
	Client& client = setup.client;
	events(client);
	run(client, "noteExpression.set",
		{{"track", setup.track},
			{"colors", {{{"type", "pan"}, {"color", "#00ff00"}}, {{"type", "volume"}, {"color", "#ff0000"}}}}});
	const auto colors = [&] { return setupOf(client, setup.channel).at("colors"); };
	const Json both = {{{"type", "volume"}, {"color", "#ff0000"}}, {{"type", "pan"}, {"color", "#00ff00"}}};
	CHECK(colors() == both);
	// The editors draw the expressions in them: they read the notes again.
	CHECK(events(client)["noteExpression.changed"].size() == 1);
	const Project loaded = projectFromJson(run(client, "project.get"));
	CHECK(toJson(loaded.channels.at(setup.channel)).at("noteExpression").at("colors") == both);
	// An empty color is the default again; a call without colors keeps them.
	run(client, "noteExpression.set", {{"track", setup.track}, {"colors", {{{"type", "volume"}, {"color", ""}}}}});
	run(client, "noteExpression.set", {{"track", setup.track}, {"bypass", true}});
	CHECK(colors() == Json{{{"type", "pan"}, {"color", "#00ff00"}}});
	CHECK_THAT(reject(client, "noteExpression.set",
				   {{"track", setup.track}, {"colors", {{{"type", "pan"}, {"color", "green"}}}}}),
		ContainsSubstring("#rrggbb"));
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(colors() == both);
}

TEST_CASE("MIDI expressions keep their visibility and parameter colors through save and undo", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	Json hidden = Json::array();
	Json colors = Json::array();
	for (const char* type : g_pointExpressionNames)
	{
		hidden.push_back(type);
		colors.push_back({{"type", type}, {"color", "#20c040"}});
	}
	Json reversed = hidden;
	std::reverse(reversed.begin(), reversed.end());
	events(client);
	run(client, "noteExpression.set", {{"track", setup.track}, {"hidden", reversed}, {"colors", colors}});
	const Json expected = setupOf(client, setup.channel);
	CHECK(expected.at("hidden") == hidden);
	CHECK(expected.at("colors") == colors);
	CHECK(events(client)["noteExpression.changed"].size() == 1);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "expressions.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "noteExpression.set",
		{{"track", setup.track}, {"hidden", Json::array()}, {"colors", {{{"type", "cc127"}, {"color", ""}}}}});
	CHECK(setupOf(client, setup.channel).at("hidden").empty());
	CHECK(setupOf(client, setup.channel).at("colors").size() == colors.size() - 1);
	run(client, "history.undo");
	CHECK(setupOf(client, setup.channel) == expected);
	run(client, "project.load", {{"path", file}});
	CHECK(setupOf(client, setup.channel) == expected);
	const Json before = run(client, "project.get");
	reject(client, "noteExpression.set", {{"track", setup.track}, {"hidden", {"cc128"}}});
	reject(
		client, "noteExpression.set", {{"track", setup.track}, {"colors", {{{"type", "cc74"}, {"color", "green"}}}}});
	CHECK(run(client, "project.get") == before);
}

TEST_CASE("an input assignment saved as a file loads into another track, replacing its assignments", "[integration]")
{
	// Save and Load Input Assignment (#2120, reference manual pp. 1302, 1304).
	Setup setup;
	Client& client = setup.client;
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "keyboard.neinput").u8string();
	run(client, "noteExpression.set",
		{{"track", setup.track}, {"bypass", true}, {"hidden", {"pan"}},
			{"colors", {{{"type", "pan"}, {"color", "#00ff00"}}}},
			{"inputs", {input("tuning", "pitchBend", -12.0, 12.0), input("brightness", "cc74", 0.25, 0.75)}}});
	const Json revision = run(client, "project.revision");
	run(client, "noteExpression.saveInputs", {{"track", setup.track}, {"path", file}});
	CHECK(run(client, "project.revision") == revision);

	const Json added = run(client, "track.add", {{"type", "instrument"}});
	const auto other = added.at("track").at("id").get<ObjectId>();
	const auto channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "noteExpression.set", {{"track", other}, {"inputs", {input("volume", "cc7", 0.0, 4.0)}}});
	run(client, "noteExpression.loadInputs", {{"track", other}, {"path", file}});
	// Only the inputs: the bypass, visibility and colors stay the track's own.
	CHECK(setupOf(client, channel) ==
		expressionSetup(
			{{"inputs", {input("tuning", "pitchBend", -12.0, 12.0), input("brightness", "cc74", 0.25, 0.75)}}}));
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Load input assignment");
	run(client, "history.undo");
	CHECK(setupOf(client, channel).at("inputs") == Json::array({input("volume", "cc7", 0.0, 4.0)}));

	// A file that isn't one changes nothing.
	const std::string broken = (dir.path() / "broken.neinput").u8string();
	std::ofstream(std::filesystem::u8path(broken), std::ios::binary) << "not json";
	CHECK_THAT(reject(client, "noteExpression.loadInputs", {{"track", other}, {"path", broken}}),
		ContainsSubstring("broken.neinput"));
	CHECK_THAT(reject(client, "noteExpression.loadInputs",
				   {{"track", other}, {"path", (dir.path() / "missing.neinput").u8string()}}),
		ContainsSubstring("can't open"));
	CHECK(setupOf(client, channel).at("inputs") == Json::array({input("volume", "cc7", 0.0, 4.0)}));
}

TEST_CASE("noteExpression.set refuses what it can't do and changes nothing then", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId audio = run(client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	const Json revision = run(client, "project.revision");
	CHECK_THAT(reject(client, "noteExpression.set", {{"track", audio}, {"bypass", true}}),
		ContainsSubstring("no MIDI or instrument track"));
	CHECK_THAT(reject(client, "noteExpression.set", {{"track", 999999}, {"bypass", true}}),
		ContainsSubstring("no MIDI or instrument track"));
	CHECK_THAT(reject(client, "noteExpression.set",
				   {{"track", setup.track}, {"bypass", true}, {"inputs", {{{"type", "tuning"}, {"input", "cc128"}}}}}),
		ContainsSubstring("input"));
	CHECK_THAT(reject(client, "noteExpression.set",
				   {{"track", setup.track}, {"inputs", {{{"type", "volume"}, {"max", 4.5}}}}}),
		ContainsSubstring("max must be 0 to 4"));
	CHECK_THAT(reject(client, "noteExpression.set",
				   {{"track", setup.track}, {"inputs", {{{"type", "tuning"}, {"min", -121.0}}}}}),
		ContainsSubstring("min must be -120 to 120"));
	CHECK(setupOf(client, setup.channel) == expressionSetup({{"bypass", false}}));
	CHECK(run(client, "project.revision") == revision);
}

TEST_CASE("a track's note expression bypass plays its notes without their expression", "[integration]")
{
	for (const bool bypass : {true, false})
	{
		Setup setup;
		Client& client = setup.client;
		const ObjectId part = addPart(client, setup.track);
		run(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", ticksOf(100)}, {"length", ticksOf(1000)}, {"pitch", 62}, {"velocity", 0.5},
						{"channel", 3},
						{"expressions", {point("tuning", 0, -48.0), point("brightness", ticksOf(500), 1.0)}}}}}});
		run(client, "noteExpression.set", {{"track", setup.track}, {"bypass", bypass}});
		run(client, "audio.render", {{"frames", 64}});
		const auto start = run(client, "audio.get").at("position").get<int64_t>();
		run(client, "midi.capture", {{"start", true}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 2000}});
		std::vector<std::vector<int64_t>> played;
		for (const std::vector<int64_t>& each : capturedFrom(client, start))
			played.push_back({each[0], each[1], each.size() > 2 ? each[2] : -1});
		INFO("bypass " << bypass);
		if (bypass)
			CHECK(played == std::vector<std::vector<int64_t>>{{100, 0x93, 62}, {1100, 0x83, 62}});
		else
			CHECK(played ==
				std::vector<std::vector<int64_t>>{
					{100, 0xE3, 0}, {100, 0xB3, 74}, {100, 0x93, 62}, {600, 0xB3, 74}, {1100, 0x83, 62}});
	}
}

TEST_CASE("a track's MIDI input plays the assigned messages as the expression of its held notes, over their ranges",
	"[integration]")
{
	for (const bool bypass : {false, true})
	{
		Setup setup;
		Client& client = setup.client;
		run(client, "noteExpression.set",
			{{"track", setup.track}, {"bypass", bypass},
				{"inputs",
					{input("brightness", "cc1", 0.0, 0.5), input("pan", "cc1", 1.0, 0.0),
						input("tuning", "pitchBend", -12.0, 12.0), input("pressure", "aftertouch", 0.0, 1.0)}}});
		run(client, "audio.render", {{"frames", 64}});
		run(client, "midi.capture", {{"start", true}});
		// CC 1 before the note finds none to play on; CC 7 isn't assigned and passes. Pitch bend at its center plays
		// a tuning of 0 on the held notes, aftertouch their pressure.
		run(client, "midi.inject",
			{{"channel", setup.channel},
				{"messages",
					{message(0, {0xB2, 1, 127}), message(0, {0x92, 60, 100}), message(0, {0x92, 64, 100}),
						message(0, {0xB2, 1, 127}), message(0, {0xB2, 7, 100}), message(0, {0x82, 60, 0}),
						message(0, {0x82, 64, 0}), message(0, {0x92, 67, 100}), message(0, {0xE2, 0, 64}),
						message(0, {0xD2, 100}), message(0, {0x82, 67, 0})}}});
		run(client, "audio.render", {{"frames", 128}});
		std::vector<std::vector<int64_t>> played;
		for (std::vector<int64_t>& each : capturedFrom(client, 0))
			played.emplace_back(each.begin() + 1, each.end());
		INFO("bypass " << bypass);
		// Brightness at the top of its range, half, as MIDI 1.0 CC 74 on each note, which the capture puts before a
		// note-on of the same frame; pan reversed, left, which MIDI 1.0 doesn't have. With the bypass the notes play
		// without it.
		if (bypass)
			CHECK(played ==
				std::vector<std::vector<int64_t>>{{0x92, 60, 100}, {0x92, 64, 100}, {0xB2, 7, 100}, {0x82, 60, 0},
					{0x82, 64, 0}, {0x92, 67, 100}, {0x82, 67, 0}});
		else
			CHECK(played ==
				std::vector<std::vector<int64_t>>{{0xB2, 74, 64}, {0x92, 60, 100}, {0xB2, 74, 64}, {0x92, 64, 100},
					{0xB2, 7, 100}, {0x82, 60, 0}, {0x82, 64, 0}, {0xE2, 0, 64}, {0xD2, 100}, {0x92, 67, 100},
					{0x82, 67, 0}});
	}
}

TEST_CASE("the note-offs of a block that assigned controllers fill still play", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "noteExpression.set", {{"track", setup.track}, {"inputs", {input("brightness", "cc1", 0.0, 1.0)}}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.capture", {{"start", true}});
	// Ten held notes and 110 CC 1 make 1100 expression events, more than a block holds, before the note-offs.
	Json messages = Json::array();
	for (int key = 60; key < 70; ++key)
		messages.push_back(message(0, {0x90, key, 100}));
	for (int i = 0; i < 110; ++i)
		messages.push_back(message(0, {0xB0, 1, i}));
	for (int key = 60; key < 70; ++key)
		messages.push_back(message(0, {0x80, key, 0}));
	run(client, "midi.inject", {{"channel", setup.channel}, {"messages", messages}});
	run(client, "audio.render", {{"frames", 128}});
	std::vector<int64_t> ended;
	for (const std::vector<int64_t>& each : capturedFrom(client, 0))
		if (each.size() > 2 && each[1] == 0x80)
			ended.push_back(each[2]);
	CHECK(ended == std::vector<int64_t>{60, 61, 62, 63, 64, 65, 66, 67, 68, 69});
}

TEST_CASE("a controller assigned to an expression records into the notes that sound as their expression points",
	"[integration]")
{
	// The bypass leaves it out of what plays, not of what records.
	const bool bypass = GENERATE(false, true);
	INFO("bypass " << bypass);
	Setup setup;
	Client& client = setup.client;
	run(client, "noteExpression.set",
		{{"track", setup.track}, {"bypass", bypass}, {"inputs", {input("brightness", "cc1", 0.0, 1.0)}}});
	run(client, "transport.record");
	run(client, "midi.inject",
		{{"channel", setup.channel},
			{"messages",
				{message(1000, {0x91, 60, 100}), message(1000, {0x91, 64, 100}), message(2000, {0xB1, 1, 127}),
					message(3000, {0x81, 60, 0}), message(3500, {0xB1, 1, 0}), message(4000, {0x81, 64, 0})}}});
	run(client, "audio.render", {{"frames", 5000}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitFor(client, "recording.added").is_object());
	const Json part = run(client, "project.get").at("midiParts").at(0);
	// Both notes get the value while they sound, the one still held the next one too; nothing records as a controller.
	CHECK(part.at("controllers").empty());
	REQUIRE(part.at("notes").size() == 2);
	std::map<int, Points> points;
	for (const Json& note : part.at("notes"))
		points[note.at("pitch").get<int>()] = pointsOf(note);
	CHECK(points[60] == Points{{"brightness", ticksOf(1000), 1000}});
	CHECK(points[64] == Points{{"brightness", ticksOf(1000), 1000}, {"brightness", ticksOf(2500), 0}});
}

TEST_CASE("noteExpression.convert turns a part's assigned controllers into the expression of the notes that sound",
	"[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	run(client, "noteExpression.set",
		{{"track", setup.track},
			{"inputs",
				{input("brightness", "cc1", 0.0, 0.5), input("tuning", "pitchBend", -12.0, 12.0),
					input("pressure", "aftertouch", 0.0, 1.0)}}});
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 0}},
					{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 64}, {"velocity", 0.5},
						{"channel", 1}}}}});
	// CC 1 on each note's channel; CC 7 isn't assigned, the last CC 1 comes after its channel's note, which gets a
	// release phase, and channel 2 has no note. Pitch bend at its center is a tuning of 0, aftertouch the pressure.
	run(client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", g_beatTicks / 2}, {"number", 1}, {"value", 1.0}, {"channel", 0}},
					{{"position", 3 * g_beatTicks / 2}, {"number", 1}, {"value", 0.5}, {"channel", 1}},
					{{"position", g_beatTicks / 2}, {"number", 7}, {"value", 0.5}, {"channel", 0}},
					{{"position", 3 * g_beatTicks}, {"number", 1}, {"value", 0.5}, {"channel", 0}},
					{{"position", 3 * g_beatTicks}, {"number", 1}, {"value", 0.5}, {"channel", 2}},
					{{"position", g_beatTicks / 4}, {"type", "pitchBend"}, {"value", 0.5}, {"channel", 0}},
					{{"position", g_beatTicks}, {"type", "channelPressure"}, {"value", 0.25}, {"channel", 1}}}}});
	const Json before = run(client, "project.get").at("midiParts").at(0);

	const Json converted = run(client, "noteExpression.convert", {{"part", part}});
	CHECK(converted.at("notes").size() == 2);
	const Json after = run(client, "project.get").at("midiParts").at(0);
	std::map<int, Points> points;
	std::map<int, int64_t> releases;
	for (const Json& note : after.at("notes"))
	{
		points[note.at("pitch").get<int>()] = pointsOf(note);
		releases[note.at("pitch").get<int>()] = note.value("releaseLength", int64_t{0});
	}
	CHECK(points[60] ==
		Points{{"brightness", g_beatTicks / 2, 500}, {"brightness", 3 * g_beatTicks, 250},
			{"tuning", g_beatTicks / 4, 0}});
	CHECK(releases == std::map<int, int64_t>{{60, (2 * g_beatTicks) + 1}, {64, 0}});
	CHECK(points[64] == Points{{"brightness", 3 * g_beatTicks / 2, 250}, {"pressure", g_beatTicks, 250}});
	std::vector<std::pair<int64_t, int>> left;
	for (const Json& controller : after.at("controllers"))
		left.emplace_back(controller.at("position").get<int64_t>(), controller.at("number").get<int>());
	std::sort(left.begin(), left.end());
	CHECK(left == std::vector<std::pair<int64_t, int>>{{g_beatTicks / 2, 7}, {3 * g_beatTicks, 1}});
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Convert to note expression");

	run(client, "history.undo");
	CHECK(run(client, "project.get").at("midiParts").at(0) == before);
	// Nothing to convert changes nothing.
	run(client, "noteExpression.set",
		{{"track", setup.track},
			{"inputs",
				{{{"type", "brightness"}, {"input", "none"}}, {{"type", "tuning"}, {"input", "none"}},
					{{"type", "pressure"}, {"input", "none"}}}}});
	CHECK(run(client, "noteExpression.convert", {{"part", part}}).at("notes").empty());
	CHECK(run(client, "project.get").at("midiParts").at(0) == before);
}

TEST_CASE("a note's release phase plays its expression after its end until its key plays again", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const auto brightness = [](int64_t samples, double value)
	{ return Json{{"type", "brightness"}, {"position", ticksOf(samples)}, {"value", value}}; };
	// Pitch 60 sounds up to 1000 and again from 3000; its release phase lasts until 5000. Pitch 64's ends at 2500.
	const Json notes = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", ticksOf(1000)}, {"pitch", 60}, {"velocity", 0.5},
					 {"releaseLength", ticksOf(4000)},
					 {"expressions",
						 {brightness(0, 1.0), brightness(2000, 0.5), brightness(3500, 0.25), brightness(4500, 0.75)}}},
					{{"position", 0}, {"length", ticksOf(1000)}, {"pitch", 64}, {"velocity", 0.5}, {"channel", 1},
						{"releaseLength", ticksOf(1500)},
						{"expressions", {brightness(0, 1.0), brightness(1500, 0.5), brightness(2500, 0.25)}}},
					{{"position", ticksOf(3000)}, {"length", ticksOf(1000)}, {"pitch", 60}, {"velocity", 0.5}}}}})
						   .at("notes");
	CHECK(notes.at(0).at("releaseLength") == ticksOf(4000));
	CHECK(!notes.at(2).contains("releaseLength"));
	const auto played = [&client]
	{
		run(client, "midi.capture", {{"start", true}});
		run(client, "transport.locate", {{"position", 0}});
		const int64_t start = run(client, "audio.get").at("position").get<int64_t>();
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 6400}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 64}});
		std::vector<std::vector<int64_t>> controls;
		for (const std::vector<int64_t>& each : capturedFrom(client, start))
			if ((each[1] & 0xF0) == 0xB0)
				controls.push_back({each[0], each[1], each[3]});
		return controls;
	};
	CHECK(played() ==
		std::vector<std::vector<int64_t>>{{0, 0xB0, 127}, {0, 0xB1, 127}, {1500, 0xB1, 64}, {2000, 0xB0, 64},
			{3000, 0xB0, 64}}); // MPE's initial value of the second note, and nothing of the first one's any more

	// The bypass leaves it out, and it ends with the part.
	run(client, "noteExpression.set", {{"track", setup.track}, {"bypass", true}});
	CHECK(played().empty());
	run(client, "history.undo");
	run(client, "midiPart.set", {{"part", part}, {"length", ticksOf(1800)}});
	CHECK(played() == std::vector<std::vector<int64_t>>{{0, 0xB0, 127}, {0, 0xB1, 127}, {1500, 0xB1, 64}});
}

TEST_CASE("a locate into a release phase that just played doesn't play it without its note", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", ticksOf(1000)}, {"pitch", 60}, {"velocity", 0.5},
					{"releaseLength", ticksOf(4000)},
					{"expressions", {point("brightness", 0, 1.0), point("brightness", ticksOf(2000), 0.5)}}}}}});
	run(client, "midi.capture", {{"start", true}});
	const int64_t start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 1536}});
	run(client, "transport.locate", {{"position", 1200}});
	run(client, "audio.render", {{"frames", 1536}});
	std::vector<std::vector<int64_t>> controls;
	for (const std::vector<int64_t>& each : capturedFrom(client, start))
		if ((each[1] & 0xF0) == 0xB0 && each[2] == 74)
			controls.push_back(each);
	CHECK(controls == std::vector<std::vector<int64_t>>{{0, 0xB0, 74, 127}});
}

TEST_CASE("a release phase goes with its note when it is cut, glued, stretched and saved", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId part = addPart(client, setup.track);
	const auto notes = [&client] { return run(client, "project.get").at("midiParts").at(0).at("notes"); };
	const ObjectId note = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"releaseLength", g_beatTicks},
					{"expressions",
						{{{"type", "brightness"}, {"position", (5 * g_beatTicks) / 2}, {"value", 0.5}}}}}}}})
							  .at("notes")
							  .at(0)
							  .at("id")
							  .get<ObjectId>();
	const Json before = notes();
	CHECK(toJson(projectFromJson(run(client, "project.get")).midiParts.at(part)).at("notes") == before);

	run(client, "note.split", {{"part", part}, {"notes", {note}}, {"position", g_beatTicks}});
	Json split = notes();
	REQUIRE(split.size() == 2);
	std::sort(split.begin(), split.end(), [](const Json& a, const Json& b) { return a["position"] < b["position"]; });
	CHECK(!split.at(0).contains("releaseLength"));
	CHECK(split.at(0).value("expressions", Json::array()).empty());
	CHECK(split.at(1).at("releaseLength") == g_beatTicks);
	CHECK(pointsOf(split.at(1)) == Points{{"brightness", (3 * g_beatTicks) / 2, 500}});
	run(client, "note.glue", {{"part", part}, {"note", split.at(0).at("id")}, {"next", split.at(1).at("id")}});
	REQUIRE(notes().size() == 1);
	CHECK(notes().at(0).at("releaseLength") == g_beatTicks);
	CHECK(pointsOf(notes().at(0)) == Points{{"brightness", (5 * g_beatTicks) / 2, 500}});

	run(client, "note.set", {{"part", part}, {"notes", {{{"id", note}, {"releaseLength", 0}}}}});
	CHECK(!notes().at(0).contains("releaseLength"));
	CHECK_THAT(reject(client, "note.set", {{"part", part}, {"notes", {{{"id", note}, {"releaseLength", -1}}}}}),
		ContainsSubstring("releaseLength"));
	CHECK_THAT(
		reject(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", 1}, {"pitch", 60}, {"velocity", 0.5}, {"releaseLength", -1}}}}}),
		ContainsSubstring("releaseLength"));
}

TEST_CASE("Record MIDI as Note Expression records unassigned messages as their own kinds while a note is held",
	"[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "noteExpression.set",
		{{"track", setup.track}, {"recordMidi", true},
			{"inputs", {input("brightness", "cc1", 0.0, 1.0), input("cc11", "none", 0.0, 0.5)}}});
	run(client, "transport.record");
	run(client, "midi.inject",
		{{"channel", setup.channel},
			{"messages",
				{message(500, {0xB0, 7, 127}), message(1000, {0x90, 60, 100}), message(2000, {0xB0, 7, 0}),
					message(2000, {0xB0, 1, 127}), message(2000, {0xB0, 11, 127}), message(2000, {0xE0, 0, 64}),
					message(2000, {0xB0, 64, 127}), message(2000, {0xB0, 66, 127}), message(2000, {0xB0, 69, 127}),
					message(2000, {0xA0, 62, 127}), message(3000, {0x80, 60, 0})}}});
	run(client, "audio.render", {{"frames", 5000}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitFor(client, "recording.added").is_object());
	const Json part = run(client, "project.get").at("midiParts").at(0);
	REQUIRE(part.at("notes").size() == 1);
	// CC 1 is assigned, CC 11 goes over its kind's range. What no note is held for, and the pedals, stay messages.
	CHECK(pointsOf(part.at("notes").at(0)) ==
		Points{{"brightness", ticksOf(1000), 1000}, {"cc11", ticksOf(1000), 500}, {"cc7", ticksOf(1000), 0},
			{"pitchBend", ticksOf(1000), 500}});
	std::vector<std::string> left;
	for (const Json& controller : part.at("controllers"))
		left.push_back(controller.at("type").get<std::string>() + std::to_string(controller.at("number").get<int>()));
	std::sort(left.begin(), left.end());
	CHECK(left ==
		std::vector<std::string>{"controller64", "controller66", "controller69", "controller7", "polyPressure62"});

	// Convert to Note Expression takes the same: CC 7 comes before every note, and the pedals are none.
	run(client, "noteExpression.set", {{"track", setup.track}, {"recordMidi", false}});
	CHECK(run(client, "noteExpression.convert", {{"part", part.at("id")}}).at("notes").empty());
	run(client, "noteExpression.set", {{"track", setup.track}, {"recordMidi", true}});
	run(client, "controller.add",
		{{"part", part.at("id")},
			{"controllers", {{{"position", ticksOf(1500)}, {"number", 7}, {"value", 1.0}, {"channel", 0}}}}});
	const Json converted = run(client, "noteExpression.convert", {{"part", part.at("id")}}).at("notes");
	REQUIRE(converted.size() == 1);
	CHECK(run(client, "project.get").at("midiParts").at(0).at("controllers").size() == 5);
}

TEST_CASE("a key released while Record MIDI as Note Expression is off isn't held when it is on again", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const auto switchTo = [&](bool on)
	{
		run(client, "noteExpression.set", {{"track", setup.track}, {"recordMidi", on}});
		run(client, "audio.render", {{"frames", 64}});
	};
	const auto play = [&](std::vector<int> bytes)
	{
		run(client, "midi.inject",
			{{"channel", setup.channel}, {"messages", Json::array({message(0, std::move(bytes))})}});
		run(client, "audio.render", {{"frames", 64}});
	};
	switchTo(true);
	play({0x90, 60, 100});
	switchTo(false);
	play({0x80, 60, 0});
	switchTo(true);
	run(client, "transport.record");
	play({0xB0, 7, 100});
	play({0x90, 62, 100});
	play({0x80, 62, 0});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitFor(client, "recording.added").is_object());
	const Json part = run(client, "project.get").at("midiParts").at(0);
	REQUIRE(part.at("controllers").size() == 1);
	CHECK(part.at("controllers").at(0).at("number") == 7);
}

namespace
{
	// A track that overdubs brightness from CC 1, with a part whose notes sound at 1000-3000 (pitch 60, with points at
	// its start and at 2000 and 2500 after it) and at 4000-6000 (pitch 64, on another channel).
	struct OverdubSetup : Setup
	{
		explicit OverdubSetup(bool latch)
		{
			part = addPart(client, track);
			const auto point = [](const char* type, int64_t samples)
			{ return Json{{"type", type}, {"position", ticksOf(samples)}, {"value", 0.25}}; };
			run(client, "note.add",
				{{"part", part},
					{"notes",
						{{{"position", ticksOf(1000)}, {"length", ticksOf(2000)}, {"pitch", 60}, {"velocity", 0.5},
							 {"expressions",
								 {point("brightness", 0), point("pan", 700), point("brightness", 1000),
									 point("brightness", 1500)}}},
							{{"position", ticksOf(4000)}, {"length", ticksOf(2000)}, {"pitch", 64}, {"velocity", 0.5},
								{"channel", 3}}}}});
			run(client, "noteExpression.set",
				{{"track", track}, {"overdub", true}, {"latchBuffer", latch},
					{"inputs", {input("brightness", "cc1", 0.0, 1.0)}}});
			run(client, "audio.render", {{"frames", 64}});
		}

		// Records the messages at these positions of the project from its start on.
		void record(const Json& messages, int64_t frames = 8000)
		{
			run(client, "midi.capture", {{"start", true}});
			start = run(client, "audio.get").at("position").get<int64_t>();
			run(client, "transport.record");
			Json moved = messages;
			for (Json& each : moved)
				each["position"] = each.at("position").get<int64_t>() + start;
			run(client, "midi.inject", {{"channel", channel}, {"messages", moved}});
			run(client, "audio.render", {{"frames", frames}});
			run(client, "transport.stop");
			run(client, "audio.render", {{"frames", 640}});
		}

		// The only part's notes' points by pitch.
		std::map<int, Points> points()
		{
			const Json parts = run(client, "project.get").at("midiParts");
			REQUIRE(parts.size() == 1);
			CHECK(parts.at(0).at("controllers").empty());
			CHECK(parts.at(0).at("notes").size() == 2);
			std::map<int, Points> found;
			for (const Json& note : parts.at(0).at("notes"))
				found[note.at("pitch").get<int>()] = pointsOf(note);
			return found;
		}

		// The CC 74 values that played since the recording started, as [position, channel, value].
		std::vector<std::vector<int64_t>> controls()
		{
			std::vector<std::vector<int64_t>> played;
			for (const std::vector<int64_t>& each : capturedFrom(client, start))
				if ((each[1] & 0xF0) == 0xB0 && each[2] == 74)
					played.push_back({each[0], each[1] & 0x0F, each[3]});
			return played;
		}

		ObjectId part = 0;
		int64_t start = 0;
	};
}

TEST_CASE(
	"Overdub Note Expression records assigned messages into the notes that play, and nothing else", "[integration]")
{
	OverdubSetup f(false);
	const std::map<int, Points> before = f.points();
	// A key played along and CC 7 record nothing. CC 1 before the notes and between them finds none.
	f.record({message(500, {0xB0, 1, 127}), message(1200, {0x90, 50, 100}), message(1200, {0xB0, 7, 100}),
		message(1400, {0xB0, 1, 127}), message(2200, {0xB0, 1, 0}), message(3500, {0xB0, 1, 127}),
		message(5000, {0xB0, 1, 127}), message(5500, {0x80, 50, 0})});
	REQUIRE(waitFor(f.client, "recording.added").is_object());
	const std::map<int, Points> after = f.points();
	// From the first new point to the last one they replace the old ones; the other expression stays.
	CHECK(after.at(60) ==
		Points{{"brightness", 0, 250}, {"brightness", ticksOf(400), 1000}, {"brightness", ticksOf(1200), 0},
			{"brightness", ticksOf(1500), 250}, {"pan", ticksOf(700), 250}});
	CHECK(after.at(64) == Points{{"brightness", ticksOf(1000), 1000}});
	// They played on the notes as they came, the notes' own points beside them.
	CHECK(f.controls() ==
		std::vector<std::vector<int64_t>>{{1000, 0, 32}, {1400, 0, 127}, {1400, 0, 127}, {2000, 0, 32}, {2200, 0, 0},
			{2200, 0, 0}, {2500, 0, 32}, {3500, 0, 127}, {5000, 0, 127}, {5000, 3, 127}});
	run(f.client, "history.undo");
	CHECK(f.points() == before);

	// Off, the track records what it did: a new part with the note played.
	run(f.client, "noteExpression.set", {{"track", f.track}, {"overdub", false}});
	f.record({message(100, {0x90, 50, 100}), message(200, {0x80, 50, 0})}, 1000);
	REQUIRE(waitFor(f.client, "recording.added").is_object());
	CHECK(run(f.client, "project.get").at("midiParts").size() == 2);
}

TEST_CASE("the latch buffer gives the notes that overdubbing passes the controls' latest values", "[integration]")
{
	OverdubSetup f(true);
	// Set before recording starts, while the transport stands.
	run(f.client, "midi.inject", {{"channel", f.channel}, {"messages", {message(0, {0xB0, 1, 127})}}});
	run(f.client, "audio.render", {{"frames", 128}});

	SECTION("they replace the notes' points of the expression")
	{
		f.record(Json::array({message(4500, {0xB0, 1, 0})}));
		REQUIRE(waitFor(f.client, "recording.added").is_object());
		const std::map<int, Points> after = f.points();
		CHECK(after.at(60) == Points{{"brightness", 0, 1000}, {"pan", ticksOf(700), 250}});
		CHECK(after.at(64) == Points{{"brightness", 0, 1000}, {"brightness", ticksOf(500), 0}});
		// The first note plays the latched value alone, though it had points of its own.
		CHECK(f.controls() == std::vector<std::vector<int64_t>>{{1000, 0, 127}, {4000, 3, 127}, {4500, 3, 0}});
	}
	SECTION("Reset Latch Buffer empties it")
	{
		run(f.client, "noteExpression.resetLatchBuffer", {{"track", f.track}});
		run(f.client, "audio.render", {{"frames", 64}});
		const std::map<int, Points> before = f.points();
		const Json revision = run(f.client, "project.revision");
		f.record(Json::array());
		CHECK(f.points() == before);
		CHECK(run(f.client, "project.revision") == revision);
		CHECK(f.controls().size() == 3);
		CHECK_THAT(reject(f.client, "noteExpression.resetLatchBuffer", {{"track", 999}}), ContainsSubstring("999"));
	}
	SECTION("switched off, it is empty when it is switched on again")
	{
		run(f.client, "noteExpression.set", {{"track", f.track}, {"latchBuffer", false}});
		run(f.client, "audio.render", {{"frames", 64}});
		run(f.client, "noteExpression.set", {{"track", f.track}, {"latchBuffer", true}});
		const std::map<int, Points> before = f.points();
		f.record(Json::array());
		CHECK(f.points() == before);
	}
	SECTION("the end of a recorded cycle resets it")
	{
		run(f.client, "transport.set", {{"left", 0}, {"right", 3200}, {"cycle", true}});
		// The second lap changes nothing: it has no values.
		f.record(Json::array(), 6400);
		REQUIRE(waitFor(f.client, "recording.added").is_object());
		CHECK(f.points().at(60) == Points{{"brightness", 0, 1000}, {"pan", ticksOf(700), 250}});
		CHECK(f.controls() ==
			std::vector<std::vector<int64_t>>{{1000, 0, 127}, {4200, 0, 32}, {5200, 0, 32}, {5700, 0, 32}});
	}
	SECTION("so does that of a cycle that punches in and out, before the punch in")
	{
		run(f.client, "transport.set",
			{{"left", 0}, {"right", 6400}, {"cycle", true}, {"lockPunchToLocators", false}, {"punchInPosition", 800},
				{"punchOutPosition", 3200}, {"punchIn", true}, {"punchOut", true}});
		std::vector<std::vector<int64_t>> played = {{1000, 0, 127}, {4000, 3, 127}};
		Points recorded = {{"brightness", 0, 1000}, {"pan", ticksOf(700), 250}};
		Json messages = Json::array();
		SECTION("without a new value the second lap plays the notes' own points and records nothing")
		{
			played.insert(played.end(), {{7400, 0, 32}, {8400, 0, 32}, {8900, 0, 32}});
		}
		SECTION("one that comes after the lap starts, still punched out, plays and records from the punch in on")
		{
			messages.push_back(message(6900, {0xB0, 1, 0}));
			played.push_back({7400, 0, 0});
			recorded.front() = {"brightness", 0, 0};
		}
		f.record(messages, 9600);
		REQUIRE(waitFor(f.client, "recording.added").is_object());
		CHECK(f.points().at(60) == recorded);
		CHECK(f.controls() == played);
	}
	SECTION("so does that of a cycle that only another track records")
	{
		const auto enable = [&f](const Json& channel, bool on)
		{ run(f.client, "channel.set", {{"channel", channel}, {"recordEnable", on}}); };
		const Json other = run(f.client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
		enable(f.channel, false);
		enable(other, true);
		run(f.client, "transport.set", {{"left", 0}, {"right", 3200}, {"cycle", true}});
		const std::map<int, Points> before = f.points();
		f.record(Json::array(), 6400);
		run(f.client, "transport.set", {{"cycle", false}});
		run(f.client, "transport.locate", {{"position", 0}});
		enable(other, false);
		enable(f.channel, true);
		f.record(Json::array());
		CHECK(f.points() == before);
		CHECK(f.controls().size() == 3);
	}
	SECTION("a reset while recording ends the values, whatever channels the record filter leaves out")
	{
		run(f.client, "settings.set", {{"key", "midi.recordFilter"}, {"value", {{"channels", {1}}}}});
		run(f.client, "midi.inject", {{"channel", f.channel}, {"messages", {message(0, {0xB1, 1, 127})}}});
		run(f.client, "audio.render", {{"frames", 64}});
		run(f.client, "transport.record");
		run(f.client, "audio.render", {{"frames", 2240}});
		run(f.client, "noteExpression.resetLatchBuffer", {{"track", f.track}});
		run(f.client, "audio.render", {{"frames", 5760}});
		run(f.client, "transport.stop");
		run(f.client, "audio.render", {{"frames", 640}});
		REQUIRE(waitFor(f.client, "recording.added").is_object());
		CHECK(f.points().at(60) ==
			Points{{"brightness", 0, 1000}, {"brightness", ticksOf(1500), 250}, {"pan", ticksOf(700), 250}});
		CHECK(f.points().at(64).empty());
	}
}

TEST_CASE("a recording that Re-Record throws away overdubs no note expression", "[integration]")
{
	OverdubSetup f(false);
	const std::map<int, Points> before = f.points();
	run(f.client, "transport.set", {{"recordMode", "reRecord"}});
	const auto from = run(f.client, "audio.get").at("position").get<int64_t>();
	run(f.client, "transport.record");
	run(f.client, "midi.inject", {{"channel", f.channel}, {"messages", {message(from + 2200, {0xB0, 1, 127})}}});
	run(f.client, "audio.render", {{"frames", 3000}});
	// It makes no part, so none shows while it records.
	const Json changed = waitFor(f.client, "recording.changed");
	REQUIRE(changed.is_object());
	CHECK(changed.at("tracks").empty());
	run(f.client, "transport.record");
	run(f.client, "midi.inject", {{"channel", f.channel}, {"messages", {message(from + 8000, {0xB0, 1, 127})}}});
	run(f.client, "audio.render", {{"frames", 8000}});
	run(f.client, "transport.stop");
	run(f.client, "audio.render", {{"frames", 640}});
	REQUIRE(waitFor(f.client, "recording.added").is_object());
	CHECK(f.points().at(60) == before.at(60));
	CHECK(f.points().at(64) == Points{{"brightness", ticksOf(1000), 1000}});

	run(f.client, "history.undo");
	run(f.client, "recording.add",
		{{"discarded", true},
			{"tracks",
				{{{"track", f.track}, {"takes", {{{"position", 0}, {"length", 8000}}}},
					{"overdub", {{{"position", 2200}, {"type", "brightness"}, {"value", 1.0}}}}}}}});
	CHECK(f.points() == before);
}

TEST_CASE("Overdub Note Expression and the latch buffer switch on while the device runs", "[integration]")
{
	// The audio thread reads what a track overdubs in every block: the thread sanitizer sees whether the switches
	// touch it meanwhile.
	Setup setup;
	Client& client = setup.client;
	const auto playOn = [&client]
	{
		const auto position = [&client] { return run(client, "audio.get").at("position").get<int64_t>(); };
		const int64_t until = position() + 256;
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (position() < until && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		CHECK(position() >= until);
	};
	run(client, "audio.start");
	run(client, "transport.record");
	for (const char* flag : {"overdub", "latchBuffer"})
	{
		const Json added = run(client, "track.add", {{"type", "instrument"}});
		const Json channel = added.at("channel").at("id");
		run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
		playOn();
		run(client, "noteExpression.set",
			{{"track", added.at("track").at("id")}, {flag, true}, {"inputs", {input("brightness", "cc1", 0.0, 1.0)}}});
		run(client, "midi.inject", {{"channel", channel}, {"messages", {message(0, {0xB0, 1, 127})}}});
		playOn();
	}
	run(client, "transport.stop");
	CHECK(run(client, "audio.stop").at("running") == false);
}

TEST_CASE("recording.add puts overdubbed expression into the notes of the parts that play", "[integration]")
{
	OverdubSetup f(true);
	const std::map<int, Points> before = f.points();
	const auto add = [&f](const Json& points, bool latched, int64_t length = 8000)
	{
		return run(f.client, "recording.add",
			{{"tracks",
				{{{"track", f.track}, {"takes", {{{"position", 0}, {"length", length}}}}, {"overdub", points},
					{"latched", latched}}}}});
	};
	const auto point = [](const char* type, int64_t position, double value)
	{ return Json{{"type", type}, {"position", position}, {"value", value}}; };

	// Poly pressure reaches its key's notes, and a note's release phase takes expression too (p. 1314).
	const Json notes = run(f.client, "project.get").at("midiParts").at(0).at("notes");
	run(f.client, "note.set",
		{{"part", f.part}, {"notes", {{{"id", notes.at(0).at("id")}, {"releaseLength", ticksOf(500)}}}}});
	Json pressed = point("polyPressure", 5000, 1.0);
	pressed["pitch"] = 60;
	add({pressed, point("pressure", 3200, 0.5), point("pressure", 3600, 0.5)}, false);
	CHECK(f.points().at(64) == before.at(64));
	Points released = before.at(60);
	released.emplace_back("pressure", ticksOf(2200), 500);
	CHECK(f.points().at(60) == released);
	run(f.client, "history.undo");

	// A latched value ends at a reset of the buffer, after which the note's own points play on.
	add({point("brightness", 500, 1.0), Json{{"position", 2200}}}, true);
	CHECK(f.points().at(60) ==
		Points{{"brightness", 0, 1000}, {"brightness", ticksOf(1500), 250}, {"pan", ticksOf(700), 250}});
	CHECK(f.points().at(64) == before.at(64));
	run(f.client, "history.undo");
	// ... and at the take's end.
	add(Json::array({point("brightness", 500, 1.0)}), true, 2200);
	CHECK(f.points().at(60) ==
		Points{{"brightness", 0, 1000}, {"brightness", ticksOf(1500), 250}, {"pan", ticksOf(700), 250}});
	run(f.client, "history.undo");

	// Poly pressure isn't latched: it stays in the note it was played on, up to its last value, and a later note of its
	// key keeps its points.
	run(f.client, "note.set",
		{{"part", f.part},
			{"notes",
				{{{"id", notes.at(0).at("id")},
					 {"expressions", {point("polyPressure", 0, 0.25), point("polyPressure", ticksOf(1500), 0.25)}}},
					{{"id", notes.at(1).at("id")}, {"pitch", 60},
						{"expressions", {point("polyPressure", 0, 0.25)}}}}}});
	pressed["position"] = 1500;
	add(Json::array({pressed}), true);
	const Json keyed = run(f.client, "project.get").at("midiParts").at(0).at("notes");
	CHECK(pointsOf(keyed.at(0)) ==
		Points{{"polyPressure", 0, 250}, {"polyPressure", ticksOf(500), 1000}, {"polyPressure", ticksOf(1500), 250}});
	CHECK(pointsOf(keyed.at(1)) == Points{{"polyPressure", 0, 250}});
	run(f.client, "history.undo");
	run(f.client, "history.undo");

	// Muted and locked parts keep their notes, and a recording that finds none leaves the project as it was.
	for (const char* flag : {"mute", "lock"})
	{
		run(f.client, "event.set", {{"events", {f.part}}, {flag, true}});
		const Json revision = run(f.client, "project.revision");
		add(Json::array({point("brightness", 500, 1.0)}), true);
		CHECK(run(f.client, "project.revision") == revision);
		run(f.client, "history.undo");
	}
	CHECK(f.points() == before);
}

TEST_CASE("overdubbed expression plays where it was heard on a track with a delay", "[integration]")
{
	// The last one holds the first note at the project's start (#2930).
	const double ms = GENERATE(20.0, -20.0, -50.0);
	const bool latch = GENERATE(false, true);
	const bool slower = GENERATE(false, true);
	INFO("delay " << ms << ", latch buffer " << latch << ", tempo change " << slower);
	OverdubSetup f(latch);
	const Json notes = run(f.client, "project.get").at("midiParts").at(0).at("notes");
	run(f.client, "note.set",
		{{"part", f.part},
			{"notes",
				{{{"id", notes.at(0).at("id")}, {"expressions", Json::array()}},
					{{"id", notes.at(1).at("id")}, {"releaseLength", ticksOf(500)}}}}});
	if (slower) // from the middle of the first note on
	{
		run(f.client, "project.set", {{"tempoTrackActive", true}});
		run(f.client, "tempo.add", {{"position", ticksOf(2000)}, {"bpm", 60.0}, {"ramp", false}});
	}
	run(f.client, "channel.set", {{"channel", f.channel}, {"delay", ms}});
	run(f.client, "audio.render", {{"frames", 64}});
	const auto heardAt = [&](int64_t samples)
	{ return (slower && samples > 2000 ? (2 * samples) - 2000 : samples) + static_cast<int64_t>(ms * 48.0); };

	Json messages = Json::array();
	std::vector<std::vector<int64_t>> released; // played on the second note's release phase, only once recorded
	int64_t value = 3;
	const auto send = [&](int64_t position)
	{
		messages.push_back(message(position, {0xB0, 1, static_cast<int>(value)}));
		if (position >= heardAt(6000) && position < heardAt(6500))
			released.push_back({position, 3, value});
		value += 4; // never 64, the initial value of notes without a point at their start
	};
	// At the starts of blocks: a note takes the latest value of its block, also one that comes after it.
	for (int64_t position = 128; position < heardAt(6000); position += 448)
		send(position);
	send(heardAt(6000) + 200);
	send(heardAt(6500) + 200);
	f.record(messages, 12800);
	REQUIRE(waitFor(f.client, "recording.added").is_object());
	const auto controls = [&f]
	{
		std::vector<std::vector<int64_t>> played = f.controls();
		played.erase(
			std::remove_if(played.begin(), played.end(), [](const auto& each) { return each[2] == 64; }), played.end());
		std::sort(played.begin(), played.end());
		return played;
	};
	std::vector<std::vector<int64_t>> heard = controls();
	CHECK(heard.size() > 6);
	heard.insert(heard.end(), released.begin(), released.end());
	std::sort(heard.begin(), heard.end());

	// Played back, the notes' own points alone.
	run(f.client, "noteExpression.set", {{"track", f.track}, {"overdub", false}, {"latchBuffer", false}});
	run(f.client, "transport.locate", {{"position", 0}});
	run(f.client, "audio.render", {{"frames", 64}});
	run(f.client, "midi.capture", {{"start", true}});
	f.start = run(f.client, "audio.get").at("position").get<int64_t>();
	run(f.client, "transport.play");
	run(f.client, "audio.render", {{"frames", 12800}});
	run(f.client, "transport.stop");
	run(f.client, "audio.render", {{"frames", 64}});
	CHECK(controls() == heard);
}

TEST_CASE("a take's end and a latch buffer's reset end the overdubbed values where a delayed track plays them",
	"[integration]")
{
	OverdubSetup f(true);
	run(f.client, "channel.set", {{"channel", f.channel}, {"delay", 20.0}}); // 960 samples
	// The first note sounds from 1960 on, with points of its own at 1960, 2960 and 3460.
	const bool resets = GENERATE(false, true);
	Json points = Json::array({point("brightness", 500, 1.0)});
	if (resets)
		points.push_back({{"position", 3000}});
	run(f.client, "recording.add",
		{{"tracks",
			{{{"track", f.track}, {"takes", {{{"position", 0}, {"length", resets ? 8000 : 3000}}}}, {"overdub", points},
				{"latched", true}}}}});
	CHECK(f.points().at(60) ==
		Points{{"brightness", 0, 1000}, {"brightness", ticksOf(1500), 250}, {"pan", ticksOf(700), 250}});
	CHECK(f.points().at(64).empty());
}

TEST_CASE("a track keeps its settings for recording note expression, which undo takes back", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "noteExpression.set",
		{{"track", setup.track}, {"recordMidi", true}, {"overdub", true}, {"latchBuffer", true}});
	const Json expected = expressionSetup({{"recordMidi", true}, {"overdub", true}, {"latchBuffer", true}});
	CHECK(setupOf(client, setup.channel) == expected);
	run(client, "noteExpression.set", {{"track", setup.track}, {"overdub", false}});
	CHECK(setupOf(client, setup.channel).at("latchBuffer") == true);
	run(client, "history.undo");
	const Project loaded = projectFromJson(run(client, "project.get"));
	CHECK(toJson(loaded.channels.at(setup.channel)).at("noteExpression") == expected);
	run(client, "history.undo");
	CHECK(setupOf(client, setup.channel) == expressionSetup(Json::object()));
}
