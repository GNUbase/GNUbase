// SPDX-License-Identifier: GPL-3.0-or-later
// Per-note expression in DAWproject's own note content (#1516, docs/features/note-expression.md): what GNUbase writes
// into project.xml, and what it reads from there when GNUbase's entry is missing or another application changed the
// file.
#include "engine/dawproject/dawproject.h"
#include "engine/dawproject/noteexpressions.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <pugixml.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using gnubase::plugin::NoteExpression;
using gnubase::test::readZip;
using gnubase::test::TempDir;
using gnubase::test::writeZip;
using gnubase::time::g_ticksPerQuarter;
using gnubase::time::Ticks;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	Json expressionsOf(const Json& project, int pitch)
	{
		const Json& notes = project.at("midiParts").at(0).at("notes");
		const auto found =
			std::find_if(notes.begin(), notes.end(), [pitch](const Json& note) { return note.at("pitch") == pitch; });
		REQUIRE(found != notes.end());
		return found->value("expressions", Json::array());
	}

	Json point(const char* type, Ticks position, double value)
	{
		return {{"type", type}, {"position", position}, {"value", value}};
	}

	// Saves a project whose MIDI part has a note of each pitch from 60 on with these expressions, each a beat long, on
	// channel 2 and with this release phase. Returns the project.
	Json saveNotes(Client& client, const std::string& file, const std::vector<Json>& expressions, Ticks release = 0,
		const char* timeBase = "musical")
	{
		const Json track =
			run(client, "track.add", {{"type", "instrument"}, {"name", "Keys"}, {"timeBase", timeBase}}).at("track");
		const Json part = run(client, "midiPart.add",
			{{"track", track.at("id")}, {"position", 4 * g_ticksPerQuarter}, {"length", 16 * g_ticksPerQuarter}})
							  .at("part");
		int pitch = 60;
		for (const Json& points : expressions)
		{
			run(client, "note.add",
				{{"part", part.at("id")},
					{"notes",
						{{{"position", (pitch - 60) * g_ticksPerQuarter}, {"length", g_ticksPerQuarter},
							{"pitch", pitch}, {"velocity", 0.5}, {"channel", 2}, {"expressions", points},
							{"releaseLength", release}}}}});
			++pitch;
		}
		run(client, "project.save", {{"path", file}});
		return run(client, "project.get");
	}

	// The Note elements of a saved file's project.xml, by key.
	std::map<int, pugi::xml_node> noteElements(const std::string& file, pugi::xml_document& document)
	{
		const std::string xml = readZip(file).at("project.xml");
		REQUIRE(document.load_buffer(xml.data(), xml.size()));
		std::map<int, pugi::xml_node> elements;
		for (const pugi::xpath_node& node : document.select_nodes("//Note"))
			elements[node.node().attribute("key").as_int()] = node.node();
		return elements;
	}

	// The part of another application's file with these Note elements in a clip at beat 4. The tempo is 120 BPM up to
	// beat 6 and 60 BPM from there on.
	MidiPart readPart(const std::string& notes, const std::string& clip = R"(playStart="0")",
		std::vector<std::string>* warnings = nullptr)
	{
		std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<Project version="1.0">
  <Application name="Test" version="1"/>
  <Transport><Tempo unit="bpm" value="120" id="tempo"/></Transport>
  <Structure>
    <Track id="keys" name="Keys" contentType="notes"><Channel id="channel" role="regular" audioChannels="2"/></Track>
  </Structure>
  <Arrangement id="arrangement">
    <Lanes timeUnit="beats" id="lanes">
      <Lanes track="keys" id="keysLanes">
        <Clips id="clips">
          <Clip time="4" duration="16" CLIP>
            <Notes id="notes">CONTENT</Notes>
          </Clip>
        </Clips>
      </Lanes>
    </Lanes>
    <TempoAutomation id="tempoAutomation" unit="bpm">
      <Target parameter="tempo"/>
      <RealPoint time="0" value="120" interpolation="hold"/>
      <RealPoint time="6" value="60" interpolation="hold"/>
    </TempoAutomation>
  </Arrangement>
</Project>
)";
		const auto fill = [&xml](const std::string& name, const std::string& text)
		{ xml.replace(xml.find(name), name.size(), text); };
		fill("CLIP", clip);
		fill("CONTENT", notes);
		const TempDir dir;
		const std::string file = (dir.path() / "other.dawproject").u8string();
		writeZip(file, {{"project.xml", xml}});
		const Project project = loadDawProject(file, (dir.path() / "media").u8string(), true, warnings);
		REQUIRE(project.midiParts.size() == 1);
		return project.midiParts.begin()->second;
	}

	std::string noteElement(const std::string& timing, const std::string& content)
	{
		return "<Note " + timing + R"( channel="2" key="60" vel="0.5">)" + content + "</Note>";
	}

	// The one note of such a file, with content inside its element.
	Note readNote(const std::string& content, const std::string& clip = R"(playStart="0")",
		const std::string& timing = R"(time="1" duration="4")")
	{
		const MidiPart part = readPart(noteElement(timing, content), clip);
		REQUIRE(part.notes.size() == 1);
		return part.notes.begin()->second;
	}

	// A Points timeline with RealPoints, its target and each point given by their attributes.
	std::string lane(const std::string& target, const std::string& unit, const std::vector<std::string>& points)
	{
		std::string xml = "<Points";
		if (!unit.empty())
			xml += " unit=\"" + unit + "\"";
		xml += "><Target " + target + "/>";
		for (const std::string& attributes : points)
			xml += "<RealPoint " + attributes + "/>";
		return xml + "</Points>";
	}

	std::string at(const std::string& time, const std::string& value, const std::string& interpolation = "")
	{
		std::string attributes = "time=\"" + time + "\" value=\"" + value + "\"";
		if (!interpolation.empty())
			attributes += " interpolation=\"" + interpolation + "\"";
		return attributes;
	}

	const char* const g_transpose = R"(expression="transpose")";

	// What one point of an expression at the note's start is read as: its value, or nothing.
	std::vector<double> valuesOf(const std::string& expression, const std::string& unit, const std::string& value)
	{
		std::vector<double> values;
		for (const ExpressionPoint& read :
			readNote(lane("expression=\"" + expression + "\"", unit, {at("0", value)})).expressions)
			values.push_back(read.value);
		return values;
	}

	std::vector<ExpressionPoint> transposed(const std::vector<std::string>& points)
	{
		return readNote(lane(g_transpose, "semitones", points)).expressions;
	}

	ExpressionPoint tuning(Ticks position, double value)
	{
		return {NoteExpression::Tuning, position, value};
	}

	// The lanes in a Note element: target, unit and the first point's time and value.
	std::vector<std::string> lanesOf(const pugi::xml_node& note)
	{
		CHECK(std::string(note.first_child().name()) == "Lanes");
		CHECK(note.first_child().next_sibling().empty()); // the schema allows one timeline
		std::vector<std::string> lanes;
		for (const pugi::xml_node points : note.first_child().children())
		{
			const pugi::xml_node target = points.child("Target");
			std::string text = target.attribute("expression").as_string();
			for (const char* name : {"channel", "key", "controller"})
				if (!target.attribute(name).empty())
					text += std::string(" ") + name + "=" + target.attribute(name).as_string();
			const pugi::xml_node first = points.child("RealPoint");
			text += std::string(" ") + points.attribute("unit").as_string();
			text += std::string(" ") + first.attribute("time").as_string();
			text += std::string(" ") + first.attribute("value").as_string();
			lanes.push_back(text);
		}
		return lanes;
	}

	bool near(const std::vector<double>& a, const std::vector<double>& b)
	{
		return a.size() == b.size() &&
			std::equal(a.begin(), a.end(), b.begin(), [](double x, double y) { return std::abs(x - y) < 1e-6; });
	}
}

TEST_CASE("project.xml has the notes' expression as DAWproject's own types and units", "[integration]")
{
	const TempDir dir;
	const std::string file = (dir.path() / "song.dawproject").u8string();
	Engine engine;
	Client client(engine);
	constexpr Ticks half = g_ticksPerQuarter / 2;
	constexpr Ticks release = g_ticksPerQuarter / 4;
	const std::vector<Json> expressions{
		Json::array({point("tuning", 0, -1.25), point("tuning", half, 2.0)}),
		Json::array({point("volume", 0, 2.5), point("pan", 0, 0.25), point("vibrato", 0, 0.5),
			point("expression", 0, 0.5), point("brightness", half, 0.75), point("pressure", half, 0.125)}),
		Json::array({point("pitchBend", 0, 0.75), point("aftertouch", 0, 0.5), point("polyPressure", 0, 0.25),
			point("cc0", 0, 0.125), point("cc127", 0, 1.0)}),
		Json::array({point("vibrato", 0, 0.5)}),
		Json::array(),
		// The last points of the note, of its release phase, and one after it.
		Json::array({point("pressure", g_ticksPerQuarter - 1, 0.5), point("pressure", g_ticksPerQuarter, 0.25),
			point("pressure", g_ticksPerQuarter + release - 1, 0.125),
			point("pressure", g_ticksPerQuarter + release, 0.0)}),
	};
	saveNotes(client, file, expressions, release);
	pugi::xml_document document;
	const std::map<int, pugi::xml_node> notes = noteElements(file, document);
	REQUIRE(notes.size() == 6);

	// One expression is the note's timeline. Its times are beats from the note's start, and its values hold.
	const pugi::xml_node lane = notes.at(60).first_child();
	CHECK(std::string(lane.name()) == "Points");
	CHECK(lane.next_sibling().empty());
	CHECK(std::string(lane.attribute("unit").as_string()) == "semitones");
	CHECK(lane.attribute("timeUnit").empty()); // the clip's
	const pugi::xml_node clip = lane.parent().parent().parent();
	CHECK(std::string(clip.attribute("contentTimeUnit").as_string()) == "beats");
	const pugi::xml_node target = lane.first_child(); // the schema has it before the points
	CHECK(std::string(target.name()) == "Target");
	CHECK(std::string(target.attribute("expression").as_string()) == "transpose");
	CHECK(target.attribute("channel").empty());
	const pugi::xml_node first = target.next_sibling();
	CHECK(std::string(first.name()) == "RealPoint");
	CHECK(first.attribute("time").as_double(-1.0) == 0.0);
	CHECK(first.attribute("value").as_double() == -1.25);
	CHECK(std::string(first.attribute("interpolation").as_string()) == "hold");
	const pugi::xml_node second = first.next_sibling();
	CHECK(second.attribute("time").as_double() == 0.5);
	CHECK(second.attribute("value").as_double() == 2.0);
	CHECK(second.next_sibling().empty());

	// Several are lanes, without those that DAWproject has no type for.
	CHECK(lanesOf(notes.at(61)) ==
		std::vector<std::string>{"gain linear 0 2.5", "pan normalized 0 0.25", "timbre normalized 0.5 0.75",
			"pressure normalized 0.5 0.125"});
	CHECK(lanesOf(notes.at(62)) ==
		std::vector<std::string>{"pitchBend channel=2 normalized 0 0.75", "channelPressure channel=2 normalized 0 0.5",
			"polyPressure channel=2 key=62 normalized 0 0.25",
			"channelController channel=2 controller=0 normalized 0 0.125",
			"channelController channel=2 controller=127 normalized 0 1"});
	CHECK(notes.at(63).first_child().empty());
	CHECK(notes.at(64).first_child().empty());

	// The release phase's points are there, those that never play aren't.
	std::vector<double> values;
	for (const pugi::xml_node element : notes.at(65).child("Points").children("RealPoint"))
		values.push_back(element.attribute("value").as_double());
	CHECK(values == std::vector<double>{0.5, 0.25, 0.125});

	// Ids are there once in the document.
	std::set<std::string> ids;
	for (const pugi::xpath_node& node : document.select_nodes("//*[@id]"))
		CHECK(ids.insert(node.node().attribute("id").as_string()).second);
}

TEST_CASE("note expression comes back from GNUbase's entry, or from project.xml if that was changed", "[integration]")
{
	const TempDir dir;
	const std::string file = (dir.path() / "song.dawproject").u8string();
	Engine engine;
	Client client(engine);
	constexpr Ticks third = g_ticksPerQuarter / 3;
	// In the order they are read in from project.xml: by position, then as g_pointExpressionNames has them.
	const Json exact = Json::array({point("volume", 0, 1.0 / 3.0), point("pan", 0, 0.1), point("tuning", 0, -0.37),
		point("pitchBend", 0, 0.7), point("cc74", 0, 0.9), point("brightness", 1, 0.3), point("pressure", third, 0.6),
		point("aftertouch", third, 0.2), point("polyPressure", third, 0.4), point("tuning", third + 1, 119.9)});
	const std::vector<Json> expressions{exact, Json::array({point("vibrato", 0, 0.5), point("tuning", 0, 1.0)}),
		Json::array({point("tuning", 0, 1.0), point("tuning", 2 * g_ticksPerQuarter, 5.0)})};
	const Json before = saveNotes(client, file, expressions);

	// GNUbase's own file loads as it was, with what project.xml doesn't have.
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get") == before);

	// Without GNUbase's entry, what DAWproject has comes back bit for bit.
	std::map<std::string, std::string> entries = readZip(file);
	const std::string other = (dir.path() / "other.dawproject").u8string();
	std::map<std::string, std::string> foreign = entries;
	REQUIRE(foreign.erase("gnubase.json") == 1);
	writeZip(other, foreign);
	run(client, "project.load", {{"path", other}});
	Json after = run(client, "project.get");
	const Json bend = Json::array({point("tuning", 0, 1.0)});
	CHECK(expressionsOf(after, 60) == exact);
	CHECK(expressionsOf(after, 61) == bend);
	CHECK(expressionsOf(after, 62) == bend);

	// Another application changes one note's bend and deletes another's: nothing of GNUbase's entry comes back.
	pugi::xml_document document;
	const std::map<int, pugi::xml_node> notes = noteElements(file, document);
	notes.at(61).child("Points").child("RealPoint").attribute("value") = 7.0;
	pugi::xml_node deleted = notes.at(62);
	REQUIRE(deleted.remove_child("Points"));
	std::ostringstream xml;
	document.save(xml);
	entries.at("project.xml") = xml.str();
	writeZip(file, entries);
	const Json loaded = run(client, "project.load", {{"path", file}});
	CHECK(loaded.at("warnings").size() == 1);
	after = run(client, "project.get");
	CHECK(expressionsOf(after, 60) == exact);
	const Json bent = Json::array({point("tuning", 0, 7.0)});
	CHECK(expressionsOf(after, 61) == bent);
	CHECK(expressionsOf(after, 62).empty());
}

TEST_CASE("note expression on a linear track comes back from project.xml", "[integration]")
{
	const TempDir dir;
	const std::string file = (dir.path() / "song.dawproject").u8string();
	Engine engine;
	Client client(engine);
	const Json points = Json::array({point("tuning", 0, 1.0), point("tuning", g_ticksPerQuarter / 2, 2.0)});
	saveNotes(client, file, {points}, 0, "linear");
	std::map<std::string, std::string> entries = readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	CHECK(expressionsOf(run(client, "project.get"), 60) == points);
}

TEST_CASE("another application's note expression is read in its unit", "[integration]")
{
	using Values = std::vector<double>;
	CHECK(valuesOf("transpose", "semitones", "-3.5") == Values{-3.5});
	CHECK(valuesOf("transpose", "linear", "2") == Values{2.0});
	CHECK(valuesOf("transpose", "", "2") == Values{2.0});
	CHECK(valuesOf("transpose", "normalized", "0.5").empty()); // the range it is normalized to isn't known
	CHECK(valuesOf("gain", "linear", "2") == Values{2.0});
	CHECK(valuesOf("gain", "normalized", "0.5") == Values{0.5});
	CHECK(valuesOf("gain", "percent", "50") == Values{0.5});
	CHECK(near(valuesOf("gain", "decibel", "-20"), {0.1}));
	CHECK(valuesOf("gain", "decibel", "-inf") == Values{0.0});
	CHECK(valuesOf("gain", "hertz", "1").empty());
	CHECK(valuesOf("pan", "normalized", "0.25") == Values{0.25});
	CHECK(valuesOf("pan", "linear", "-0.5") == Values{0.25});
	CHECK(valuesOf("pan", "", "0.25") == Values{0.25});
	CHECK(valuesOf("timbre", "normalized", "0.75") == Values{0.75});
	CHECK(valuesOf("pressure", "percent", "75") == Values{0.75});
	CHECK(valuesOf("pitchBend", "normalized", "0.5") == Values{0.5});
	CHECK(valuesOf("pitchBend", "semitones", "2").empty());

	// Out of range, not finite, and types GNUbase doesn't have.
	CHECK(valuesOf("transpose", "semitones", "500") == Values{120.0});
	CHECK(valuesOf("gain", "linear", "-1") == Values{0.0});
	CHECK(valuesOf("gain", "decibel", "60") == Values{4.0});
	CHECK(valuesOf("gain", "decibel", "1e300").empty());
	CHECK(valuesOf("pressure", "normalized", "1.5") == Values{1.0});
	CHECK(valuesOf("pressure", "normalized", "nan").empty());
	CHECK(valuesOf("transpose", "semitones", "inf").empty());
	CHECK(valuesOf("transpose", "semitones", "-inf").empty());
	CHECK(valuesOf("formant", "normalized", "0.5").empty());
	CHECK(valuesOf("programChange", "normalized", "0.5").empty());
	CHECK(valuesOf("nonsense", "normalized", "0.5").empty());

	// A MIDI message is the note's only on its channel (2) and key (60), and a controller needs its number.
	const auto typesOf = [](const std::string& target)
	{
		std::vector<uint32_t> types;
		for (const ExpressionPoint& read : readNote(lane(target, "normalized", {at("0", "0.5")})).expressions)
			types.push_back(expressionId(read.type));
		return types;
	};
	using Types = std::vector<uint32_t>;
	const uint32_t controllers = expressionId(NoteExpression::MidiControlFirst);
	CHECK(typesOf(R"(expression="channelController" channel="2" controller="74")") == Types{controllers + 74});
	CHECK(typesOf(R"(expression="channelController" controller="127")") == Types{controllers + 127});
	CHECK(typesOf(R"(expression="channelController" channel="3" controller="74")").empty());
	CHECK(typesOf(R"(expression="channelController" controller="128")").empty());
	CHECK(typesOf(R"(expression="channelController")").empty());
	CHECK(typesOf(R"(expression="polyPressure" channel="2" key="60")") ==
		Types{expressionId(NoteExpression::MidiPolyPressure)});
	CHECK(typesOf(R"(expression="polyPressure" key="61")").empty());
	CHECK(typesOf(R"(parameter="tempo")").empty());
	// A common expression is the note's whatever its target says besides.
	CHECK(typesOf(R"(expression="pressure" channel="5" key="61")") == Types{expressionId(NoteExpression::Pressure)});
}

TEST_CASE("the points of another application's notes count from the note's start, in beats or seconds", "[integration]")
{
	const auto beatsOf = [](const Note& note)
	{
		std::vector<double> beats;
		beats.reserve(note.expressions.size());
		for (const ExpressionPoint& read : note.expressions)
			beats.push_back(static_cast<double>(read.position) / static_cast<double>(g_ticksPerQuarter));
		return beats;
	};
	const std::string points = lane(g_transpose, "semitones", {at("0", "0"), at("0.5", "1"), at("1.5", "2")});

	// The note starts at beat 5. The tempo halves at beat 6, half a second later. The time unit is the one of the
	// nearest timeline around the points that has one.
	Note note = readNote(points);
	CHECK(note.position == g_ticksPerQuarter);
	CHECK(note.length == 4 * g_ticksPerQuarter);
	CHECK(beatsOf(note) == std::vector<double>{0.0, 0.5, 1.5});
	CHECK(
		near(beatsOf(readNote(R"(<Lanes timeUnit="seconds"><Lanes>)" + points + "</Lanes></Lanes>")), {0.0, 1.0, 2.0}));

	// A clip that starts inside its content moves the note, not the points in it.
	note = readNote(points, R"(playStart="0.5")");
	CHECK(note.position == g_ticksPerQuarter / 2);
	CHECK(beatsOf(note) == std::vector<double>{0.0, 0.5, 1.5});

	// A clip whose content is in seconds: the note starts half a second after beat 4 and lasts 1.5 seconds.
	const std::string clip = R"(playStart="0" contentTimeUnit="seconds")";
	const std::string timing = R"(time="0.5" duration="1.5")";
	note = readNote(points, clip, timing);
	CHECK(std::abs(note.position - g_ticksPerQuarter) <= 1);
	CHECK(std::abs(note.length - (2 * g_ticksPerQuarter)) <= 1);
	CHECK(near(beatsOf(note), {0.0, 1.0, 2.0}));
	CHECK(near(beatsOf(readNote(R"(<Lanes timeUnit="beats">)" + points + "</Lanes>", clip, timing)), {0.0, 0.5, 1.5}));
}

TEST_CASE("another application's ramps in a note become steps", "[integration]")
{
	using Points = std::vector<ExpressionPoint>;
	constexpr Ticks step = g_ticksPerQuarter / 64;

	// A segment is linear if its first point says so; without a word it holds.
	Points read = transposed({at("0", "0", "linear"), at("1", "64", "hold"), at("2", "8"), at("3", "4", "linear")});
	REQUIRE(read.size() == 64 + 3);
	for (int i = 0; i <= 64; ++i)
	{
		CHECK(read[static_cast<size_t>(i)].position == i * step);
		CHECK(std::abs(read[static_cast<size_t>(i)].value - i) < 1e-9);
	}
	CHECK(read[65] == tuning(2 * g_ticksPerQuarter, 8.0));
	CHECK(read[66] == tuning(3 * g_ticksPerQuarter, 4.0));

	// A flat one needs no steps, and one that goes on past the note's end (beat 4) has none after it.
	CHECK(transposed({at("0", "3", "linear"), at("1", "3", "linear")}).size() == 2);
	read = transposed({at("3", "0", "linear"), at("5", "64")});
	REQUIRE(read.size() == 64 + 1);
	CHECK(read[63].position == (4 * g_ticksPerQuarter) - step);
	CHECK(std::abs(read[63].value - 31.5) < 1e-9);
	CHECK(read[64] == tuning(5 * g_ticksPerQuarter, 64.0));

	// Before the note's start: what holds there, or what the ramp has reached.
	CHECK(transposed({at("-2", "1"), at("-1", "2"), at("1", "3")}) ==
		Points{tuning(0, 2.0), tuning(g_ticksPerQuarter, 3.0)});
	CHECK(transposed({at("-1", "2")}) == Points{tuning(0, 2.0)});
	read = transposed({at("-1", "0", "linear"), at("1", "2")});
	REQUIRE(read.size() == 64 + 1);
	CHECK(read[0].position == 0);
	CHECK(std::abs(read[0].value - 1.0) < 1e-9);
}

TEST_CASE("a ramp is linear in its timeline's unit, and only its steps are clamped", "[integration]")
{
	// The values of a ramp of gain over a beat, at its start, a quarter, half and its end.
	const auto ramp = [](const std::string& unit, const std::string& from, const std::string& to)
	{
		const std::vector<ExpressionPoint> read =
			readNote(lane(R"(expression="gain")", unit, {at("0", from, "linear"), at("1", to)})).expressions;
		REQUIRE(read.size() == 64 + 1);
		return std::vector<double>{read[0].value, read[16].value, read[32].value, read[64].value};
	};
	CHECK(near(ramp("decibel", "-60", "0"), {0.001, std::pow(10.0, -45.0 / 20.0), std::pow(10.0, -30.0 / 20.0), 1.0}));
	CHECK(near(ramp("linear", "0", "8"), {0.0, 2.0, 4.0, 4.0}));
	CHECK(near(ramp("linear", "-1", "1"), {0.0, 0.0, 0.0, 1.0}));
	// Silence has no finite value in decibels: from and to it the ramp is linear in gain.
	CHECK(near(ramp("decibel", "-inf", "0"), {0.0, 0.25, 0.5, 1.0}));
	CHECK(near(ramp("decibel", "0", "-inf"), {1.0, 0.75, 0.5, 0.0}));
	// Beyond the range all the way, it needs no steps.
	CHECK(transposed({at("0", "200", "linear"), at("1", "300")}) ==
		std::vector<ExpressionPoint>{tuning(0, 120.0), tuning(g_ticksPerQuarter, 120.0)});
}

TEST_CASE("odd points in another application's notes are sorted, left out or cut", "[integration]")
{
	using Points = std::vector<ExpressionPoint>;
	// Unsorted, and several at one time (the last one counts).
	CHECK(transposed({at("2", "2"), at("0", "0"), at("1", "5"), at("1", "1")}) ==
		Points{tuning(0, 0.0), tuning(g_ticksPerQuarter, 1.0), tuning(2 * g_ticksPerQuarter, 2.0)});

	// Of several timelines of one expression the last one in the document that has points counts, at any depth.
	const auto one = [](const char* value) { return lane(g_transpose, "semitones", {at("0", value)}); };
	const std::string ramp = lane(g_transpose, "linear", {at("0", "0", "linear"), at("4", "8")});
	CHECK(readNote("<Lanes>" + ramp + one("1") + "</Lanes>").expressions == Points{tuning(0, 1.0)});
	CHECK(readNote("<Lanes><Lanes>" + one("1") + "</Lanes>" + one("2") + "</Lanes>").expressions ==
		Points{tuning(0, 2.0)});
	CHECK(readNote("<Lanes>" + one("1") + "<Lanes><Lanes>" + one("2") + "</Lanes>" + one("3") + "</Lanes>" +
			  one("nan") + "</Lanes>")
			  .expressions == Points{tuning(0, 3.0)});

	// Times that aren't finite, and points without a time or value; a time far away is cut.
	CHECK(transposed({at("nan", "1"), at("inf", "1"), at("-inf", "1"), "time=\"1\"", "value=\"1\""}).empty());
	const Points far = transposed({at("0", "0", "linear"), at("1e300", "100")});
	REQUIRE(far.size() >= 2);
	CHECK(far.back().position > 16 * g_ticksPerQuarter);
	CHECK(far.back().value == 100.0);

	// Timelines without points, and other content.
	CHECK(readNote("").expressions.empty());
	CHECK(readNote("<Lanes/>").expressions.empty());
	CHECK(readNote("<Points/>").expressions.empty());
	CHECK(readNote(R"(<Notes><Note time="0" duration="1" key="61" channel="0"/></Notes>)").expressions.empty());
}

TEST_CASE("the ramps of a file add no more points than their limit", "[unit]")
{
	const std::string xml =
		"<Note>" + lane(g_transpose, "semitones", {at("0", "0", "linear"), at("1000", "64")}) + "</Note>";
	pugi::xml_document document;
	REQUIRE(document.load_string(xml.c_str()));
	const pugi::xml_node element = document.first_child();
	const gnubase::time::TempoMap tempo(120.0);
	Note note;
	note.length = 1000 * g_ticksPerQuarter;
	// A long ramp gets longer steps.
	size_t added = 0;
	CHECK(readNoteExpressions(element, note, tempo, 0.0, false, added).size() == 1024 + 1);
	CHECK(added == 1023);
	added = g_maxRampPoints - 10;
	CHECK(readNoteExpressions(element, note, tempo, 0.0, false, added).size() == 2 + 10);
	CHECK(added > g_maxRampPoints); // steps were left out
	CHECK(readNoteExpressions(element, note, tempo, 0.0, false, added).size() == 2);
}

TEST_CASE("a file with more ramp steps than are read loads with a warning", "[integration]")
{
	// A hidden note before the clip's playStart takes no steps from the one that plays.
	std::vector<std::string> points;
	for (int i = 0; i <= 1100; ++i)
		points.push_back(at(std::to_string(16 * i), i % 2 == 0 ? "0" : "64", "linear"));
	const std::string plays =
		noteElement(R"(time="1" duration="4")", lane(g_transpose, "", {at("0", "0", "linear"), at("1", "64")}));
	std::vector<std::string> warnings;
	MidiPart part = readPart(noteElement(R"(time="0" duration="20000")", lane(g_transpose, "", points)) + plays,
		R"(playStart="1")", &warnings);
	REQUIRE(warnings.size() == 1);
	CHECK(warnings[0].find(std::to_string(g_maxRampPoints)) != std::string::npos);
	REQUIRE(part.hiddenNotes.size() == 1);
	CHECK(part.hiddenNotes.begin()->second.expressions.size() == g_maxRampPoints + points.size());
	REQUIRE(part.notes.size() == 1);
	CHECK(part.notes.begin()->second.expressions.size() == 64 + 1);

	warnings.clear();
	part = readPart(plays, R"(playStart="0")", &warnings);
	CHECK(warnings.empty());
}

TEST_CASE("another application's notes without a finite time are left out", "[integration]")
{
	const std::string clip = R"(playStart="0" contentTimeUnit=)";
	for (const char* unit : {R"("beats")", R"("seconds")"})
		for (const char* time : {"nan", "inf", "-inf"})
		{
			INFO(unit << " " << time);
			const MidiPart part = readPart(noteElement("time=\"" + std::string(time) + R"(" duration="1")", "") +
					noteElement(R"(time="1" duration="1")", ""),
				clip + unit);
			CHECK(part.notes.size() == 1);
			CHECK(part.hiddenNotes.empty());
		}
	// A finite one far away is cut.
	CHECK(readPart(noteElement(R"(time="1e300" duration="1")", ""), clip + R"("seconds")").notes.size() == 1);
}
