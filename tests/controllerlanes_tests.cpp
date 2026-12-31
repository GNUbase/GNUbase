// SPDX-License-Identifier: GPL-3.0-or-later
// The controller lanes in the engine (#128, docs/features/controller-lanes.md): play probability and velocity variance
// of notes, how they play and note.apply, controller.line's shapes on note and controller lanes, and the lanes,
// controller selection and Auto Select Controllers of the editor views. tests/controllerlanes_ui_tests.cpp drives the
// lanes in the app.
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/midivalues.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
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
	constexpr int64_t g_sixteenth = g_quarter / 4;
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

		// Adds notes a sixteenth long at the positions, pitch 60 + their index, velocity 0.5; returns their ids.
		std::vector<uint64_t> notes(const std::vector<int64_t>& positions, const Json& extra = Json::object())
		{
			Json items = Json::array();
			for (size_t i = 0; i < positions.size(); ++i)
			{
				Json item = {{"position", positions[i]}, {"length", g_sixteenth}, {"pitch", 60 + static_cast<int>(i)},
					{"velocity", 0.5}};
				item.update(extra);
				items.push_back(item);
			}
			std::vector<uint64_t> ids;
			const Json added = call("note.add", {{"part", part}, {"notes", items}});
			for (const Json& note : added.at("notes"))
				ids.push_back(note.at("id").get<uint64_t>());
			return ids;
		}

		Json midiPart()
		{
			const Json project = call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
					return each;
			return nullptr;
		}

		Json note(uint64_t id)
		{
			const Json found = midiPart();
			for (const Json& each : found.at("notes"))
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		// The part's controller events by position.
		std::vector<Json> controllers()
		{
			const Json found = midiPart().at("controllers");
			std::vector<Json> sorted(found.begin(), found.end());
			std::sort(sorted.begin(), sorted.end(),
				[](const Json& a, const Json& b) { return a.at("position") < b.at("position"); });
			return sorted;
		}

		std::vector<engine::RenderNote> rendered() { return engine.renderSnapshots().acquire().channels.at(0).notes; }

		// The snapshot's notes that play on a cycle pass, with the velocity that pass gives them.
		std::vector<engine::RenderNote> played(uint64_t pass = 0)
		{
			std::vector<engine::RenderNote> notes;
			for (const engine::RenderNote& note : rendered())
			{
				uint16_t velocity = 0;
				if (!note.playsOn(pass, velocity))
					continue;
				engine::RenderNote each = note;
				each.velocity = velocity;
				notes.push_back(each);
			}
			return notes;
		}

		std::vector<engine::RenderController> renderedControllers()
		{
			return engine.renderSnapshots().acquire().channels.at(0).controllers;
		}

		engine::Engine engine;
		engine::Client client{engine};
		uint64_t track = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("notes have a play probability and a velocity variance", "[unit]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.notes({0, g_quarter});
	// By default every note plays at its velocity: neither field is listed.
	CHECK_FALSE(f.note(ids[0]).contains("probability"));
	CHECK_FALSE(f.note(ids[0]).contains("velocityVariance"));
	f.call("note.set",
		{{"part", f.part}, {"notes", {{{"id", ids[0]}, {"probability", 0.25}, {"velocityVariance", -0.5}}}}});
	CHECK(f.note(ids[0]).at("probability").get<double>() == Approx(0.25));
	CHECK(f.note(ids[0]).at("velocityVariance").get<double>() == Approx(-0.5));
	const std::vector<uint64_t> added = f.notes({g_bar / 2}, {{"probability", 0.5}, {"velocityVariance", 1.0}});
	CHECK(f.note(added[0]).at("probability").get<double>() == Approx(0.5));
	CHECK(f.note(added[0]).at("velocityVariance").get<double>() == Approx(1.0));

	CHECK_THAT(f.fails("note.set", {{"part", f.part}, {"notes", {{{"id", ids[1]}, {"probability", 1.5}}}}}),
		ContainsSubstring("probability must be 0 to 1"));
	CHECK_THAT(f.fails("note.set", {{"part", f.part}, {"notes", {{{"id", ids[1]}, {"velocityVariance", -2}}}}}),
		ContainsSubstring("velocityVariance must be -1 to 1"));
	CHECK_THAT(
		f.fails("note.add",
			{{"part", f.part},
				{"notes", {{{"position", 0}, {"length", 1}, {"pitch", 1}, {"velocity", 1}, {"probability", -1}}}}}),
		ContainsSubstring("probability must be 0 to 1"));
	// Each is one undo step.
	f.call("history.undo");
	CHECK(f.note(added[0]).is_null());
	f.call("history.undo");
	CHECK_FALSE(f.note(ids[0]).contains("probability"));
}

TEST_CASE("play probability and velocity variance are saved with the project", "[integration]")
{
	const test::TempDir dir;
	Fixture f;
	const std::vector<uint64_t> ids = f.notes({0}, {{"probability", 0.3}, {"velocityVariance", 0.4}});
	const std::string file = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	const Json note = f.midiPart().at("notes").at(0);
	CHECK(note.at("probability").get<double>() == Approx(0.3));
	CHECK(note.at("velocityVariance").get<double>() == Approx(0.4));
	(void)ids;
}

TEST_CASE("a note's voice is saved with the project", "[integration]")
{
	const test::TempDir dir;
	Fixture f;
	const std::vector<uint64_t> ids = f.notes({0, g_sixteenth});
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", ids[0]}, {"voice", 2}}}}}); // the second has no voice
	const std::string file = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	CHECK(f.note(ids[0]).at("voice").get<int>() == 2);
	CHECK(f.note(ids[1]).value("voice", -1) == -1); // no voice: left out of the JSON, still none
}

TEST_CASE("play probability and velocity variance draw each pass deterministically", "[unit]")
{
	Fixture f;
	std::vector<int64_t> positions;
	positions.reserve(64);
	for (int i = 0; i < 64; ++i)
		positions.push_back(i * (g_bar / 64));
	const std::vector<uint64_t> never = f.notes({0}, {{"probability", 0.0}});
	const std::vector<uint64_t> always = f.notes({g_sixteenth}, {{"probability", 1.0}});
	REQUIRE(f.rendered().size() == 1); // the note of probability 0 never plays
	CHECK(f.rendered()[0].pitch == 60);

	// Of many notes of probability 0.5, about half play on each pass; the snapshot keeps them all, and the same
	// pass draws the same ones however often the snapshot is made.
	const std::vector<uint64_t> half = f.notes(positions, {{"probability", 0.5}});
	CHECK(f.rendered().size() == positions.size() + 1);
	const auto starts = [&f](uint64_t pass)
	{
		std::vector<int64_t> found;
		for (const engine::RenderNote& note : f.played(pass))
			found.push_back(note.start);
		return found;
	};
	const std::vector<int64_t> first = starts(0);
	CHECK(first.size() > 16);
	CHECK(first.size() < 48);
	f.call("track.set", {{"track", f.track}, {"name", "again"}}); // a new snapshot
	CHECK(starts(0) == first);
	const std::vector<int64_t> second = starts(1);
	CHECK(second.size() > 16);
	CHECK(second.size() < 48);
	CHECK(second != first);
	CHECK(starts(1) == second);

	// A positive variance raises velocities by up to that share, a negative one lowers them.
	Json raise = Json::array();
	for (const uint64_t id : half)
		raise.push_back({{"id", id}, {"probability", 1.0}, {"velocityVariance", 0.5}});
	f.call("note.set", {{"part", f.part}, {"notes", raise}});
	const auto base = static_cast<double>(std::lround(0.5 * 65535.0));
	bool varied = false;
	for (const engine::RenderNote& note : f.played(0))
	{
		CHECK(note.velocity >= base - 1.0);
		CHECK(note.velocity <= (base * 1.5) + 1.0);
		varied = varied || std::abs(note.velocity - base) > 2.0;
	}
	CHECK(varied);
	Json lower = Json::array();
	for (const uint64_t id : half)
		lower.push_back({{"id", id}, {"velocityVariance", -1.0}});
	f.call("note.set", {{"part", f.part}, {"notes", lower}});
	for (const engine::RenderNote& note : f.played(0))
		if (note.pitch != 60) // the note without variance
			CHECK(note.velocity <= base + 1.0);
	(void)never;
	(void)always;
}

TEST_CASE("muted notes don't play, and their mute is a note field like the others (#679)", "[integration]")
{
	// Reference manual p. 1139: muted notes are left out of playback.
	const test::TempDir dir;
	Fixture f;
	const std::vector<uint64_t> muted = f.notes({0}, {{"mute", true}});
	const std::vector<uint64_t> playing = f.notes({g_sixteenth});
	CHECK(f.note(muted[0]).at("mute") == true);
	CHECK_FALSE(f.note(playing[0]).contains("mute")); // the default is left out
	REQUIRE(f.rendered().size() == 1);
	CHECK(f.rendered()[0].pitch == 60);

	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", muted[0]}, {"mute", false}}}}});
	CHECK(f.rendered().size() == 2);
	f.call("history.undo");
	CHECK(f.rendered().size() == 1);
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", playing[0]}, {"mute", true}}}}});
	CHECK(f.rendered().empty());

	const std::string file = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	const Json loaded = f.midiPart();
	REQUIRE(loaded.at("notes").size() == 2);
	for (const Json& note : loaded.at("notes"))
		CHECK(note.at("mute") == true);
	CHECK(f.rendered().empty());
}

TEST_CASE("note.apply makes play probability and velocity variance permanent as they play", "[unit]")
{
	Fixture f;
	std::vector<int64_t> positions;
	positions.reserve(32);
	for (int i = 0; i < 32; ++i)
		positions.push_back(i * (g_bar / 32));
	const std::vector<uint64_t> ids = f.notes(positions, {{"probability", 0.5}, {"velocityVariance", 0.5}});
	std::vector<int> playedPitches;
	std::vector<uint16_t> playedVelocities;
	for (const engine::RenderNote& note : f.played(0))
	{
		playedPitches.push_back(note.pitch);
		playedVelocities.push_back(note.velocity);
	}

	// Applying the probability keeps the notes that play and resets their probability.
	Json result = f.call("note.apply", {{"part", f.part}, {"what", "probability"}});
	std::vector<int> kept;
	const Json applied = f.midiPart();
	for (const Json& note : applied.at("notes"))
	{
		kept.push_back(note.at("pitch").get<int>());
		CHECK_FALSE(note.contains("probability"));
	}
	std::sort(kept.begin(), kept.end());
	CHECK(kept == playedPitches);
	CHECK(result.at("removed").size() == ids.size() - kept.size());

	// Applying the variance writes the velocities they play with and resets it; only for the notes named.
	const uint64_t first = f.midiPart().at("notes").at(0).at("id").get<uint64_t>();
	f.call("note.apply", {{"part", f.part}, {"what", "velocityVariance"}, {"notes", {first}}});
	CHECK_FALSE(f.note(first).contains("velocityVariance"));
	const int pitch = f.note(first).at("pitch").get<int>();
	const auto index =
		static_cast<size_t>(std::find(playedPitches.begin(), playedPitches.end(), pitch) - playedPitches.begin());
	CHECK(std::lround(f.note(first).at("velocity").get<double>() * 65535.0) == playedVelocities.at(index));
	const Json after = f.midiPart();
	const auto others = std::count_if(after.at("notes").begin(), after.at("notes").end(),
		[](const Json& note) { return note.contains("velocityVariance"); });
	CHECK(static_cast<size_t>(others) == kept.size() - 1);

	// Each is one undo step.
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.midiPart().at("notes").size() == ids.size());
	CHECK_THAT(f.fails("note.apply", {{"part", f.part}, {"what", "pitch"}}), ContainsSubstring("what"));
}

TEST_CASE("note.apply keeps a muted note that its probability plays, still muted (#679)", "[unit]")
{
	// Reference manual p. 1173: Apply MIDI Play Probability removes only the notes whose probability is below 100%.
	Fixture f;
	const std::vector<uint64_t> muted = f.notes({0}, {{"mute", true}});
	const Json result = f.call("note.apply", {{"part", f.part}, {"what", "probability"}});
	CHECK(result.at("removed").empty());
	REQUIRE(f.midiPart().at("notes").size() == 1);
	CHECK(f.note(muted[0]).at("mute") == true);
}

TEST_CASE("note.apply in a shared copy applies that copy's choice to every copy", "[unit]")
{
	Fixture f;
	std::vector<int64_t> positions;
	positions.reserve(32);
	for (int i = 0; i < 32; ++i)
		positions.push_back(i * (g_bar / 32));
	f.notes(positions, {{"probability", 0.5}});
	const auto copy = f.call("event.copy", {{"events", {f.part}}, {"ticks", g_bar}, {"shared", true}})
						  .at("events")
						  .at(0)
						  .get<uint64_t>();
	// The pitches each copy plays: shared copies choose apart, by their own ids.
	const auto played = [&](int64_t from, int64_t to)
	{
		std::vector<int> pitches;
		for (const engine::RenderNote& note : f.played(0))
			if (note.start >= from && note.start < to)
				pitches.push_back(note.pitch);
		std::sort(pitches.begin(), pitches.end());
		return pitches;
	};
	const auto bar = f.call("event.get", {{"events", {copy}}}).at("events").at(0).at("start").get<int64_t>();
	const std::vector<int> original = played(0, bar);
	REQUIRE(!original.empty());
	CHECK(played(bar, 2 * bar) != original);

	// The copies share their notes: Apply in the copy keeps what the copy plays, and the original then plays it too.
	const Json result = f.call("note.apply", {{"part", copy}, {"what", "probability"}});
	const std::vector<int> kept = played(bar, 2 * bar);
	CHECK(played(0, bar) == kept);
	CHECK(kept.size() + result.at("removed").size() == positions.size());
	CHECK(f.midiPart().at("notes").size() == kept.size());
}

TEST_CASE("controller.line draws controller events along a line, a parabola or a periodic curve", "[unit]")
{
	Fixture f;
	// An event of the lane in the range goes, those of other lanes and outside stay.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", g_quarter}, {"number", 7}, {"value", 0.1}},
					{{"position", g_quarter}, {"number", 1}, {"value", 0.1}},
					{{"position", 3 * g_quarter}, {"number", 7}, {"value", 0.9}}}}});
	const Json lane = {{"type", "controller"}, {"number", 7}};
	Json result = f.call("controller.line",
		{{"part", f.part}, {"lane", lane}, {"mode", "line"}, {"from", {{"position", 0}, {"value", 0.0}}},
			{"to", {{"position", 2 * g_quarter}, {"value", 1.0}}}, {"density", g_quarter / 2}});
	CHECK(result.at("removed").size() == 1);
	const std::vector<Json> events = f.controllers();
	REQUIRE(events.size() == 7); // 0, 1/8, ... 2/4 and the two that stay
	std::vector<std::pair<int64_t, double>> seven;
	for (const Json& event : events)
		if (event.at("number") == 7)
			seven.emplace_back(event.at("position").get<int64_t>(), event.at("value").get<double>());
	REQUIRE(seven.size() == 6);
	for (size_t i = 0; i < 5; ++i)
	{
		CHECK(seven[i].first == static_cast<int64_t>(i) * g_quarter / 2);
		CHECK(seven[i].second == Approx(static_cast<double>(i) / 4.0).margin(1e-6));
	}
	CHECK(seven[5].first == 3 * g_quarter);

	// A parabola rises slowly first, reversed fast first.
	const auto valueAt = [&](int64_t position)
	{
		for (const Json& event : f.controllers())
			if (event.at("number") == 7 && event.at("position") == position)
				return event.at("value").get<double>();
		return -1.0;
	};
	f.call("controller.line",
		{{"part", f.part}, {"lane", lane}, {"mode", "parabola"}, {"from", {{"position", 0}, {"value", 0.0}}},
			{"to", {{"position", 2 * g_quarter}, {"value", 1.0}}}, {"density", g_quarter / 2}});
	CHECK(valueAt(g_quarter) == Approx(0.25).margin(1e-6));
	f.call("controller.line",
		{{"part", f.part}, {"lane", lane}, {"mode", "parabola"}, {"reverse", true},
			{"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", 2 * g_quarter}, {"value", 1.0}}},
			{"density", g_quarter / 2}});
	CHECK(valueAt(g_quarter) == Approx(0.75).margin(1e-6));

	// Periodic curves go from the start value to the end value and back once a period.
	const auto periodic = [&](const char* mode)
	{
		f.call("controller.line",
			{{"part", f.part}, {"lane", lane}, {"mode", mode}, {"from", {{"position", 0}, {"value", 0.2}}},
				{"to", {{"position", 2 * g_quarter}, {"value", 0.8}}}, {"density", g_quarter / 4},
				{"period", g_quarter}});
	};
	periodic("sine");
	CHECK(valueAt(0) == Approx(0.2).margin(1e-6));
	CHECK(valueAt(g_quarter / 2) == Approx(0.8).margin(1e-6));
	CHECK(valueAt(g_quarter / 4) == Approx(0.5).margin(1e-6));
	CHECK(valueAt(g_quarter) == Approx(0.2).margin(1e-6));
	periodic("triangle");
	CHECK(valueAt(g_quarter / 4) == Approx(0.5).margin(1e-6));
	CHECK(valueAt(g_quarter / 2) == Approx(0.8).margin(1e-6));
	CHECK(valueAt(3 * g_quarter / 4) == Approx(0.5).margin(1e-6));
	periodic("square");
	CHECK(valueAt(g_quarter / 4) == Approx(0.2).margin(1e-6));
	CHECK(valueAt(g_quarter / 2) == Approx(0.8).margin(1e-6));

	// Pitch bend and program change lanes: values 0-1, a program 0-127.
	f.call("controller.line",
		{{"part", f.part}, {"lane", {{"type", "program"}, {"channel", 2}}}, {"mode", "line"},
			{"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", g_quarter}, {"value", 1.0}}},
			{"density", g_quarter}});
	std::vector<int> programs;
	for (const Json& event : f.controllers())
		if (event.at("type") == "program")
		{
			programs.push_back(event.at("number").get<int>());
			CHECK(event.at("channel") == 2);
		}
	CHECK(programs == std::vector<int>{0, 127});

	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", lane}, {"mode", "line"}, {"from", {{"position", 10}, {"value", 0.0}}},
					   {"to", {{"position", 0}, {"value", 1.0}}}}),
		ContainsSubstring("from.position"));
	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", lane}, {"mode", "line"}, {"from", {{"position", 0}, {"value", 2.0}}},
					   {"to", {{"position", 10}, {"value", 1.0}}}}),
		ContainsSubstring("value must be 0 to 1"));
	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", {{"type", "controller"}, {"number", 200}}}, {"mode", "line"},
					   {"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", 10}, {"value", 1.0}}}}),
		ContainsSubstring("number"));
}

TEST_CASE("controller.line's modifier keys shape the curve: exponent, phase, offset and pulse", "[unit]")
{
	Fixture f;
	const Json lane = {{"type", "controller"}, {"number", 7}};
	const auto line = [&](const Json& extra)
	{
		Json parameters = {{"part", f.part}, {"lane", lane}, {"mode", "parabola"},
			{"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", 2 * g_quarter}, {"value", 1.0}}},
			{"density", g_quarter / 2}};
		parameters.update(extra);
		return f.call("controller.line", parameters);
	};
	const auto valueAt = [&](int64_t position)
	{
		for (const Json& event : f.controllers())
			if (event.at("number") == 7 && event.at("position") == position)
				return event.at("value").get<double>();
		return -1.0;
	};

	// The parabola's exponent (Shift): 4 is slower at the start than the default 2, reversed fast first.
	line(Json::object());
	CHECK(valueAt(g_quarter) == Approx(0.25).margin(1e-6));
	line({{"exponent", 4.0}});
	CHECK(valueAt(g_quarter) == Approx(0.0625).margin(1e-6));
	line({{"exponent", 4.0}, {"reverse", true}});
	CHECK(valueAt(g_quarter) == Approx(0.9375).margin(1e-6));
	line({{"exponent", 0.5}});
	CHECK(valueAt(g_quarter) == Approx(std::sqrt(0.5)).margin(1e-6));

	// The offset (Alt) moves the whole curve, clamped to the lane's range at its top.
	line({{"mode", "line"}, {"offset", 0.5}});
	CHECK(valueAt(0) == Approx(0.5).margin(1e-6));
	CHECK(valueAt(g_quarter) == Approx(1.0).margin(1e-6)); // 0.5 + 0.5 would be past the top
	CHECK(valueAt(2 * g_quarter) == Approx(1.0).margin(1e-6));
	line({{"mode", "line"}, {"offset", -0.25}});
	CHECK(valueAt(0) == Approx(0.0).margin(1e-6)); // clamped at the bottom
	CHECK(valueAt(2 * g_quarter) == Approx(0.75).margin(1e-6));

	// The periodic modes' phase (Ctrl): a quarter of a period shifts the sine up to its middle at the start.
	const auto periodic = [&](const char* mode, const Json& extra)
	{
		Json parameters = {{"part", f.part}, {"lane", lane}, {"mode", mode},
			{"from", {{"position", 0}, {"value", 0.2}}}, {"to", {{"position", 2 * g_quarter}, {"value", 0.8}}},
			{"density", g_quarter / 4}, {"period", g_quarter}};
		parameters.update(extra);
		return f.call("controller.line", parameters);
	};
	periodic("sine", {{"phase", 0.25}});
	CHECK(valueAt(0) == Approx(0.5).margin(1e-6));
	CHECK(valueAt(g_quarter / 4) == Approx(0.8).margin(1e-6)); // a quarter of the period later it peaks
	CHECK(valueAt(g_quarter) == Approx(0.5).margin(1e-6));
	periodic("sine", {{"phase", -0.25}}); // a phase past 1 or below 0 wraps
	CHECK(valueAt(0) == Approx(0.5).margin(1e-6));
	CHECK(valueAt(3 * g_quarter / 4) == Approx(0.8).margin(1e-6));
	// The offset moves a periodic curve too.
	periodic("triangle", {{"offset", 0.1}});
	CHECK(valueAt(g_quarter / 2) == Approx(0.9).margin(1e-6));

	// The pulse (Shift+Ctrl): the triangle peaks where it says, a sawtooth, and the square's pulse is its width.
	periodic("triangle", {{"pulse", 0.25}});
	CHECK(valueAt(g_quarter / 4) == Approx(0.8).margin(1e-6)); // the peak at a quarter of the period
	CHECK(valueAt(g_quarter / 2) == Approx(0.2 + (0.6 * (1.0 - 0.5) / 0.75)).margin(1e-6));
	periodic("square", {{"pulse", 0.25}});
	CHECK(valueAt(0) == Approx(0.2).margin(1e-6));
	CHECK(valueAt(g_quarter / 4) == Approx(0.8).margin(1e-6)); // the pulse ends at a quarter of the period
	CHECK(valueAt(g_quarter / 2) == Approx(0.8).margin(1e-6));
	CHECK(valueAt(3 * g_quarter / 4) == Approx(0.8).margin(1e-6));
	CHECK(valueAt(g_quarter) == Approx(0.2).margin(1e-6)); // the period starts over

	// The modifier keys of a note lane's line clamp to its range too: the velocity variance from -1 to 1.
	const uint64_t note =
		f.call("note.add",
			 {{"part", f.part},
				 {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.call("controller.line",
		{{"part", f.part}, {"lane", {{"type", "velocityVariance"}}}, {"mode", "line"},
			{"from", {{"position", 0}, {"value", -1.0}}}, {"to", {{"position", g_quarter}, {"value", 1.0}}},
			{"offset", 0.5}});
	CHECK(f.note(note).at("velocityVariance").get<double>() ==
		Approx(-0.5).margin(1e-6)); // -1 at the start, moved up 0.5

	// The parameters out of their ranges refuse the command.
	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", lane}, {"mode", "parabola"}, {"from", {{"position", 0}, {"value", 0.0}}},
					   {"to", {{"position", g_quarter}, {"value", 1.0}}}, {"exponent", 0.0}}),
		ContainsSubstring("exponent"));
	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", lane}, {"mode", "triangle"}, {"from", {{"position", 0}, {"value", 0.0}}},
					   {"to", {{"position", g_quarter}, {"value", 1.0}}}, {"pulse", 1.0}}),
		ContainsSubstring("pulse"));
	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", lane}, {"mode", "line"}, {"from", {{"position", 0}, {"value", 0.0}}},
					   {"to", {{"position", g_quarter}, {"value", 1.0}}}, {"offset", 2.0}}),
		ContainsSubstring("offset"));
}

TEST_CASE("controller.line stays in the part and refuses lines of too many events", "[unit]")
{
	Fixture f;
	const Json lane = {{"type", "controller"}, {"number", 7}};
	const auto line = [&](uint64_t part, int64_t to, int64_t density)
	{
		return Json{{"part", part}, {"lane", lane}, {"mode", "line"}, {"from", {{"position", 0}, {"value", 0.0}}},
			{"to", {{"position", to}, {"value", 1.0}}}, {"density", density}};
	};
	// The part's last tick is the last position: playback leaves out events from the part's end on, so at and past it
	// the command changes nothing.
	CHECK_THAT(f.fails("controller.line", line(f.part, g_bar, g_quarter)), ContainsSubstring("part's end"));
	CHECK_THAT(f.fails("controller.line", line(f.part, 100000 * g_bar, 1)), ContainsSubstring("part's end"));
	CHECK(f.controllers().empty());
	CHECK(f.call("controller.line", line(f.part, g_bar - 1, g_quarter)).at("controllers").size() == 5);
	CHECK(f.controllers().back().at("position") == g_bar - 1);
	// On a note lane too.
	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", {{"type", "velocity"}}}, {"mode", "line"},
					   {"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", g_bar}, {"value", 1.0}}}}),
		ContainsSubstring("part's end"));

	// A part on a linear track is measured in samples: its end in ticks follows the tempo, 120 BPM by default.
	const auto linear = f.call("track.add", {{"type", "instrument"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto seconds = f.call("midiPart.add", {{"track", linear}, {"position", 0}, {"length", 48000}})
							 .at("part")
							 .at("id")
							 .get<uint64_t>();
	CHECK(f.call("controller.line", line(seconds, (2 * g_quarter) - 1, g_quarter)).at("controllers").size() == 3);
	CHECK_THAT(f.fails("controller.line", line(seconds, 2 * g_quarter, g_quarter)), ContainsSubstring("part's end"));

	// A long part takes a line of at most 65536 events.
	const auto ticks = f.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", 1000 * g_bar}})
						   .at("part")
						   .at("id")
						   .get<uint64_t>();
	CHECK_THAT(f.fails("controller.line", line(ticks, (1000 * g_bar) - 1, 1)), ContainsSubstring("65536"));
	CHECK_THAT(f.fails("controller.line", line(ticks, 65536, 1)), ContainsSubstring("65536")); // 65537 events
	CHECK(f.call("controller.line", line(ticks, 65535, 1)).at("controllers").size() == 65536);
}

TEST_CASE("controller.transform applies the controller event editor's smart controls to a range's events", "[unit]")
{
	Fixture f;
	// CC7 events at the quarters, values 0.2 to 0.8; a CC1 event and a SysEx one stay out of the transforms.
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.2}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.4}},
					{{"position", 2 * g_quarter}, {"number", 7}, {"value", 0.6}},
					{{"position", 3 * g_quarter}, {"number", 7}, {"value", 0.8}},
					{{"position", g_quarter}, {"number", 1}, {"value", 0.9}},
					{{"position", g_quarter}, {"type", "sysEx"}, {"data", {0xF0, 0x7E, 0xF7}}}}}});
	std::vector<uint64_t> ids;
	uint64_t sysEx = 0;
	for (const Json& event : added.at("controllers"))
		if (event.at("type") == "sysEx")
			sysEx = event.at("id").get<uint64_t>();
		else if (event.value("number", -1) == 7)
			ids.push_back(event.at("id").get<uint64_t>());
	REQUIRE(ids.size() == 4);
	const auto valueAt = [&](int64_t position)
	{
		for (const Json& event : f.controllers())
			if (event.value("number", -1) == 7 && event.at("position") == position)
				return event.at("value").get<double>();
		return -1.0;
	};
	const auto positionOf = [&](uint64_t id)
	{
		for (const Json& event : f.controllers())
			if (event.at("id") == id)
				return event.at("position").get<int64_t>();
		return int64_t{-1};
	};
	const auto transform = [&](const std::string& mode, int64_t from, int64_t to, double delta, const Json& named,
							   const Json& extra = Json::object())
	{
		Json parameters = {
			{"part", f.part}, {"controllers", named}, {"mode", mode}, {"from", from}, {"to", to}, {"delta", delta}};
		parameters.update(extra);
		return f.call("controller.transform", parameters);
	};
	const Json all = Json(ids);                                 // the events at 0 to 3 quarters
	const Json inRange = Json::array({ids[0], ids[1], ids[2]}); // those in a range of 0 to 2 quarters

	// Move Vertically adds the drag to every named value; the event at 3 quarters, outside the range, is not named
	// and keeps its value.
	CHECK(transform("moveVertical", 0, 2 * g_quarter, 0.1, inRange).at("controllers").size() == 3);
	CHECK(valueAt(0) == Approx(0.3));
	CHECK(valueAt(g_quarter) == Approx(0.5));
	CHECK(valueAt(2 * g_quarter) == Approx(0.7));
	CHECK(valueAt(3 * g_quarter) == Approx(0.8));
	for (const Json& event : f.controllers())
		if (event.value("number", -1) == 1)
			CHECK(event.at("value").get<double>() == Approx(0.9));

	// Tilt Left moves the left part most, Tilt Right the right part most.
	transform("tiltLeft", 0, 2 * g_quarter, 0.2, inRange);
	CHECK(valueAt(0) == Approx(0.5));
	CHECK(valueAt(g_quarter) == Approx(0.6));
	CHECK(valueAt(2 * g_quarter) == Approx(0.7));
	transform("tiltRight", 0, 2 * g_quarter, 0.2, inRange);
	CHECK(valueAt(0) == Approx(0.5));
	CHECK(valueAt(g_quarter) == Approx(0.7));
	CHECK(valueAt(2 * g_quarter) == Approx(0.9));

	// Scale Vertically multiplies every value, Scale Around Absolute Center scales around 0.5, Scale Around Relative
	// Center around the events' own center, or around the center given.
	const auto was = [](int i) { return (i == 3 ? 0.8 : 0.5 + (0.2 * i)) * 0.5; }; // after the tilts, halved
	transform("scaleVertical", 0, 3 * g_quarter, -0.5, all);
	for (int i = 0; i < 4; ++i)
		CHECK(valueAt(static_cast<int64_t>(i) * g_quarter) == Approx(was(i)).margin(1e-9));
	transform("scaleAbsolute", 0, 3 * g_quarter, 1.0, all);
	for (int i = 0; i < 4; ++i)
		CHECK(valueAt(static_cast<int64_t>(i) * g_quarter) ==
			Approx(std::clamp(0.5 + ((was(i) - 0.5) * 2.0), 0.0, 1.0)).margin(1e-9));
	transform("scaleRelative", 0, 3 * g_quarter, -1.0, all); // every value to their center, (0 + 0.4) / 2
	for (const Json& event : f.controllers())
		if (event.value("number", -1) == 7)
			CHECK(event.at("value").get<double>() == Approx(0.2).margin(1e-9));
	transform("scaleRelative", 0, 3 * g_quarter, -1.0, all, {{"center", 0.5}}); // one center given
	for (const Json& event : f.controllers())
		if (event.value("number", -1) == 7)
			CHECK(event.at("value").get<double>() == Approx(0.5).margin(1e-9));

	// Stretch scales the positions around the range's middle, Compress Left toward its end, Compress Right away
	// from its start.
	transform("stretch", 0, 2 * g_quarter, -0.2, inRange); // middle g_quarter, distances * 0.8 around it
	CHECK(positionOf(ids[0]) == std::llround(g_quarter * 0.2));
	CHECK(positionOf(ids[1]) == g_quarter);
	CHECK(positionOf(ids[2]) == std::llround(g_quarter * 1.8));
	transform("compressLeft", 0, 2 * g_quarter, 0.5, inRange); // toward 2 * g_quarter, distances * 0.5
	CHECK(positionOf(ids[0]) == std::llround(g_quarter * 1.1));
	CHECK(positionOf(ids[2]) == std::llround(g_quarter * 1.9));
	transform("compressRight", 0, 2 * g_quarter, 0.5, inRange); // away from 0, distances * 1.5
	CHECK(positionOf(ids[0]) == std::llround(g_quarter * 1.65));
	CHECK(positionOf(ids[1]) == std::llround(g_quarter * 2.25));
	CHECK(positionOf(ids[2]) == std::llround(g_quarter * 2.85));

	// A program change's 0-1 is program 0-127.
	const Json programs = f.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 0}, {"type", "program"}, {"number", 10}}}}});
	const uint64_t program = programs.at("controllers").at(0).at("id").get<uint64_t>();
	transform("moveVertical", 0, g_quarter, 0.25, Json::array({program}));
	for (const Json& event : f.controllers())
		if (event.at("id") == program)
			CHECK(event.at("number") == 42); // (10 / 127 + 0.25) * 127, rounded

	// One undo step brings the last transform back.
	f.call("history.undo");
	for (const Json& event : f.controllers())
		if (event.at("id") == program)
			CHECK(event.at("number") == 10);

	// The refusals: a named event outside the range, a bad mode, to before from, a delta out of range, a SysEx
	// event, an unknown id, an empty list.
	CHECK_THAT(
		f.fails("controller.transform",
			{{"part", f.part}, {"controllers", all}, {"mode", "nope"}, {"from", 0}, {"to", g_quarter}, {"delta", 0.1}}),
		ContainsSubstring("mode must be one of"));
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", f.part}, {"controllers", all}, {"mode", "moveVertical"}, {"from", g_quarter}, {"to", 0},
					   {"delta", 0.1}}),
		ContainsSubstring("to must not be before from"));
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", f.part}, {"controllers", all}, {"mode", "moveVertical"}, {"from", 0},
					   {"to", 2 * g_quarter}, {"delta", 0.1}}),
		ContainsSubstring("must lie in the range"));
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", f.part}, {"controllers", all}, {"mode", "stretch"}, {"from", 0}, {"to", g_quarter},
					   {"delta", -1.0}}),
		ContainsSubstring("more than -1"));
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", f.part}, {"controllers", all}, {"mode", "compressLeft"}, {"from", 0}, {"to", g_quarter},
					   {"delta", 1.0}}),
		ContainsSubstring("less than 1"));
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", f.part}, {"controllers", inRange}, {"mode", "stretch"}, {"from", 0}, {"to", 3 * g_quarter},
					   {"delta", 1.0}}),
		ContainsSubstring("outside the part"));
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", f.part}, {"controllers", Json::array({sysEx})}, {"mode", "moveVertical"}, {"from", 0},
					   {"to", g_quarter}, {"delta", 0.1}}),
		ContainsSubstring("can't be transformed"));
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", f.part}, {"controllers", Json::array({sysEx + 1000})}, {"mode", "moveVertical"},
					   {"from", 0}, {"to", g_quarter}, {"delta", 0.1}}),
		ContainsSubstring("no controller"));
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", f.part}, {"controllers", Json::array()}, {"mode", "moveVertical"}, {"from", 0},
					   {"to", g_quarter}, {"delta", 0.1}}),
		ContainsSubstring("must not be empty"));
}

TEST_CASE("controller.transform over two parts uses the whole range and one center", "[unit]")
{
	Fixture f;
	// Two adjacent one-bar parts on the track, a CC7 event in each: 0.4 at 3 quarters of the first, 0.6 at a quarter
	// of the second (5 quarters in the project).
	const uint64_t second = f.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const Json first = f.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 3 * g_quarter}, {"number", 7}, {"value", 0.4}}}}});
	const Json other = f.call("controller.add",
		{{"part", second}, {"controllers", {{{"position", g_quarter}, {"number", 7}, {"value", 0.6}}}}});
	const uint64_t firstId = first.at("controllers").at(0).at("id").get<uint64_t>();
	const uint64_t secondId = other.at("controllers").at(0).at("id").get<uint64_t>();
	const auto valueOf = [&](uint64_t part, uint64_t id)
	{
		const Json project = f.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				for (const Json& event : each.at("controllers"))
					if (event.at("id") == id)
						return event.at("value").get<double>();
		return -1.0;
	};
	// The editor's range in project ticks, 2 to 6 quarters, the middle of each part. Per part it is relative to the
	// part's start: 2 to 6 quarters for the first, past its end, and -2 to 2 quarters for the second. Tilt Left by
	// 0.2: the first part's event lies at x 0.25 of the range and gets +0.15, the second's at x 0.75 and gets +0.05,
	// one curve over both parts, not each part's own range.
	f.call("controller.transform",
		{{"part", f.part}, {"controllers", Json::array({firstId})}, {"mode", "tiltLeft"}, {"from", 2 * g_quarter},
			{"to", 6 * g_quarter}, {"delta", 0.2}});
	CHECK(valueOf(f.part, firstId) == Approx(0.55));
	f.call("controller.transform",
		{{"part", second}, {"controllers", Json::array({secondId})}, {"mode", "tiltLeft"}, {"from", -2 * g_quarter},
			{"to", 2 * g_quarter}, {"delta", 0.2}});
	CHECK(valueOf(second, secondId) == Approx(0.65));
	// One center given, both parts scale around it: delta -1 brings both values to 0.5.
	f.call("controller.transform",
		{{"part", f.part}, {"controllers", Json::array({firstId})}, {"mode", "scaleRelative"}, {"from", 2 * g_quarter},
			{"to", 6 * g_quarter}, {"delta", -1.0}, {"center", 0.5}});
	CHECK(valueOf(f.part, firstId) == Approx(0.5));
	f.call("controller.transform",
		{{"part", second}, {"controllers", Json::array({secondId})}, {"mode", "scaleRelative"},
			{"from", -2 * g_quarter}, {"to", 2 * g_quarter}, {"delta", -1.0}, {"center", 0.5}});
	CHECK(valueOf(second, secondId) == Approx(0.5));
	// A named event outside the range is refused, also with a range that reaches past the part.
	CHECK_THAT(f.fails("controller.transform",
				   {{"part", second}, {"controllers", Json::array({secondId})}, {"mode", "moveVertical"},
					   {"from", 2 * g_quarter}, {"to", 6 * g_quarter}, {"delta", 0.1}}),
		ContainsSubstring("must lie in the range"));
}

TEST_CASE("controller.line on a note lane changes the notes in its range", "[unit]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.notes({0, g_quarter, 2 * g_quarter, 3 * g_quarter});
	const auto line = [&](const Json& lane, double from, double to, const Json& extra = Json::object())
	{
		Json parameters = {{"part", f.part}, {"lane", lane}, {"mode", "line"},
			{"from", {{"position", 0}, {"value", from}}}, {"to", {{"position", 2 * g_quarter}, {"value", to}}}};
		parameters.update(extra);
		return f.call("controller.line", parameters);
	};
	Json result = line({{"type", "velocity"}}, 1.0, 0.0);
	CHECK(result.at("notes").size() == 3);
	CHECK(f.note(ids[0]).at("velocity").get<double>() == Approx(1.0));
	CHECK(f.note(ids[1]).at("velocity").get<double>() == Approx(0.5).margin(1e-4));
	CHECK(f.note(ids[2]).at("velocity").get<double>() == Approx(0.0));
	CHECK(f.note(ids[3]).at("velocity").get<double>() == Approx(0.5).margin(1e-4)); // outside the range

	// Only the notes named, such as the selected ones.
	line({{"type", "offVelocity"}}, 0.25, 0.25, {{"notes", {ids[1]}}});
	CHECK(f.note(ids[1]).at("releaseVelocity").get<double>() == Approx(0.25).margin(1e-4));
	CHECK(f.note(ids[0]).at("releaseVelocity").get<double>() == Approx(0.5).margin(1e-4));
	line({{"type", "probability"}}, 0.5, 0.5);
	CHECK(f.note(ids[2]).at("probability").get<double>() == Approx(0.5));
	line({{"type", "velocityVariance"}}, -1.0, 1.0);
	CHECK(f.note(ids[0]).at("velocityVariance").get<double>() == Approx(-1.0));
	CHECK(f.note(ids[1]).value("velocityVariance", 0.0) == Approx(0.0).margin(1e-6));
	// One undo step each.
	f.call("history.undo");
	CHECK_FALSE(f.note(ids[0]).contains("velocityVariance"));
}

TEST_CASE("controller events have a Type of New Controller Events", "[unit]")
{
	// #737, reference manual pp. 1159, 1181-1182: Type of New Controller Events, and an event's Curve Type.
	Fixture f;
	CHECK(f.call("settings.get", {{"key", "midi.newControllerEvents"}}).at("value") == "step");
	const auto add = [&f](const Json& items)
	{ return f.call("controller.add", {{"part", f.part}, {"controllers", items}}).at("controllers"); };
	Json added = add(Json::array({{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 0.0}},
		{{"position", g_quarter}, {"type", "controller"}, {"number", 7}, {"value", 1.0}}}));
	CHECK_FALSE(added.at(0).contains("curve")); // step
	CHECK_FALSE(added.at(1).contains("curve"));

	// The setting makes the next new events ramps.
	f.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "ramp"}});
	added = add(Json::array({{{"position", g_quarter}, {"type", "controller"}, {"number", 11}, {"value", 0.5}}}));
	CHECK(added.at(0).at("curve") == "ramp");
	// An event that names its curve overrides the setting.
	added = add(
		Json::array({{{"position", 0}, {"type", "controller"}, {"number", 12}, {"value", 0.5}, {"curve", "step"}}}));
	CHECK_FALSE(added.at(0).contains("curve"));
	// Continuous events curve: control changes, pitch bend, channel pressure, poly pressure and registered and
	// assignable controllers. Program changes don't.
	CHECK_THAT(f.fails("controller.add",
				   {{"part", f.part},
					   {"controllers", {{{"position", 0}, {"type", "program"}, {"number", 3}, {"curve", "ramp"}}}}}),
		ContainsSubstring("curve"));
	for (const Json& item : {Json{{"position", 0}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.5}},
			 Json{{"position", 0}, {"type", "registered"}, {"number", 0}, {"value", 0.5}},
			 Json{{"position", 0}, {"type", "assignable"}, {"number", 2}, {"value", 0.5}}})
	{
		const Json curved = add(Json::array({item}));
		CHECK(curved.at(0).at("curve") == "ramp"); // from the setting
	}
	CHECK_THAT(
		f.fails("controller.add",
			{{"part", f.part},
				{"controllers",
					{{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 0.5}, {"curve", "curve"}}}}}),
		ContainsSubstring("step"));

	// controller.set changes the curve too.
	const uint64_t id = added.at(0).at("id").get<uint64_t>();
	Json changed = f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"curve", "ramp"}}}}});
	CHECK(changed.at("controllers").at(0).at("curve") == "ramp");
	CHECK(f.call("history.get").at("steps").back().at("action") == "Change controllers");
	f.call("history.undo");
	for (const Json& event : f.controllers())
		if (event.at("id") == id)
			CHECK(!event.contains("curve"));
	f.call("history.redo");
	changed = f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"curve", "step"}}}}});
	CHECK_FALSE(changed.at("controllers").at(0).contains("curve"));
}

TEST_CASE("a controller event's curve is saved with the project", "[integration]")
{
	const test::TempDir dir;
	Fixture f;
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 0.5}, {"curve", "ramp"}}}}});
	const Json extra = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.5}, {"curve", "ramp"}},
					{{"position", 0}, {"type", "registered"}, {"number", 0}, {"value", 0.5}, {"curve", "ramp"}},
					{{"position", 0}, {"type", "assignable"}, {"number", 1}, {"value", 0.5}, {"curve", "ramp"}}}}});
	const std::string file = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	const std::vector<Json> saved = f.controllers();
	CHECK(saved.at(0).at("curve") == "ramp");
	for (const Json& event : extra.at("controllers"))
	{
		const uint64_t id = event.at("id").get<uint64_t>();
		const auto found =
			std::find_if(saved.begin(), saved.end(), [id](const Json& each) { return each.at("id") == id; });
		REQUIRE(found != saved.end());
		CHECK(found->at("curve") == "ramp");
	}
	(void)added;
}

TEST_CASE("controller events ramp between their values in playback", "[unit]")
{
	// #737, reference manual pp. 1181-1182: the engine interpolates between two events of a lane.
	Fixture f;
	const Json events = Json::array({{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 0.0}},
		{{"position", g_quarter}, {"type", "controller"}, {"number", 7}, {"value", 1.0}, {"curve", "ramp"}},
		{{"position", 0}, {"type", "controller"}, {"number", 11}, {"value", 0.0}},
		{{"position", g_quarter}, {"type", "controller"}, {"number", 11}, {"value", 1.0}}});
	f.call("controller.add", {{"part", f.part}, {"controllers", events}});
	f.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "step"}});

	const auto lane = [&f](int number)
	{
		std::vector<engine::RenderController> events;
		for (const engine::RenderController& controller : f.renderedControllers())
			if (controller.type == engine::ControllerType::Control && controller.number == number)
				events.push_back(controller);
		std::stable_sort(events.begin(), events.end(),
			[](const engine::RenderController& a, const engine::RenderController& b)
			{ return a.position < b.position; });
		return events;
	};
	const auto ramp = lane(7);
	REQUIRE(ramp.size() > 2); // the two events and the values between them
	CHECK(ramp.front().position == 0);
	CHECK(ramp.front().value == 0);
	CHECK(ramp.back().position == 24000); // a quarter note at 120 BPM and 48 kHz
	CHECK(ramp.back().value == static_cast<uint32_t>(engine::g_maxControllerValue));
	for (size_t i = 1; i < ramp.size(); ++i)
	{
		CHECK(ramp[i].position % 64 == 0); // g_automationInterval
		CHECK(ramp[i].position > ramp[i - 1].position);
		CHECK(ramp[i].value > ramp[i - 1].value);
	}
	// The step lane has only its two events.
	CHECK(lane(11).size() == 2);
}

TEST_CASE("poly pressure and registered and assignable controllers ramp between their values in playback", "[unit]")
{
	// #737, reference manual pp. 1181-1182: ramps interpolate at MIDI 1.0's resolution, which is 0-127 for poly
	// pressure and 14 bits for the data entry of registered and assignable controllers.
	Fixture f;
	f.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", 0}, {"length", 2 * g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}});
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "polyPressure"}, {"number", 64}, {"value", 0.0}},
					{{"position", g_quarter}, {"type", "polyPressure"}, {"number", 64}, {"value", 1.0},
						{"curve", "ramp"}},
					{{"position", 0}, {"type", "registered"}, {"number", 0}, {"value", 0.0}},
					{{"position", g_quarter}, {"type", "registered"}, {"number", 0}, {"value", 1.0}, {"curve", "ramp"}},
					{{"position", 2 * g_quarter}, {"type", "assignable"}, {"number", 5}, {"value", 0.0}},
					{{"position", 3 * g_quarter}, {"type", "assignable"}, {"number", 5}, {"value", 1.0},
						{"curve", "ramp"}}}}});
	const std::vector<engine::RenderController> rendered = f.renderedControllers();

	// Poly pressure keeps its type, with the values between the two events.
	std::vector<engine::RenderController> pressure;
	for (const engine::RenderController& controller : rendered)
		if (controller.type == engine::ControllerType::PolyPressure && controller.number == 64)
			pressure.push_back(controller);
	std::stable_sort(pressure.begin(), pressure.end(),
		[](const engine::RenderController& a, const engine::RenderController& b) { return a.position < b.position; });
	REQUIRE(pressure.size() > 2);
	CHECK(pressure.front().position == 0);
	CHECK(pressure.front().value == 0);
	CHECK(pressure.back().position == 24000);
	CHECK(pressure.back().value == static_cast<uint32_t>(engine::g_maxControllerValue));
	for (size_t i = 1; i < pressure.size(); ++i)
	{
		CHECK(pressure[i].position % 64 == 0); // g_automationInterval
		CHECK(pressure[i].position > pressure[i - 1].position);
		CHECK(pressure[i].value > pressure[i - 1].value);
	}

	// Registered and assignable controllers play as their four control changes, with a data entry MSB that rises
	// from 0 to 127 over the ramp.
	const auto entries = [&rendered](int64_t from, int64_t to, uint8_t number)
	{
		std::vector<std::pair<int64_t, int>> found;
		for (const engine::RenderController& controller : rendered)
		{
			if (controller.position < from || controller.position > to)
				continue;
			if (controller.type == engine::ControllerType::Control && controller.number == number)
				found.emplace_back(controller.position, engine::midi::controllerToMidi1(controller.value));
			if (controller.type != engine::ControllerType::Registered &&
				controller.type != engine::ControllerType::Assignable)
				continue;
			for (const auto& [control, byte] : engine::midi::parameterControls(
					 controller.type == engine::ControllerType::Registered, controller.number, controller.value))
				if (control == number)
					found.emplace_back(controller.position, byte);
		}
		std::stable_sort(found.begin(), found.end());
		return found;
	};
	const std::vector<std::pair<int64_t, int>> rpnNumber = entries(0, 24000, 101);
	const std::vector<std::pair<int64_t, int>> rpnMsb = entries(0, 24000, 6);
	const std::vector<std::pair<int64_t, int>> rpnLsb = entries(0, 24000, 38);
	REQUIRE(rpnMsb.size() > 2);
	CHECK(rpnNumber.size() == rpnMsb.size());
	CHECK(rpnLsb.size() == rpnMsb.size());
	CHECK(rpnMsb.back().second == 127);
	CHECK(rpnMsb.back().first == 24000);
	for (size_t i = 1; i < rpnMsb.size(); ++i)
		CHECK(rpnMsb[i].second >= rpnMsb[i - 1].second);
	CHECK(std::adjacent_find(rpnLsb.begin(), rpnLsb.end(),
			  [](const auto& a, const auto& b) { return a.second != b.second; }) != rpnLsb.end());
	const std::vector<std::pair<int64_t, int>> nrpnNumber = entries(48000, 72000, 99);
	const std::vector<std::pair<int64_t, int>> nrpnMsb = entries(48000, 72000, 6);
	REQUIRE(nrpnMsb.size() > 2);
	CHECK(nrpnNumber.size() == nrpnMsb.size());
	CHECK(nrpnMsb.back().second == 127);
	CHECK(nrpnMsb.back().first == 72000);
	CHECK(nrpnMsb.front().second < nrpnMsb.back().second);
}

TEST_CASE("a ramp bends into a curve with the event's bend", "[unit]")
{
	// #737, reference manual p. 1182: a handle moved up or down turns the ramp into a curve. The event's bend is
	// -1 to 1, 0 straight; positive bulges toward higher values, whichever way the ramp goes.
	Fixture f;
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 0.0}},
					{{"position", g_quarter}, {"type", "controller"}, {"number", 7}, {"value", 1.0}, {"curve", "ramp"},
						{"bend", 0.5}},
					{{"position", 0}, {"type", "controller"}, {"number", 11}, {"value", 1.0}},
					{{"position", g_quarter}, {"type", "controller"}, {"number", 11}, {"value", 0.0}, {"curve", "ramp"},
						{"bend", 0.5}}}}});
	CHECK(added.at("controllers").at(1).at("bend") == 0.5);
	CHECK_FALSE(added.at("controllers").at(0).contains("bend"));
	const uint64_t id = added.at("controllers").at(1).at("id").get<uint64_t>();

	// Refused: out of range, and on events that can't curve.
	CHECK_THAT(f.fails("controller.add",
				   {{"part", f.part},
					   {"controllers",
						   {{{"position", 0}, {"type", "controller"}, {"number", 1}, {"value", 0.5}, {"bend", 2}}}}}),
		ContainsSubstring("bend"));
	CHECK_THAT(f.fails("controller.add",
				   {{"part", f.part},
					   {"controllers", {{{"position", 0}, {"type", "program"}, {"number", 1}, {"bend", 0.5}}}}}),
		ContainsSubstring("bend"));

	const auto lane = [&f](int number)
	{
		std::vector<engine::RenderController> events;
		for (const engine::RenderController& controller : f.renderedControllers())
			if (controller.type == engine::ControllerType::Control && controller.number == number)
				events.push_back(controller);
		std::stable_sort(events.begin(), events.end(),
			[](const engine::RenderController& a, const engine::RenderController& b)
			{ return a.position < b.position; });
		return events;
	};
	const auto fraction = [](const engine::RenderController& event)
	{ return static_cast<double>(event.value) / engine::g_maxControllerValue; };
	// The share of the ramp's travel that a point has made, from 0 where it starts to 1 where it ends.
	const auto travelled = [&](const std::vector<engine::RenderController>& events, bool rising)
	{
		std::vector<std::pair<double, double>> points; // position share, value share
		for (const engine::RenderController& event : events)
		{
			const double travel = rising ? fraction(event) : 1.0 - fraction(event);
			points.emplace_back(static_cast<double>(event.position) / 24000.0, travel);
		}
		return points;
	};
	for (const bool rising : {true, false})
	{
		const auto points = travelled(lane(rising ? 7 : 11), rising);
		REQUIRE(points.size() > 4);
		for (const auto& [x, travel] : points)
		{
			// Bulging up: a rising ramp is ahead of its straight line, a falling one behind it (it stays high).
			if (x > 0.0 && x < 1.0)
				CHECK((rising ? travel > x : travel < x));
		}
	}
	// A bend of 0.5 puts the middle where midi::rampShare says.
	const double middle = engine::midi::rampShare(0.5, 0.5, true);
	CHECK(middle > 0.5);
	CHECK(engine::midi::rampShare(0.5, 0.5, false) == Approx(1.0 - middle));
	CHECK(engine::midi::rampShare(0.0, 0.5, true) == Approx(0.0));
	CHECK(engine::midi::rampShare(1.0, -0.5, false) == Approx(1.0));
	CHECK(engine::midi::rampShare(0.3, 0.0, true) == Approx(0.3));
	CHECK(engine::midi::rampShare(0.5, -0.5, true) == Approx(1.0 - middle));
	// rampBend is the inverse of the middle's offset.
	CHECK(engine::midi::rampBend(middle - 0.5) == Approx(0.5));
	CHECK(engine::midi::rampBend(-(middle - 0.5)) == Approx(-0.5));
	CHECK(engine::midi::rampBend(0.0) == Approx(0.0));
	CHECK(engine::midi::rampBend(0.49) == Approx(1.0)); // as far as the handle goes

	// A negative bend bulges down.
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"bend", -0.5}}}}});
	for (const auto& [x, travel] : travelled(lane(7), true))
		if (x > 0.0 && x < 1.0)
			CHECK(travel < x);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Change controllers");
	f.call("history.undo");
	for (const Json& event : f.controllers())
		if (event.at("id") == id)
			CHECK(event.at("bend") == 0.5);
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"bend", 0.0}}}}});
	for (const Json& event : f.controllers())
		if (event.at("id") == id)
			CHECK_FALSE(event.contains("bend"));
	// The bend stays when the event goes back to a step, and is saved with the project.
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"bend", 0.25}, {"curve", "step"}}}}});
	const test::TempDir dir;
	const std::string file = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	for (const Json& event : f.controllers())
		if (event.at("id") == id)
			CHECK(event.at("bend") == 0.25);
	CHECK(lane(7).size() == 2); // a step plays no values in between
}

TEST_CASE("a poly pressure ramp sends nothing in the gap between notes of its pitch", "[unit]")
{
	// #2550: a poly pressure ramp only sends values while a note of its pitch plays.
	Fixture f;
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 64}, {"velocity", 0.5}},
					{{"position", g_quarter / 2}, {"length", g_quarter / 2}, {"pitch", 64}, {"velocity", 0.5}}}}});
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "polyPressure"}, {"number", 64}, {"value", 0.0}},
					{{"position", 3 * g_quarter / 4}, {"type", "polyPressure"}, {"number", 64}, {"value", 1.0},
						{"curve", "ramp"}}}}});
	std::vector<engine::RenderController> pressure;
	for (const engine::RenderController& controller : f.renderedControllers())
		if (controller.type == engine::ControllerType::PolyPressure && controller.number == 64)
			pressure.push_back(controller);
	std::stable_sort(pressure.begin(), pressure.end(),
		[](const engine::RenderController& a, const engine::RenderController& b) { return a.position < b.position; });
	// A quarter is 24000 samples at 120 BPM and 48 kHz: the notes run 0-6000 and 12000-24000, the ramp 0-18000.
	REQUIRE(pressure.size() > 2);
	CHECK(pressure.front().position == 0);
	CHECK(pressure.back().position == 18000);
	for (const engine::RenderController& controller : pressure)
		CHECK((controller.position <= 6000 || controller.position >= 12000));
	CHECK(std::any_of(pressure.begin(), pressure.end(), [](const engine::RenderController& controller)
		{ return controller.position > 0 && controller.position < 6000; }));
	CHECK(std::any_of(pressure.begin(), pressure.end(), [](const engine::RenderController& controller)
		{ return controller.position > 12000 && controller.position < 18000; }));
}

TEST_CASE("controller events drawn with controller.line play back", "[integration]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	f.call("channel.set",
		{{"channel", f.call("project.get").at("tracks").at(0).at("channel")}, {"instrument", "testSynth"}});
	f.notes({0}, {{"velocity", 0.25}});
	f.call("controller.line",
		{{"part", f.part}, {"lane", {{"type", "controller"}, {"number", 7}}}, {"mode", "line"},
			{"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", g_quarter}, {"value", 1.0}}},
			{"density", g_quarter / 2}});
	f.call("controller.line",
		{{"part", f.part}, {"lane", {{"type", "velocity"}}}, {"mode", "line"},
			{"from", {{"position", 0}, {"value", 1.0}}}, {"to", {{"position", 0}, {"value", 1.0}}}});
	f.call("midi.capture", {{"start", true}});
	f.call("transport.play");
	f.call("audio.render", {{"frames", 24100}}); // a quarter at 120 BPM is half a second
	std::vector<int> volumes;
	int velocity = -1;
	const Json captured = f.call("midi.capture");
	for (const Json& message : captured.at("captured"))
	{
		const auto bytes = message.at("bytes").get<std::vector<int>>();
		if ((bytes[0] & 0xF0) == 0xB0 && bytes[1] == 7)
			volumes.push_back(bytes[2]);
		if ((bytes[0] & 0xF0) == 0x90)
			velocity = bytes[2];
	}
	CHECK(volumes == std::vector<int>{0, 64, 127});
	CHECK(velocity == 127);
}

TEST_CASE("play probability and velocity variance draw anew on each cycle pass", "[integration]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 4}});
	f.call("channel.set",
		{{"channel", f.call("project.get").at("tracks").at(0).at("channel")}, {"instrument", "testSynth"}});
	std::vector<int64_t> positions;
	positions.reserve(32);
	for (int i = 0; i < 32; ++i)
		positions.push_back(i * (g_quarter / 32));
	const std::vector<uint64_t> ids = f.notes(positions, {{"probability", 0.5}});
	constexpr int64_t lap = 24000; // a quarter at 120 bpm and 48 kHz
	f.call("transport.set", {{"left", 0}, {"right", lap}, {"cycle", true}});
	f.call("transport.locate", {{"position", 0}});
	f.call("midi.capture", {{"start", true}});
	const auto chordSets = [&f]
	{
		const int64_t base = f.call("audio.get").at("position").get<int64_t>();
		f.call("transport.play");
		f.call("audio.render", {{"frames", 3 * lap}});
		std::array<std::set<int>, 3> passes;
		const Json captured = f.call("midi.capture");
		for (const Json& message : captured.at("captured"))
		{
			const auto bytes = message.at("bytes").get<std::vector<int>>();
			if ((bytes[0] & 0xF0) != 0x90 || bytes[2] == 0)
				continue;
			const int64_t position = message.at("position").get<int64_t>() - base;
			passes.at(static_cast<size_t>(std::min<int64_t>(position / lap, 2))).insert(bytes[1]);
		}
		return passes;
	};
	const std::array<std::set<int>, 3> first = chordSets();
	for (const std::set<int>& pass : first)
	{
		CHECK(!pass.empty());
		CHECK(pass.size() < positions.size());
	}
	CHECK((first[0] != first[1] || first[1] != first[2]));
	// Stopping and starting again draws the same passes.
	f.call("transport.stop");
	f.call("transport.locate", {{"position", 0}});
	f.call("midi.capture", {{"start", true}});
	CHECK((chordSets() == first));

	// Velocity variance draws a new velocity on each pass too.
	Json fixed = Json::array();
	for (const uint64_t id : ids)
		fixed.push_back({{"id", id}, {"probability", 1.0}, {"velocityVariance", 0.5}});
	f.call("note.set", {{"part", f.part}, {"notes", fixed}});
	f.call("transport.stop");
	f.call("transport.locate", {{"position", 0}});
	f.call("midi.capture", {{"start", true}});
	const int64_t base = f.call("audio.get").at("position").get<int64_t>();
	f.call("transport.play");
	f.call("audio.render", {{"frames", 3 * lap}});
	std::array<std::set<int>, 3> velocities;
	const Json captured = f.call("midi.capture");
	for (const Json& message : captured.at("captured"))
	{
		const auto bytes = message.at("bytes").get<std::vector<int>>();
		if ((bytes[0] & 0xF0) != 0x90 || bytes[2] == 0)
			continue;
		const int64_t position = message.at("position").get<int64_t>() - base;
		velocities.at(static_cast<size_t>(std::min<int64_t>(position / lap, 2))).insert(bytes[2]);
	}
	for (const std::set<int>& pass : velocities)
		CHECK(!pass.empty());
	CHECK((velocities[0] != velocities[1] || velocities[1] != velocities[2]));
}

TEST_CASE("the editor views hide the Articulations lane's sound slots lane and collapse its groups", "[unit]")
{
	// #1580, reference manual pp. 1287-1288: Show/Hide Sound Slots Lane, and Collapse and Expand All Groups.
	Fixture f;
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	Json view = f.call("editor.get", {{"editor", "window"}});
	CHECK(view.at("soundSlotsLane") == true);
	CHECK(view.at("collapsedGroups") == Json::array());
	view = f.call("editor.set", {{"editor", "window"}, {"soundSlotsLane", false}, {"collapsedGroups", {2, 0, 2}}});
	CHECK(view.at("soundSlotsLane") == false);
	CHECK(view.at("collapsedGroups") == Json::array({0, 2}));
	view = f.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "articulations"}}}}});
	CHECK(view.at("soundSlotsLane") == false);
	CHECK(view.at("collapsedGroups") == Json::array({0, 2}));
	CHECK_THAT(
		f.fails("editor.set", {{"editor", "window"}, {"collapsedGroups", {-1}}}), ContainsSubstring("collapsedGroups"));
}

TEST_CASE("the editor views have controller lanes, a controller selection and Auto Select Controllers", "[unit]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.notes({0, g_quarter});
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	Json view = f.call("editor.get", {{"editor", "window"}});
	CHECK(view.at("lanes") == Json::array({{{"type", "velocity"}, {"number", 0}}}));
	CHECK(view.at("showLanes") == true);
	CHECK(view.at("lanesHeight") == 0); // the stylesheet's
	CHECK(view.at("autoSelectControllers") == false);
	CHECK(view.at("controllerSelection") == Json::array());

	view = f.call("editor.set",
		{{"editor", "window"},
			{"lanes", {{{"type", "controller"}, {"number", 1}}, {{"type", "pitchBend"}}, {{"type", "probability"}}}},
			{"showLanes", false}, {"lanesHeight", 300}});
	CHECK(view.at("lanes").size() == 3);
	CHECK(view.at("lanesHeight") == 300); // the divider's (p. 1158)
	CHECK(view.at("lanes").at(1) == Json{{"type", "pitchBend"}, {"number", 0}});
	CHECK(view.at("showLanes") == false);
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "text"}}}}}),
		ContainsSubstring("lanes[0].type"));
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 128}}}}}),
		ContainsSubstring("lanes[0].number"));
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"lanesHeight", -1}}), ContainsSubstring("lanesHeight"));

	// Controllers can be selected; with Auto Select Controllers, selecting notes selects the controllers in their
	// range (p. 1188).
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 1}, {"value", 0.5}},
					{{"position", g_sixteenth / 2}, {"type", "pitchBend"}, {"value", 0.5}},
					{{"position", g_quarter / 2}, {"number", 1}, {"value", 0.5}}}}});
	const uint64_t c0 = added.at("controllers").at(0).at("id").get<uint64_t>();
	const uint64_t c1 = added.at("controllers").at(1).at("id").get<uint64_t>();
	const uint64_t c2 = added.at("controllers").at(2).at("id").get<uint64_t>();
	view =
		f.call("editor.set", {{"editor", "window"}, {"controllerSelection", {{{"part", f.part}, {"controller", c2}}}}});
	CHECK(view.at("controllerSelection") == Json::array({{{"part", f.part}, {"controller", c2}}}));
	CHECK_THAT(f.fails("editor.set",
				   {{"editor", "window"}, {"controllerSelection", {{{"part", f.part}, {"controller", 999999}}}}}),
		ContainsSubstring("no controller"));
	view = f.call("editor.set",
		{{"editor", "window"}, {"autoSelectControllers", true}, {"selection", {{{"part", f.part}, {"note", ids[0]}}}}});
	CHECK(view.at("controllerSelection") ==
		Json::array({{{"part", f.part}, {"controller", c0}}, {{"part", f.part}, {"controller", c1}}}));
	// Removed controllers leave the selection.
	f.call("controller.remove", {{"part", f.part}, {"controllers", {c0}}});
	view = f.call("editor.get", {{"editor", "window"}});
	CHECK(view.at("controllerSelection") == Json::array({{{"part", f.part}, {"controller", c1}}}));
	// Closing the editor clears it.
	view = f.call("editor.close", {{"editor", "window"}});
	CHECK(view.at("controllerSelection") == Json::array());
}

TEST_CASE("the lane context menu's cut, copy, paste and paste at origin move controller events", "[unit]")
{
	Fixture f;
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.25}, {"channel", 3}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.5}, {"channel", 3}},
					{{"position", 2 * g_quarter}, {"number", 7}, {"value", 0.75}, {"channel", 3}},
					{{"position", g_quarter}, {"number", 1}, {"value", 0.9}, {"channel", 3}}}}});
	std::vector<uint64_t> sevens;
	for (const Json& event : f.controllers())
		if (event.at("number") == 7)
			sevens.push_back(event.at("id").get<uint64_t>());
	REQUIRE(sevens.size() == 3);
	const Json lane = {{"type", "controller"}, {"number", 7}};

	// Nothing on the clipboard yet.
	CHECK_THAT(f.fails("controller.paste", {{"part", f.part}, {"lane", lane}}),
		ContainsSubstring("nothing on the lane clipboard"));
	// Copy changes nothing in the project; cut removes the events, and one undo step puts them back.
	CHECK(
		f.call("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", sevens}}}}}).at("controllers") == 3);
	CHECK(f.controllers().size() == 4);
	CHECK(f.call("controller.cut", {{"copies", {{{"part", f.part}, {"controllers", sevens}}}}}).at("removed").size() ==
		3);
	CHECK(f.controllers().size() == 1);
	f.call("history.undo");
	CHECK(f.controllers().size() == 4);
	CHECK_THAT(f.fails("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", {999999}}}}}}),
		ContainsSubstring("no controller"));
	CHECK_THAT(f.fails("controller.cut", {{"copies", {{{"part", f.part}, {"controllers", Json::array()}}}}}),
		ContainsSubstring("must not be empty"));
	CHECK_THAT(f.fails("controller.cut", {{"copies", Json::array()}}), ContainsSubstring("must not be empty"));

	// Paste at Origin lands the cut events where they were, with their values and channel, as new events.
	f.call("controller.cut", {{"copies", {{{"part", f.part}, {"controllers", sevens}}}}});
	const Json origin = f.call("controller.paste", {{"part", f.part}, {"lane", lane}, {"origin", true}});
	REQUIRE(origin.at("controllers").size() == 3);
	std::vector<std::pair<int64_t, double>> pastedEvents;
	for (const Json& event : origin.at("controllers"))
	{
		CHECK(event.at("type") == "controller");
		CHECK(event.at("number") == 7);
		CHECK(event.at("channel") == 3);
		pastedEvents.emplace_back(event.at("position").get<int64_t>(), event.at("value").get<double>());
	}
	std::sort(pastedEvents.begin(), pastedEvents.end());
	REQUIRE(pastedEvents.size() == 3);
	CHECK(pastedEvents[0].first == 0);
	CHECK(pastedEvents[0].second == Approx(0.25).margin(1e-6));
	CHECK(pastedEvents[1].first == g_quarter);
	CHECK(pastedEvents[1].second == Approx(0.5).margin(1e-6));
	CHECK(pastedEvents[2].first == 2 * g_quarter);
	CHECK(pastedEvents[2].second == Approx(0.75).margin(1e-6));
	CHECK(origin.at("removed").empty());
	// One undo step takes the pasted events out again.
	f.call("history.undo");
	CHECK(f.controllers().size() == 1);

	// Paste lands the first copied event at position, the others keep their distance from it.
	const Json at = f.call("controller.paste", {{"part", f.part}, {"lane", lane}, {"position", g_quarter / 2}});
	REQUIRE(at.at("controllers").size() == 3);
	std::vector<int64_t> positions;
	for (const Json& event : at.at("controllers"))
		positions.push_back(event.at("position").get<int64_t>());
	std::sort(positions.begin(), positions.end());
	CHECK(positions ==
		std::vector<int64_t>{(g_quarter / 2), (g_quarter + (g_quarter / 2)), ((2 * g_quarter) + (g_quarter / 2))});
	// The lane's events in the pasted span are replaced: the CC1 event at g_quarter is not on this lane, so it stays.
	CHECK(at.at("removed").empty());
	CHECK(f.controllers().size() == 4);

	// Data copies between different CC lanes (p. 1160): the number changes, positions and values stay.
	const Json between = f.call(
		"controller.paste", {{"part", f.part}, {"lane", {{"type", "controller"}, {"number", 1}}}, {"origin", true}});
	REQUIRE(between.at("controllers").size() == 3);
	CHECK(between.at("removed").size() == 1); // the CC1 event at g_quarter
	for (const Json& event : between.at("controllers"))
	{
		CHECK(event.at("number") == 1);
		CHECK(event.at("channel") == 3);
	}
	// A channel on the lane goes onto the pasted events instead.
	const Json channeled = f.call("controller.paste",
		{{"part", f.part}, {"lane", {{"type", "controller"}, {"number", 7}, {"channel", 5}}}, {"origin", true}});
	for (const Json& event : channeled.at("controllers"))
		CHECK(event.at("channel") == 5);

	// Onto a pitchbend lane the values stay 0-1; onto a program lane the value over 127 is the program.
	f.call("controller.paste",
		{{"part", f.part}, {"lane", {{"type", "pitchBend"}}}, {"position", g_quarter}, {"origin", true}});
	// origin with position: origin wins.
	std::vector<Json> bends;
	for (const Json& event : f.controllers())
		if (event.at("type") == "pitchBend")
			bends.push_back(event);
	REQUIRE(bends.size() == 3);
	CHECK(bends[0].at("position") == 0);
	CHECK(bends[0].at("value").get<double>() == Approx(0.25).margin(1e-6));
	const Json programs = f.call(
		"controller.paste", {{"part", f.part}, {"lane", {{"type", "program"}}}, {"position", 0}, {"origin", true}});
	std::vector<int> numbers;
	for (const Json& event : programs.at("controllers"))
		numbers.push_back(event.at("number").get<int>());
	std::sort(numbers.begin(), numbers.end());
	CHECK(numbers == std::vector<int>{32, 64, 95}); // 0.25, 0.5 and 0.75 of 127

	// Refuses a lane of a note property, events that would land outside the part, and SysEx events.
	CHECK_THAT(f.fails("controller.paste", {{"part", f.part}, {"lane", {{"type", "velocity"}}}, {"origin", true}}),
		ContainsSubstring("controller lane type"));
	CHECK_THAT(f.fails("controller.paste", {{"part", f.part}, {"lane", lane}, {"position", g_bar - g_sixteenth}}),
		ContainsSubstring("outside the part"));
	f.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 0}, {"type", "sysEx"}, {"data", {0xF0, 0x7E, 0xF7}}}}}});
	uint64_t sysex = 0;
	for (const Json& event : f.controllers())
		if (event.at("type") == "sysEx")
			sysex = event.at("id").get<uint64_t>();
	REQUIRE(sysex != 0);
	f.call("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", {sysex}}}}}});
	CHECK_THAT(
		f.fails("controller.paste", {{"part", f.part}, {"lane", lane}, {"origin", true}}), ContainsSubstring("SysEx"));
}

TEST_CASE("controller.paste without a part pastes into the part at the project cursor", "[unit]")
{
	Fixture f;
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.5}},
					{{"position", g_quarter}, {"number", 7}, {"value", 1.0}}}}});
	std::vector<uint64_t> ids;
	for (const Json& event : f.controllers())
		ids.push_back(event.at("id").get<uint64_t>());
	f.call("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", ids}}}}});
	// The cursor is at 0: the first event lands there, in the part that has the cursor.
	const Json pasted = f.call("controller.paste", {{"lane", {{"type", "controller"}, {"number", 7}}}});
	REQUIRE(pasted.at("controllers").size() == 2);
	CHECK(pasted.at("controllers").at(0).at("position") == 0);
	CHECK(pasted.at("controllers").at(1).at("position") == g_quarter);
	// The cursor outside every part refuses.
	f.call("transport.locate", {{"position", 100 * g_bar * 48000}}); // samples, far past the part
	CHECK_THAT(f.fails("controller.paste", {{"lane", {{"type", "controller"}, {"number", 7}}}}),
		ContainsSubstring("no MIDI part at the project cursor"));
}

TEST_CASE("controller.paste makes modulation of copied notes", "[unit]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.notes({0, g_quarter, 2 * g_quarter});
	f.call("note.set",
		{{"part", f.part},
			{"notes",
				{{{"id", ids[0]}, {"velocity", 0.25}}, {{"id", ids[1]}, {"velocity", 0.5}},
					{{"id", ids[2]}, {"velocity", 1.0}}}}});
	// note.copy puts the notes on the lane clipboard, as copying them in an editor does (p. 1180).
	CHECK(f.call("note.copy", {{"copies", {{{"part", f.part}, {"notes", ids}}}}}).at("notes") == 3);
	CHECK(f.controllers().empty());
	const Json pasted = f.call(
		"controller.paste", {{"part", f.part}, {"lane", {{"type", "controller"}, {"number", 1}}}, {"origin", true}});
	REQUIRE(pasted.at("controllers").size() == 3);
	std::vector<std::pair<int64_t, double>> events;
	for (const Json& event : pasted.at("controllers"))
	{
		CHECK(event.at("type") == "controller");
		CHECK(event.at("number") == 1);
		events.emplace_back(event.at("position").get<int64_t>(), event.at("value").get<double>());
	}
	std::sort(events.begin(), events.end());
	CHECK(events[0].first == 0);
	CHECK(events[0].second == Approx(0.25).margin(1e-4)); // velocities are 16-bit
	CHECK(events[1].first == g_quarter);
	CHECK(events[1].second == Approx(0.5).margin(1e-4));
	CHECK(events[2].first == 2 * g_quarter);
	CHECK(events[2].second == Approx(1.0).margin(1e-6));
	// One undo step takes them out again.
	f.call("history.undo");
	CHECK(f.controllers().empty());

	// At a position, the first note's event lands there; onto another part, at its own position there.
	f.call("note.copy", {{"copies", {{{"part", f.part}, {"notes", {ids[0], ids[1]}}}}}});
	const uint64_t other = f.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	const Json elsewhere = f.call("controller.paste",
		{{"part", other}, {"lane", {{"type", "controller"}, {"number", 11}}}, {"position", g_bar + g_quarter}});
	REQUIRE(elsewhere.at("controllers").size() == 2);
	CHECK(elsewhere.at("controllers").at(0).at("position") == g_quarter); // g_bar + g_quarter, in the part
	CHECK(elsewhere.at("controllers").at(1).at("position") == 2 * g_quarter);
	for (const Json& event : elsewhere.at("controllers"))
		CHECK(event.at("number") == 11);

	// range.copy's notes are on the lane clipboard too.
	f.call("range.copy", {{"events", {f.part}}});
	CHECK_THAT(f.fails("controller.paste", {{"part", f.part}, {"lane", {{"type", "velocity"}}}, {"origin", true}}),
		ContainsSubstring("controller lane type"));
	const Json fromRange =
		f.call("controller.paste", {{"part", f.part}, {"lane", {{"type", "channelPressure"}}}, {"origin", true}});
	CHECK(fromRange.at("controllers").size() == 3); // every note of the copied part
	CHECK_THAT(
		f.fails("note.copy", {{"copies", {{{"part", f.part}, {"notes", {999999}}}}}}), ContainsSubstring("no note"));
}

TEST_CASE("cut and copy take the events of several parts in one command, and paste brings them all back", "[unit]")
{
	Fixture f;
	// Two parts on the same track, both from the project start, each with CC 7 events.
	const uint64_t other = f.call("midiPart.add", {{"track", f.track}, {"position", 0}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	const auto eventsOf = [](Fixture& fixture, uint64_t part)
	{
		const Json project = fixture.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				return each.at("controllers");
		return Json::array();
	};
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.25}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.5}}}}});
	f.call("controller.add",
		{{"part", other},
			{"controllers",
				{{{"position", 2 * g_quarter}, {"number", 7}, {"value", 0.75}},
					{{"position", 3 * g_quarter}, {"number", 7}, {"value", 1.0}}}}});
	Json idsA = Json::array();
	for (const Json& event : eventsOf(f, f.part))
		idsA.push_back(event.at("id"));
	Json idsB = Json::array();
	for (const Json& event : eventsOf(f, other))
		idsB.push_back(event.at("id"));

	// One cut of both parts' events: both parts lose them, one undo step, and the clipboard keeps them all.
	const Json cut = f.call("controller.cut",
		{{"copies", {{{"part", f.part}, {"controllers", idsA}}, {{"part", other}, {"controllers", idsB}}}}});
	CHECK(cut.at("removed").size() == 4);
	CHECK(eventsOf(f, f.part).empty());
	CHECK(eventsOf(f, other).empty());
	f.call("history.undo");
	CHECK(eventsOf(f, f.part).size() == 2);
	CHECK(eventsOf(f, other).size() == 2);
	f.call("controller.cut",
		{{"copies", {{{"part", f.part}, {"controllers", idsA}}, {{"part", other}, {"controllers", idsB}}}}});

	// Paste at Origin into the first part brings back both parts' events, not just the last part's.
	const Json pasted = f.call(
		"controller.paste", {{"part", f.part}, {"lane", {{"type", "controller"}, {"number", 7}}}, {"origin", true}});
	REQUIRE(pasted.at("controllers").size() == 4);
	std::vector<int64_t> positions;
	for (const Json& event : pasted.at("controllers"))
		positions.push_back(event.at("position").get<int64_t>());
	std::sort(positions.begin(), positions.end());
	CHECK(positions == std::vector<int64_t>{0, g_quarter, 2 * g_quarter, 3 * g_quarter});
	CHECK(eventsOf(f, other).empty()); // they all landed in the paste's part
}

TEST_CASE("the lane clipboard keeps project positions: paste at origin after the source part moved or went", "[unit]")
{
	Fixture f;
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.25}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.5}}}}});
	std::vector<uint64_t> ids;
	for (const Json& event : f.controllers())
		ids.push_back(event.at("id").get<uint64_t>());
	f.call("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", ids}}}}});
	// Another part at the project start to paste into, long enough for events copied from a part a bar on.
	const uint64_t other = f.call("midiPart.add", {{"track", f.track}, {"position", 0}, {"length", 2 * g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	const Json lane = {{"type", "controller"}, {"number", 7}};

	// The source part moved a bar on: Paste at Origin still lands the events where they were copied from, not
	// where the part is now.
	f.call("event.move", {{"events", {f.part}}, {"ticks", g_bar}});
	const Json moved = f.call("controller.paste", {{"part", other}, {"lane", lane}, {"origin", true}});
	REQUIRE(moved.at("controllers").size() == 2);
	std::vector<int64_t> positions;
	for (const Json& event : moved.at("controllers"))
		positions.push_back(event.at("position").get<int64_t>());
	std::sort(positions.begin(), positions.end());
	CHECK(positions == std::vector<int64_t>{0, g_quarter});
	f.call("history.undo"); // the paste

	// The source part removed: the paste still works, into another part, instead of failing on the gone part.
	// The part is a bar on now, so this copy keeps the events' project positions a bar on.
	f.call("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", ids}}}}});
	f.call("event.remove", {{"events", {f.part}}});
	const Json gone = f.call("controller.paste", {{"part", other}, {"lane", lane}, {"origin", true}});
	REQUIRE(gone.at("controllers").size() == 2);
	CHECK(gone.at("controllers").at(0).at("position") == g_bar);
	CHECK(gone.at("controllers").at(1).at("position") == g_bar + g_quarter);
}

TEST_CASE("a track's pitchbend grid settings go through track.set, linked, and are refused out of range", "[unit]")
{
	Fixture f;
	const auto grid = [&f]
	{
		const Json project = f.call("project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == f.track)
				return each.at("pitchbendGrid");
		return Json();
	};
	// The defaults (p. 1175): +/- 2 semitones, linked, nothing shown, nothing snapped.
	CHECK(grid() == Json({{"show", false}, {"snap", false}, {"up", 2}, {"down", -2}, {"link", true}}));

	// Link on: a range given alone sets the other to its opposite (p. 1175).
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"show", true}, {"up", 12}}}});
	CHECK(grid().at("up") == 12);
	CHECK(grid().at("down") == -12);
	CHECK(grid().at("show") == true);

	// Link off: the ranges go their own ways.
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"link", false}, {"down", -7}}}});
	CHECK(grid().at("link") == false);
	CHECK(grid().at("down") == -7);
	CHECK(grid().at("up") == 12);
	// Link back on with both ranges given: the up range wins.
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"link", true}, {"up", 5}, {"down", -9}}}});
	CHECK(grid().at("up") == 5);
	CHECK(grid().at("down") == -5);
	// One undo step takes the grid back to the unlinked ranges.
	f.call("history.undo");
	CHECK(grid().at("up") == 12);
	CHECK(grid().at("down") == -7);
	CHECK(grid().at("link") == false);
	f.call("history.redo");
	CHECK(grid().at("up") == 5);
	CHECK(grid().at("down") == -5);

	// Activating Snap Pitchbend Events also activates Show Semitones Grid (p. 1174), unless the same command says
	// otherwise.
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"snap", true}}}});
	CHECK(grid().at("snap") == true);
	CHECK(grid().at("show") == true);
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"show", false}}}});
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"snap", false}, {"show", false}}}});
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"snap", true}, {"show", false}}}});
	CHECK(grid().at("snap") == true);
	CHECK(grid().at("show") == false);

	CHECK_THAT(f.fails("track.set", {{"track", f.track}, {"pitchbendGrid", {{"up", 0}}}}), ContainsSubstring("up"));
	CHECK_THAT(f.fails("track.set", {{"track", f.track}, {"pitchbendGrid", {{"up", 97}}}}), ContainsSubstring("up"));
	CHECK_THAT(
		f.fails("track.set", {{"track", f.track}, {"pitchbendGrid", {{"down", -97}}}}), ContainsSubstring("down"));
	// The lower range is bends down (p. 1175), -1 to -96 semitones: 0 or 1 would snap downward bends to the middle or
	// upward.
	for (const int down : {2, 1, 0})
		CHECK_THAT(f.fails("track.set", {{"track", f.track}, {"pitchbendGrid", {{"link", false}, {"down", down}}}}),
			ContainsSubstring("down"));
	// Only MIDI and instrument tracks have a grid.
	const uint64_t audio = f.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	CHECK_THAT(f.fails("track.set", {{"track", audio}, {"pitchbendGrid", {{"show", true}}}}),
		ContainsSubstring("pitchbend grid"));
}

TEST_CASE("the pitchbend grid settings are saved with the project", "[integration]")
{
	const test::TempDir dir;
	Fixture f;
	f.call("track.set",
		{{"track", f.track},
			{"pitchbendGrid", {{"show", true}, {"snap", true}, {"up", 12}, {"down", -5}, {"link", false}}}});
	const std::string file = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	const Json project = f.call("project.get");
	for (const Json& each : project.at("tracks"))
		if (each.at("id") == f.track)
		{
			CHECK(each.at("pitchbendGrid") ==
				Json({{"show", true}, {"snap", true}, {"up", 12}, {"down", -5}, {"link", false}}));
			return;
		}
	FAIL("no track " << f.track << " in the loaded project");
}

TEST_CASE("Snap Pitchbend Events snaps pitchbend events to the track's semitones grid", "[unit]")
{
	Fixture f;
	// The grid's math (pp. 1173-1176): a value 0-1 as semitones, +/- 2 by default, and back.
	const engine::PitchbendGrid grid{true, true, 2, -2, true};
	CHECK(engine::midi::pitchbendSemitones(grid, 0.5) == Approx(0.0));
	CHECK(engine::midi::pitchbendSemitones(grid, 1.0) == Approx(2.0));
	CHECK(engine::midi::pitchbendSemitones(grid, 0.0) == Approx(-2.0));
	CHECK(engine::midi::pitchbendValueAtSemitone(grid, 1.0) == Approx(0.75));
	CHECK(engine::midi::pitchbendValueAtSemitone(grid, -1.0) == Approx(0.25));
	CHECK(engine::midi::pitchbendSnap(grid, 0.7) == Approx(0.75)); // 0.8 semitones up, nearest line +1
	CHECK(engine::midi::pitchbendSnap(grid, 0.6) == Approx(0.5));  // 0.4 semitones, nearest line 0
	CHECK(engine::midi::pitchbendSnap(grid, 0.3) == Approx(0.25)); // -0.8 semitones, nearest line -1
	CHECK(engine::midi::pitchbendSnap(grid, 0.9) == Approx(1.0));  // 1.6 semitones, nearest line +2
	const engine::PitchbendGrid off{true, false, 2, -2, true};
	CHECK(engine::midi::pitchbendSnap(off, 0.7) == Approx(0.7)); // snap off: unchanged

	// Off by default: an added event keeps its value.
	const Json plain = f.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 0}, {"type", "pitchBend"}, {"value", 0.7}}}}});
	const uint64_t id = plain.at("controllers").at(0).at("id").get<uint64_t>();
	CHECK(plain.at("controllers").at(0).at("value").get<double>() == Approx(0.7).margin(1e-6));

	// On: controller.set and controller.add snap to the nearest semitone line.
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"snap", true}}}}); // +/- 2, show on too
	const auto valueOf = [&f](uint64_t event)
	{
		for (const Json& each : f.controllers())
			if (each.at("id") == event)
				return each.at("value").get<double>();
		return -1.0;
	};
	// Only a new value snaps: a change of position alone, as a list editor nudge makes, keeps the value off the grid.
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"position", g_sixteenth / 2}}}}});
	CHECK(valueOf(id) == Approx(0.7).margin(1e-6));
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"value", 0.7}}}}});
	CHECK(valueOf(id) == Approx(0.75).margin(1e-6));
	// An event made a pitchbend one snaps too, with or without a new value: channel pressure 0.3 becomes -1 semitone.
	const Json pressure = f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", g_sixteenth / 4}, {"type", "channelPressure"}, {"value", 0.3}}}}});
	const uint64_t made = pressure.at("controllers").at(0).at("id").get<uint64_t>();
	CHECK(valueOf(made) == Approx(0.3).margin(1e-6));
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", made}, {"type", "pitchBend"}}}}});
	CHECK(valueOf(made) == Approx(0.25).margin(1e-6));
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", g_sixteenth}, {"type", "pitchBend"}, {"value", 0.6}},
					{{"position", 2 * g_sixteenth}, {"type", "pitchBend"}, {"value", 0.3}},
					{{"position", 3 * g_sixteenth}, {"type", "pitchBend"}, {"value", 0.9}},
					{{"position", 4 * g_sixteenth}, {"type", "controller"}, {"number", 7}, {"value", 0.7}}}}});
	REQUIRE(added.at("controllers").size() == 4);
	CHECK(added.at("controllers").at(0).at("value").get<double>() == Approx(0.5).margin(1e-6));
	CHECK(added.at("controllers").at(1).at("value").get<double>() == Approx(0.25).margin(1e-6));
	CHECK(added.at("controllers").at(2).at("value").get<double>() == Approx(1.0).margin(1e-6));
	// A controller event of another type doesn't snap.
	CHECK(added.at("controllers").at(3).at("value").get<double>() == Approx(0.7).margin(1e-6));

	// controller.line snaps its events: 0.1 to 0.9 over a quarter, an event every sixteenth.
	const Json lane = {{"type", "pitchBend"}};
	f.call("controller.line",
		{{"part", f.part}, {"lane", lane}, {"mode", "line"}, {"from", {{"position", 0}, {"value", 0.1}}},
			{"to", {{"position", g_quarter}, {"value", 0.9}}}, {"density", g_sixteenth}});
	std::vector<Json> bends;
	for (const Json& event : f.controllers())
		if (event.at("type") == "pitchBend")
			bends.push_back(event);
	REQUIRE(bends.size() == 5); // the line replaced the pitchbend events in its range, the CC one stays
	const std::vector<double> expected{0.0, 0.25, 0.5, 0.75, 1.0};
	for (size_t i = 0; i < bends.size(); ++i)
	{
		CHECK(bends[i].at("position").get<int64_t>() == static_cast<int64_t>(i) * g_sixteenth);
		CHECK(bends[i].at("value").get<double>() == Approx(expected[i]).margin(1e-6));
	}

	// Snap Pitchbend Events is not effective in the controller event editor (p. 1174): controller.transform moves a
	// value off the grid.
	uint64_t middle = 0;
	for (const Json& event : bends)
		if (event.at("position") == 2 * g_sixteenth)
			middle = event.at("id").get<uint64_t>();
	f.call("controller.transform",
		{{"part", f.part}, {"controllers", Json::array({middle})}, {"mode", "moveVertical"}, {"from", 0},
			{"to", g_quarter}, {"delta", 0.01}});
	for (const Json& event : f.controllers())
		if (event.at("id") == middle)
			CHECK(event.at("value").get<double>() == Approx(0.51).margin(1e-6));

	// Asymmetric ranges, unlinked: 0.9 is 9.6 semitones up over 12, nearest line +10; 0.1 is -1.6 over 2, line -2.
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"link", false}, {"up", 12}, {"down", -2}}}});
	const Json wide = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 5 * g_sixteenth}, {"type", "pitchBend"}, {"value", 0.9}},
					{{"position", 6 * g_sixteenth}, {"type", "pitchBend"}, {"value", 0.1}}}}});
	CHECK(wide.at("controllers").at(0).at("value").get<double>() == Approx(0.5 + (10.0 / 24.0)).margin(1e-6));
	CHECK(wide.at("controllers").at(1).at("value").get<double>() == Approx(0.0).margin(1e-6));

	// Off again: values stay as given.
	f.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"snap", false}}}});
	const Json loose = f.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 7 * g_sixteenth}, {"type", "pitchBend"}, {"value", 0.7}}}}});
	CHECK(loose.at("controllers").at(0).at("value").get<double>() == Approx(0.7).margin(1e-6));
}

namespace
{
	Json dynamicsAt(int64_t position, const std::string& symbol)
	{
		return {{"position", position}, {"type", "dynamics"}, {"dynamics", symbol}};
	}

	// The rendered control changes of a number, by position: their position and MIDI 1.0 value.
	std::vector<std::pair<int64_t, int>> renderedControls(Fixture& f, int number)
	{
		std::vector<std::pair<int64_t, int>> events;
		for (const engine::RenderController& controller : f.renderedControllers())
			if (controller.type == engine::ControllerType::Control && controller.number == number)
				events.emplace_back(
					controller.position, static_cast<int>(engine::midi::controllerToMidi1(controller.value)));
		std::sort(events.begin(), events.end());
		return events;
	}

	double share(const engine::RenderNote& note)
	{
		return note.velocity / engine::g_maxVelocity;
	}
}

TEST_CASE("dynamics events are symbols of a part, checked, changed and saved with the project", "[integration]")
{
	// #737, reference manual pp. 1177-1178.
	const test::TempDir dir;
	Fixture f;
	const Json added = f.call("controller.add", {{"part", f.part}, {"controllers", {dynamicsAt(g_quarter, "mf")}}});
	const Json event = added.at("controllers").at(0);
	CHECK(event.at("dynamics") == "mf");
	CHECK_FALSE(event.contains("channel"));
	CHECK_FALSE(event.contains("value"));

	const uint64_t id = event.at("id").get<uint64_t>();
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"dynamics", "ffff"}}}}});
	CHECK(f.controllers().at(0).at("dynamics") == "ffff");
	CHECK_THAT(f.fails("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"dynamics", "sfz"}}}}}),
		ContainsSubstring("no dynamics symbol sfz"));
	CHECK_THAT(f.fails("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"value", 0.5}}}}}),
		ContainsSubstring("value"));
	CHECK_THAT(
		f.fails("controller.add", {{"part", f.part}, {"controllers", {{{"position", 0}, {"type", "dynamics"}}}}}),
		ContainsSubstring("dynamics is required"));

	f.call("track.set",
		{{"track", f.track},
			{"dynamicsMapping",
				{{"active", true}, {"sendVolume", "cc7"}, {"sendController", 1},
					{"levels", {{"ffff", {{"velocity", 150}}}}}}}});
	const Json before = f.call("project.get");
	const std::string file = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	const Json after = f.call("project.get");
	CHECK(after.at("midiParts").at(0).at("controllers").at(0).at("dynamics") == "ffff");
	CHECK(after.at("tracks").at(0).at("dynamicsMapping") == before.at("tracks").at(0).at("dynamicsMapping"));
}

TEST_CASE("a track's dynamics mapping goes through track.set and is refused out of range", "[unit]")
{
	// #737, reference manual pp. 1178-1179.
	Fixture f;
	const auto mapping = [&f] { return f.call("project.get").at("tracks").at(0).at("dynamicsMapping"); };
	const auto set = [&f](Json changes)
	{ f.call("track.set", {{"track", f.track}, {"dynamicsMapping", std::move(changes)}}); };
	const auto refused = [&f](Json changes)
	{ return f.fails("track.set", {{"track", f.track}, {"dynamicsMapping", std::move(changes)}}); };

	const Json initial = mapping();
	CHECK(initial.at("active") == false);
	CHECK(initial.at("changeVelocities") == true);
	CHECK(initial.at("sendVolume") == "off");
	CHECK(initial.at("sendController") == -1);
	CHECK(initial.at("levels") == f.call("dynamics.levels").at("levels"));

	set({{"sendController", 2}, {"levels", {{"p", {{"velocity", 60}, {"controller", 9}}}}}});
	CHECK(mapping().at("sendController") == 2);
	CHECK(mapping().at("levels").at("p").at("velocity") == 60);
	CHECK(mapping().at("levels").at("p").at("controller") == 9);
	CHECK(mapping().at("levels").at("p").at("volume") == initial.at("levels").at("p").at("volume"));
	CHECK(mapping().at("levels").at("f") == initial.at("levels").at("f"));
	f.call("history.undo");
	CHECK(mapping() == initial);

	CHECK_THAT(refused({{"levels", {{"sfz", {{"velocity", 60}}}}}}), ContainsSubstring("no dynamics symbol sfz"));
	CHECK_THAT(refused({{"levels", {{"p", {{"velocity", 0}}}}}}), ContainsSubstring("velocity must be 1 to 200"));
	CHECK_THAT(refused({{"levels", {{"p", {{"volume", 128}}}}}}), ContainsSubstring("volume must be 0 to 127"));
	CHECK(mapping() == initial);
	const uint64_t audio = f.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	CHECK_THAT(f.fails("track.set", {{"track", audio}, {"dynamicsMapping", {{"active", true}}}}),
		ContainsSubstring("dynamics mapping"));

	// Initialize Dynamic Mapping (p. 1178): mf leaves the velocities; with pp-ff the extremes are as pp and ff.
	const Json whole = f.call("dynamics.levels");
	CHECK(whole.at("symbols") == Json({"pppp", "ppp", "pp", "p", "mp", "mf", "f", "ff", "fff", "ffff"}));
	CHECK(whole.at("levels").at("mf").at("velocity") == 100);
	CHECK(whole.at("levels").at("ffff").at("volume") == 127);
	CHECK(whole.at("levels").at("pppp") != whole.at("levels").at("pp"));
	const Json part = f.call("dynamics.levels", {{"range", "pp-ff"}}).at("levels");
	CHECK(part.at("pppp") == part.at("pp"));
	CHECK(part.at("ffff") == part.at("ff"));
	CHECK(part.at("ff").at("volume") == 127);
	CHECK(part.at("mf").at("velocity") == 100);
}

TEST_CASE("dynamics play through their track's active mapping: velocities, volume and a controller", "[unit]")
{
	// #737, reference manual pp. 1177-1179.
	Fixture f;
	const std::vector<uint64_t> ids = f.notes({0, g_quarter, 2 * g_quarter, 3 * g_quarter});
	const Json added = f.call("controller.add",
		{{"part", f.part}, {"controllers", {dynamicsAt(g_quarter, "p"), dynamicsAt(3 * g_quarter, "f")}}});
	const auto velocities = [&f]
	{
		std::vector<double> shares;
		for (const engine::RenderNote& note : f.played())
			shares.push_back(share(note));
		return shares;
	};
	const auto map = [&f](Json changes)
	{ f.call("track.set", {{"track", f.track}, {"dynamicsMapping", std::move(changes)}}); };
	const auto check = [&velocities](const std::vector<double>& expected)
	{
		const std::vector<double> shares = velocities();
		REQUIRE(shares.size() == expected.size());
		for (size_t i = 0; i < expected.size(); ++i)
		{
			CAPTURE(i);
			CHECK(shares[i] == Approx(expected[i]).margin(0.001));
		}
	};

	// Not active: they play nothing.
	check({0.5, 0.5, 0.5, 0.5});
	CHECK(f.renderedControllers().empty());

	// Active, a symbol holds until the next one; the notes before the first keep their velocity.
	map({{"active", true},
		{"levels",
			{{"p", {{"velocity", 50}, {"volume", 40}, {"controller", 30}}},
				{"f", {{"velocity", 150}, {"volume", 100}, {"controller", 90}}}}}});
	check({0.5, 0.25, 0.25, 0.75});
	CHECK(f.renderedControllers().empty());

	// Velocities stay within the range.
	map({{"levels", {{"f", {{"velocity", 200}}}}}});
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", ids[3]}, {"velocity", 0.9}}}}});
	check({0.5, 0.25, 0.25, 1.0});

	map({{"changeVelocities", false}, {"sendVolume", "cc11"}, {"sendController", 2}});
	check({0.5, 0.5, 0.5, 0.9});
	using Events = std::vector<std::pair<int64_t, int>>;
	const int64_t quarter = 24000; // samples at 120 BPM and 48 kHz
	CHECK(renderedControls(f, 11) == Events{{quarter, 40}, {3 * quarter, 100}});
	CHECK(renderedControls(f, 2) == Events{{quarter, 30}, {3 * quarter, 90}});
	map({{"sendVolume", "cc7"}, {"sendController", -1}});
	CHECK(renderedControls(f, 7) == Events{{quarter, 40}, {3 * quarter, 100}});
	CHECK(renderedControls(f, 11).empty());
	CHECK(renderedControls(f, 2).empty());

	// A muted symbol plays nothing: the one before it goes on.
	f.call("controller.set",
		{{"part", f.part}, {"controllers", {{{"id", added.at("controllers").at(1).at("id")}, {"muted", true}}}}});
	CHECK(renderedControls(f, 7) == Events{{quarter, 40}});
}

TEST_CASE("dynamics send their control changes on the channels of the part's notes", "[unit]")
{
	Fixture f;
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 2}},
					{{"position", 0}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}, {"channel", 5}}}}});
	f.call("controller.add", {{"part", f.part}, {"controllers", {dynamicsAt(0, "mp")}}});
	f.call("track.set", {{"track", f.track}, {"dynamicsMapping", {{"active", true}, {"sendVolume", "cc11"}}}});
	std::set<int> channels;
	for (const engine::RenderController& controller : f.renderedControllers())
		channels.insert(controller.channel);
	CHECK(channels == std::set<int>{2, 5});
}

TEST_CASE("dynamics as note volume become the volume expression of notes without one", "[unit]")
{
	// #737, p. 1179: the third choice of Send Volume.
	Fixture f;
	const std::vector<uint64_t> ids = f.notes({0, 2 * g_quarter});
	f.call("note.set",
		{{"part", f.part},
			{"notes",
				{{{"id", ids[0]}, {"length", g_quarter}},
					{{"id", ids[1]}, {"expressions", {{{"type", "volume"}, {"position", 0}, {"value", 0.3}}}}}}}});
	f.call("controller.add", {{"part", f.part}, {"controllers", {dynamicsAt(0, "p"), dynamicsAt(g_quarter / 2, "f")}}});
	f.call("track.set",
		{{"track", f.track},
			{"dynamicsMapping",
				{{"active", true}, {"sendVolume", "noteVolume"},
					{"levels", {{"p", {{"volume", 0}}}, {"f", {{"volume", 127}}}}}}}});
	std::vector<std::pair<int64_t, double>> points;
	for (const engine::RenderExpression& point : f.engine.renderSnapshots().acquire().channels.at(0).expressions)
		if (point.type == plugin::expressionId(plugin::NoteExpression::Volume))
			points.emplace_back(point.position, point.value);
	std::sort(points.begin(), points.end());
	CHECK(points == std::vector<std::pair<int64_t, double>>{{0, 0.0}, {12000, 1.0}, {48000, 0.3}});
	CHECK(f.renderedControllers().empty());
}

TEST_CASE("Merge MIDI in Loop and MIDI file export write dynamics as they play", "[integration]")
{
	const test::TempDir dir;
	Fixture f;
	f.notes({0, g_quarter});
	f.call("controller.add", {{"part", f.part}, {"controllers", {dynamicsAt(g_quarter, "p")}}});
	f.call("track.set",
		{{"track", f.track},
			{"dynamicsMapping",
				{{"active", true}, {"sendVolume", "cc11"}, {"levels", {{"p", {{"velocity", 50}, {"volume", 40}}}}}}}});
	const auto check = [](const Json& part)
	{
		REQUIRE(part.at("notes").size() == 2);
		std::vector<double> velocities;
		for (const Json& note : part.at("notes"))
			velocities.push_back(note.at("velocity").get<double>());
		std::sort(velocities.begin(), velocities.end());
		CHECK(velocities[0] == Approx(0.25).margin(0.01));
		CHECK(velocities[1] == Approx(0.5).margin(0.01));
		REQUIRE(part.at("controllers").size() == 1);
		const Json& event = part.at("controllers").at(0);
		CHECK(event.at("type") == "controller");
		CHECK(event.at("number") == 11);
		CHECK(event.at("position") == g_quarter);
		CHECK(event.at("value").get<double>() == Approx(40 / 127.0).margin(0.01));
	};
	const auto partOf = [&f](uint64_t id)
	{
		const Json project = f.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == id)
				return part;
		return Json();
	};

	const Json merged = f.call("midi.merge", {{"start", 0}, {"end", 96000}});
	check(partOf(merged.at("parts").at(0).get<uint64_t>()));
	f.call("history.undo");

	const std::string file = (dir.path() / "song.mid").u8string();
	f.call("midiFile.export", {{"path", file}});
	f.call("midiFile.import", {{"path", file}});
	const Json project = f.call("project.get");
	REQUIRE(project.at("midiParts").size() == 2);
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") != f.part)
			check(part);
}

TEST_CASE("dynamicsSteps moves a dynamics event through the list of symbols, up to its ends", "[unit]")
{
	Fixture f;
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers", {dynamicsAt(0, "fff"), {{"position", g_quarter}, {"number", 1}, {"value", 0.5}}}}});
	const Json id = added.at("controllers").at(0).at("id");
	const Json other = added.at("controllers").at(1).at("id");
	const auto step = [&f, &id](int64_t steps)
	{
		f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"dynamicsSteps", steps}}}}});
		return f.controllers().at(0).at("dynamics").get<std::string>();
	};
	CHECK(step(-2) == "f");
	CHECK(step(1) == "ff");
	CHECK(step(std::numeric_limits<int64_t>::max()) == "ffff");
	const size_t steps = f.call("history.get").at("steps").size();
	CHECK(step(1) == "ffff");
	CHECK(f.call("history.get").at("steps").size() == steps); // no change, no undo step
	CHECK(step(-100) == "pppp");
	const auto refused = [&f](const Json& change)
	{ return f.fails("controller.set", {{"part", f.part}, {"controllers", {change}}}); };
	CHECK_THAT(refused({{"id", other}, {"dynamicsSteps", 1}}), ContainsSubstring("dynamicsSteps"));
	CHECK_THAT(refused({{"id", other}, {"type", "dynamics"}, {"dynamicsSteps", 1}}), ContainsSubstring("already"));
	CHECK_THAT(refused({{"id", id}, {"dynamics", "p"}, {"dynamicsSteps", 1}}), ContainsSubstring("both"));
}

TEST_CASE("Merge MIDI in Loop maps a pattern event's dynamics and keeps expression points in order", "[unit]")
{
	Fixture f;
	const auto merged = [&f]
	{
		const Json result = f.call("midi.merge", {{"start", 0}, {"end", 96000}});
		const Json project = f.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == result.at("parts").at(0))
				return part.at("notes");
		return Json();
	};
	const auto map = [&f](const std::string& volume)
	{
		f.call("track.set",
			{{"track", f.track},
				{"dynamicsMapping",
					{{"active", true}, {"sendVolume", volume}, {"levels", {{"p", {{"velocity", 50}}}}}}}});
	};
	SECTION("a pattern event's notes")
	{
		const Json pattern = f.call("pattern.add", {{"track", f.track}}).at("pattern").at("id");
		f.call("pattern.set",
			{{"pattern", pattern}, {"length", 16},
				{"lanes", {{{"pitch", 36}, {"steps", {{{"index", 0}, {"velocity", 100}}}}}}}});
		f.call("midiPart.set", {{"part", f.part}, {"pattern", pattern}});
		REQUIRE(f.rendered().size() == 1);
		const double before = share(f.rendered().at(0));
		f.call("controller.add", {{"part", f.part}, {"controllers", {dynamicsAt(0, "p")}}});
		map("off");
		CHECK(share(f.rendered().at(0)) == Approx(before / 2).margin(0.001));
		const Json notes = merged();
		REQUIRE(notes.size() == 1);
		CHECK(notes.at(0).at("pitch") == 36);
		CHECK(notes.at(0).at("velocity").get<double>() == Approx(before / 2).margin(0.001));
	}
	SECTION("a note's expression")
	{
		const std::vector<uint64_t> ids = f.notes({0});
		const Json points = {{{"type", "pan"}, {"position", g_quarter / 4}, {"value", 0.2}},
			{{"type", "pan"}, {"position", 3 * g_quarter / 4}, {"value", 0.8}}};
		f.call("note.set",
			{{"part", f.part}, {"notes", {{{"id", ids[0]}, {"length", g_quarter}, {"expressions", points}}}}});
		f.call("controller.add",
			{{"part", f.part}, {"controllers", {dynamicsAt(0, "p"), dynamicsAt(g_quarter / 2, "f")}}});
		map("noteVolume");
		const Json notes = merged();
		REQUIRE(notes.size() == 1);
		std::vector<std::pair<int64_t, std::string>> order;
		for (const Json& point : notes.at(0).at("expressions"))
			order.emplace_back(point.at("position").get<int64_t>(), point.at("type").get<std::string>());
		CHECK(order ==
			std::vector<std::pair<int64_t, std::string>>{
				{0, "volume"}, {g_quarter / 4, "pan"}, {g_quarter / 2, "volume"}, {3 * g_quarter / 4, "pan"}});
	}
}

TEST_CASE("the SysEx and dynamics lanes paste events of their own type, and no line draws on them", "[unit]")
{
	// #737, reference manual pp. 1158, 1189.
	Fixture f;
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{dynamicsAt(0, "ff"), {{"position", 0}, {"type", "sysEx"}, {"data", {0xF0, 1, 2, 0xF7}}},
					{{"position", 0}, {"type", "controller"}, {"number", 1}, {"value", 0.5}}}}});
	const auto copy = [&](size_t index)
	{
		f.call("controller.copy",
			{{"copies", {{{"part", f.part}, {"controllers", {added.at("controllers").at(index).at("id")}}}}}});
	};
	const auto pasteOn = [&f](const std::string& type) -> Json
	{ return {{"part", f.part}, {"lane", {{"type", type}}}, {"position", g_quarter}}; };

	copy(0);
	CHECK(f.call("controller.paste", pasteOn("dynamics")).at("controllers").at(0).at("dynamics") == "ff");
	CHECK_THAT(f.fails("controller.paste", pasteOn("sysEx")), ContainsSubstring("only sysEx events"));
	CHECK_THAT(f.fails("controller.paste", pasteOn("pitchBend")), ContainsSubstring("dynamics event"));
	copy(1);
	CHECK(f.call("controller.paste", pasteOn("sysEx")).at("controllers").at(0).at("data") == Json({0xF0, 1, 2, 0xF7}));
	copy(2);
	CHECK_THAT(f.fails("controller.paste", pasteOn("dynamics")), ContainsSubstring("only dynamics events"));

	for (const char* type : {"sysEx", "dynamics"})
		CHECK_THAT(
			f.fails("controller.line",
				{{"part", f.part}, {"lane", {{"type", type}}}, {"mode", "line"},
					{"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", g_quarter}, {"value", 1.0}}}}),
			ContainsSubstring("lane types with values"));
}
