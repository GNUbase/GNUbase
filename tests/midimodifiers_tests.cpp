// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/hermode.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/modifiers.h"
#include "plugin/events.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	// 120 BPM at 48 kHz: a beat is 24000 samples.
	constexpr int64_t g_beat = 24000;
	constexpr int64_t g_beatTicks = 1720320;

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

	// A note as modifyNote plays it: its pitch and MIDI 1.0 velocity, or -1 and -1 if it doesn't play.
	std::pair<int, int> played(const midi::Modifiers& modifiers, int pitch, int velocity, uint64_t seed = 1)
	{
		auto key = static_cast<uint8_t>(pitch);
		uint16_t value = midi::velocityFromMidi1(static_cast<uint8_t>(velocity));
		if (!midi::modifyNote(modifiers, seed, key, value))
			return {-1, -1};
		return {key, midi::velocityToMidi1(value)};
	}

	// An instrument track playing the note probe, or a MIDI track, with a part of four beats from 0 holding notes on
	// every beat.
	struct ModifiedTrack
	{
		explicit ModifiedTrack(const std::string& type = "instrument") : engine(gnubase::audio::makeBackends())
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			const Json added = run(client, "track.add", {{"type", type}});
			channel = added.at("channel").at("id").get<ObjectId>();
			if (type == "instrument")
				run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
			track = added.at("track").at("id").get<ObjectId>();
			part = addPart(0);
		}

		// Adds a part of four beats at a position in ticks.
		ObjectId addPart(int64_t position)
		{
			return run(client, "midiPart.add", {{"track", track}, {"position", position}, {"length", 4 * g_beatTicks}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		}

		// Adds notes of half a beat, one on each beat from 0, with these pitches and MIDI 1.0 velocities, to the first
		// part or another one.
		void add(const std::vector<std::pair<int, int>>& notes, ObjectId to = 0)
		{
			Json list = Json::array();
			for (size_t i = 0; i < notes.size(); ++i)
				list.push_back({{"position", static_cast<int64_t>(i) * g_beatTicks}, {"length", g_beatTicks / 2},
					{"pitch", notes[i].first}, {"velocity", notes[i].second / 127.0}});
			run(client, "note.add", {{"part", to == 0 ? part : to}, {"notes", std::move(list)}});
		}

		Json modify(Json modifiers)
		{
			return run(client, "channel.set", {{"channel", channel}, {"modifiers", std::move(modifiers)}})
				.at("channel")
				.at("modifiers");
		}

		// The notes the track plays, from the render snapshot.
		std::vector<RenderNote> notes()
		{
			std::vector<RenderNote> notes;
			for (const RenderChannel& render : engine.renderSnapshots().acquire().channels)
				if (render.id == channel)
					notes = render.notes;
			return notes;
		}

		Engine engine;
		Client client{engine};
		ObjectId channel = 0;
		ObjectId track = 0;
		ObjectId part = 0;
	};

	// What midi.capture captured, each message's position before its bytes.
	std::vector<std::vector<int64_t>> captured(Client& client)
	{
		std::vector<std::vector<int64_t>> messages;
		const Json capture = run(client, "midi.capture");
		for (const Json& c : capture.at("captured"))
		{
			std::vector<int64_t> bytes = c.at("bytes").get<std::vector<int64_t>>();
			bytes.insert(bytes.begin(), c.at("position").get<int64_t>());
			messages.push_back(bytes);
		}
		return messages;
	}

	Json message(int64_t position, std::vector<int> bytes)
	{
		return Json{{"position", position}, {"bytes", std::move(bytes)}};
	}

	std::vector<int> pitches(const std::vector<RenderNote>& notes)
	{
		std::vector<int> result;
		result.reserve(notes.size());
		for (const RenderNote& note : notes)
			result.push_back(note.pitch);
		return result;
	}

	std::vector<int> velocities(const std::vector<RenderNote>& notes)
	{
		std::vector<int> result;
		result.reserve(notes.size());
		for (const RenderNote& note : notes)
			result.push_back(midi::velocityToMidi1(note.velocity));
		return result;
	}

	// The notes a part stores, as pitch and MIDI 1.0 velocity, by pitch.
	std::vector<std::pair<int, int>> stored(const Json& part)
	{
		std::vector<std::pair<int, int>> notes;
		for (const Json& note : part.at("notes"))
			notes.emplace_back(note.at("pitch").get<int>(),
				midi::velocityToMidi1(static_cast<uint16_t>(std::lround(note.at("velocity").get<double>() * 65535))));
		std::sort(notes.begin(), notes.end());
		return notes;
	}

	// Adds poly pressure events a quarter of a beat after each of these beats, for these keys.
	void press(ModifiedTrack& track, ObjectId part, const std::vector<std::pair<int64_t, int>>& keys)
	{
		Json list = Json::array();
		for (const auto& [beat, key] : keys)
			list.push_back({{"position", (beat * g_beatTicks) + (g_beatTicks / 4)}, {"type", "polyPressure"},
				{"number", key}, {"value", 0.5}});
		run(track.client, "controller.add", {{"part", part}, {"controllers", std::move(list)}});
	}

	// The keys of the poly pressure the track plays, or its MIDI sends before the modifiers get, from the render
	// snapshot, by position, then key.
	std::vector<int> pressedKeys(ModifiedTrack& track, bool pre = false, ObjectId channel = 0)
	{
		std::vector<std::pair<int64_t, int>> keys;
		for (const RenderChannel& render : track.engine.renderSnapshots().acquire().channels)
			if (render.id == (channel == 0 ? track.channel : channel))
				for (const RenderController& controller : pre ? render.preControllers : render.controllers)
					if (controller.type == ControllerType::PolyPressure)
						keys.emplace_back(controller.position, controller.number);
		std::sort(keys.begin(), keys.end());
		std::vector<int> result;
		result.reserve(keys.size());
		for (const auto& key : keys)
			result.push_back(key.second);
		return result;
	}
}

TEST_CASE("transpose moves notes by semitones; notes beyond 0 to 127 don't play", "[unit]")
{
	midi::Modifiers modifiers;
	CHECK(played(modifiers, 60, 100) == std::pair{60, 100});
	modifiers.transpose = 7;
	CHECK(played(modifiers, 60, 100) == std::pair{67, 100});
	CHECK(played(modifiers, 121, 100) == std::pair{-1, -1});
	modifiers.transpose = -12;
	CHECK(played(modifiers, 12, 100) == std::pair{0, 100});
	CHECK(played(modifiers, 11, 100) == std::pair{-1, -1});
}

TEST_CASE("velocity shift adds to velocities, which stay from 1 to 127", "[unit]")
{
	midi::Modifiers modifiers;
	modifiers.velocityShift = 10;
	CHECK(played(modifiers, 60, 100) == std::pair{60, 110});
	CHECK(played(modifiers, 60, 120) == std::pair{60, 127});
	modifiers.velocityShift = -50;
	CHECK(played(modifiers, 60, 30) == std::pair{60, 1});
}

TEST_CASE("velocity compression multiplies velocities before the shift, and the shift expands them", "[unit]")
{
	midi::Modifiers modifiers;
	modifiers.velocityCompression = {1, 2};
	CHECK(played(modifiers, 60, 100) == std::pair{60, 50});
	CHECK(played(modifiers, 60, 41) == std::pair{60, 21}); // rounded
	modifiers.velocityCompression = {3, 2};
	modifiers.velocityShift = -40;
	CHECK(played(modifiers, 60, 100) == std::pair{60, 110});
	CHECK(played(modifiers, 60, 60) == std::pair{60, 50});
	CHECK(played(modifiers, 60, 120) == std::pair{60, 127}); // the maximum stays 127
}

TEST_CASE("length compression multiplies lengths, which stay at least a tick", "[unit]")
{
	midi::Modifiers modifiers;
	CHECK(midi::modifyLength(modifiers, 1, 960) == 960);
	modifiers.lengthCompression = {3, 4};
	CHECK(midi::modifyLength(modifiers, 1, 960) == 720);
	modifiers.lengthCompression = {1, 16};
	CHECK(midi::modifyLength(modifiers, 1, 8) == 1);
	modifiers.bypass = true;
	CHECK(midi::modifyLength(modifiers, 1, 960) == 960);
}

TEST_CASE("random modifiers add a value from their minimum to their maximum, the same for the same seed", "[unit]")
{
	midi::Modifiers modifiers;
	modifiers.random[0] = {midi::RandomTarget::Pitch, -2, 2};
	modifiers.random[1] = {midi::RandomTarget::Velocity, 5, 10};
	std::set<int> keys;
	std::set<int> values;
	for (uint64_t seed = 0; seed < 200; ++seed)
	{
		const auto [key, value] = played(modifiers, 60, 100, midi::noteSeed(7, seed));
		CHECK(played(modifiers, 60, 100, midi::noteSeed(7, seed)) == std::pair{key, value});
		keys.insert(key);
		values.insert(value);
	}
	CHECK(keys == std::set<int>{58, 59, 60, 61, 62});
	CHECK(values == std::set<int>{105, 106, 107, 108, 109, 110});

	// Both generators on one target add up; positions and lengths are for the parts' notes.
	modifiers.random[1] = {midi::RandomTarget::Pitch, 12, 12};
	CHECK(played(modifiers, 60, 100).first >= 70);
	modifiers.random = {};
	modifiers.random[0] = {midi::RandomTarget::Position, -100, 100};
	modifiers.random[1] = {midi::RandomTarget::Length, 50, 50};
	CHECK(midi::randomOffset(modifiers, midi::RandomTarget::Position, 3) >= -100);
	CHECK(midi::randomOffset(modifiers, midi::RandomTarget::Position, 3) <= 100);
	CHECK(midi::modifyLength(modifiers, 3, 960) == 1010);
	CHECK(played(modifiers, 60, 100) == std::pair{60, 100});
}

TEST_CASE("ranges limit or filter velocities and pitches, in order after the other modifiers", "[unit]")
{
	midi::Modifiers modifiers;
	modifiers.range[0] = {midi::RangeTarget::VelocityLimit, 40, 90};
	CHECK(played(modifiers, 60, 20) == std::pair{60, 40});
	CHECK(played(modifiers, 60, 100) == std::pair{60, 90});
	CHECK(played(modifiers, 60, 64) == std::pair{60, 64});

	modifiers.range[0] = {midi::RangeTarget::VelocityFilter, 40, 90};
	CHECK(played(modifiers, 60, 39) == std::pair{-1, -1});
	CHECK(played(modifiers, 60, 91) == std::pair{-1, -1});
	CHECK(played(modifiers, 60, 40) == std::pair{60, 40});

	modifiers.range[0] = {midi::RangeTarget::NoteLimit, 48, 72}; // C2 to C4
	CHECK(played(modifiers, 30, 100) == std::pair{54, 100});
	CHECK(played(modifiers, 90, 100) == std::pair{66, 100});
	CHECK(played(modifiers, 60, 100) == std::pair{60, 100});

	modifiers.range[0] = {midi::RangeTarget::NoteFilter, 48, 72};
	CHECK(played(modifiers, 47, 100) == std::pair{-1, -1});
	CHECK(played(modifiers, 73, 100) == std::pair{-1, -1});
	CHECK(played(modifiers, 72, 100) == std::pair{72, 100});

	// The second range works on what the first one left; both after transposing.
	modifiers.transpose = 12;
	CHECK(played(modifiers, 61, 100) == std::pair{-1, -1});
	modifiers.range[1] = {midi::RangeTarget::VelocityLimit, 0, 50};
	CHECK(played(modifiers, 50, 100) == std::pair{62, 50});
}

TEST_CASE("bypass plays the notes as they are", "[unit]")
{
	midi::Modifiers modifiers;
	modifiers.transpose = 5;
	modifiers.velocityShift = 20;
	modifiers.range[0] = {midi::RangeTarget::NoteFilter, 0, 10};
	modifiers.random[0] = {midi::RandomTarget::Pitch, 3, 3};
	modifiers.bypass = true;
	CHECK(played(modifiers, 60, 100) == std::pair{60, 100});
	// Velocities aren't touched while no velocity modifier is on, so their 16 bits stay.
	modifiers.bypass = false;
	modifiers.range = {};
	modifiers.velocityShift = 0;
	uint8_t key = 60;
	uint16_t value = 12345;
	CHECK(midi::modifyNote(modifiers, 1, key, value));
	CHECK(key == 68);
	CHECK(value == 12345);
}

TEST_CASE("poly pressure presses the latest started note of its key and channel that sounds at its position", "[unit]")
{
	std::map<ObjectId, Note> notes;
	const auto add = [&notes](ObjectId id, int64_t position, int64_t length, int pitch, int channel)
	{
		Note note;
		note.id = id;
		note.position = position;
		note.length = length;
		note.pitch = static_cast<uint8_t>(pitch);
		note.channel = static_cast<uint8_t>(channel);
		notes[id] = note;
	};
	add(1, 0, 100, 60, 0);
	add(2, 10, 20, 60, 0); // within the first one
	add(3, 50, 10, 60, 1);
	add(4, 0, 100, 61, 0);
	const midi::PressedNotes pressed(notes, false);
	const auto at = [&pressed](int64_t position, int key, int channel) -> ObjectId
	{
		Controller pressure;
		pressure.type = ControllerType::PolyPressure;
		pressure.position = position;
		pressure.number = static_cast<uint8_t>(key);
		pressure.channel = static_cast<uint8_t>(channel);
		const Note* note = pressed.find(pressure);
		return note != nullptr ? note->id : 0;
	};
	CHECK(at(5, 60, 0) == 1);
	CHECK(at(10, 60, 0) == 2);
	CHECK(at(40, 60, 0) == 1); // the second one ended, the first sounds on
	CHECK(at(100, 60, 0) == 0);
	CHECK(at(55, 60, 1) == 3);
	CHECK(at(15, 60, 1) == 0);
	CHECK(at(15, 62, 0) == 0);
	CHECK(at(99, 61, 0) == 4);
}

TEST_CASE("channel.set changes a track's MIDI modifiers, which project.get shows and undo restores", "[integration]")
{
	ModifiedTrack track;
	const Json defaults = run(track.client, "project.get").at("channels")[0].at("modifiers");
	CHECK(defaults ==
		Json{{"bypass", false}, {"transpose", 0}, {"velocityShift", 0}, {"velocityCompression", {1, 1}},
			{"lengthCompression", {1, 1}},
			{"random",
				{{{"target", "off"}, {"minimum", 0}, {"maximum", 0}},
					{{"target", "off"}, {"minimum", 0}, {"maximum", 0}}}},
			{"range",
				{{{"target", "off"}, {"minimum", 0}, {"maximum", 127}},
					{{"target", "off"}, {"minimum", 0}, {"maximum", 127}}}},
			{"applyTuning", false}, {"useForAnalysis", false}});

	Json set = track.modify({{"transpose", 3}, {"random", {Json::object(), {{"target", "pitch"}, {"maximum", 2}}}}});
	CHECK(set.at("transpose") == 3);
	CHECK(set.at("random")[1] == Json{{"target", "pitch"}, {"minimum", 0}, {"maximum", 2}});
	// Only what it has changes.
	set = track.modify({{"velocityShift", -5}, {"range", {{{"target", "noteLimit"}, {"minimum", 36}}}}});
	CHECK(set.at("transpose") == 3);
	CHECK(set.at("velocityShift") == -5);
	CHECK(set.at("range")[0] == Json{{"target", "noteLimit"}, {"minimum", 36}, {"maximum", 127}});
	CHECK(run(track.client, "project.get").at("channels")[0].at("modifiers") == set);

	run(track.client, "history.undo");
	CHECK(run(track.client, "project.get").at("channels")[0].at("modifiers").at("velocityShift") == 0);
	run(track.client, "history.undo");
	CHECK(run(track.client, "project.get").at("channels")[0].at("modifiers") == defaults);
}

TEST_CASE("channel.set refuses MIDI modifiers out of range and on tracks without notes", "[integration]")
{
	ModifiedTrack track;
	const auto refused = [&track](Json modifiers)
	{ return reject(track.client, "channel.set", {{"channel", track.channel}, {"modifiers", std::move(modifiers)}}); };
	CHECK_THAT(refused({{"transpose", 128}}), ContainsSubstring("modifiers.transpose"));
	CHECK_THAT(refused({{"velocityShift", 1.5}}), ContainsSubstring("modifiers.velocityShift"));
	CHECK_THAT(refused({{"velocityCompression", {0, 1}}}), ContainsSubstring("from 1 to 16"));
	CHECK_THAT(refused({{"lengthCompression", {1, 17}}}), ContainsSubstring("from 1 to 16"));
	CHECK_THAT(refused({{"random", {{{"target", "tempo"}}}}}), ContainsSubstring("modifiers.random[0].target"));
	CHECK_THAT(refused({{"random", {{{"target", "pitch"}, {"minimum", 3}, {"maximum", 2}}}}}),
		ContainsSubstring("not be above"));
	CHECK_THAT(refused({{"random", {{{"target", "velocity"}, {"maximum", 128}}}}}), ContainsSubstring("-127 to 127"));
	CHECK_THAT(refused({{"random", {Json::object(), Json::object(), Json::object()}}}), ContainsSubstring("two"));
	CHECK_THAT(refused({{"range", {{{"target", "noteFilter"}, {"minimum", 80}, {"maximum", 70}}}}}),
		ContainsSubstring("not be above"));
	CHECK_THAT(refused({{"range", {{{"maximum", 128}}}}}), ContainsSubstring("0 to 127"));
	CHECK_THAT(refused(5), ContainsSubstring("modifiers must be object"));
	// Positions and lengths go up to a quarter note.
	CHECK(track.modify({{"random", {{{"target", "position"}, {"minimum", -g_beatTicks}}}}})
			  .at("random")[0]
			  .at("minimum") == -g_beatTicks);
	CHECK_THAT(refused({{"random", {{{"minimum", -g_beatTicks - 1}}}}}), ContainsSubstring("modifiers.random[0]"));
	// A target with smaller limits keeps what fits.
	CHECK(track.modify({{"random", {{{"target", "pitch"}}}}}).at("random")[0].at("minimum") == -127);

	const ObjectId audio = run(track.client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", audio}, {"modifiers", {{"transpose", 1}}}}),
		ContainsSubstring("only MIDI and instrument tracks"));
	const ObjectId midi = run(track.client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	CHECK(run(track.client, "channel.set", {{"channel", midi}, {"modifiers", {{"transpose", 1}}}})
			  .at("channel")
			  .at("modifiers")
			  .at("transpose") == 1);
}

TEST_CASE(
	"the modifiers play the part's notes transposed, shifted and compressed, without changing them", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}, {62, 40}, {64, 127}});
	CHECK(pitches(track.notes()) == std::vector<int>{60, 62, 64});

	track.modify({{"transpose", -2}, {"velocityShift", 10}});
	CHECK(pitches(track.notes()) == std::vector<int>{58, 60, 62});
	CHECK(velocities(track.notes()) == std::vector<int>{110, 50, 127});
	track.modify({{"velocityCompression", {1, 2}}});
	CHECK(velocities(track.notes()) == std::vector<int>{60, 30, 74});
	// The notes in the part stay as they are.
	const Json part = run(track.client, "project.get").at("midiParts")[0];
	CHECK(part.at("notes")[0].at("pitch") == 60);

	track.modify({{"lengthCompression", {3, 1}}});
	CHECK(track.notes()[0].end - track.notes()[0].start == g_beat * 3 / 2);
	// Notes stay within their part.
	track.add({{70, 100}, {70, 100}, {70, 100}, {70, 100}});
	CHECK(track.notes().back().start == 3 * g_beat);
	CHECK(track.notes().back().end == 4 * g_beat);

	track.modify({{"bypass", true}});
	CHECK(pitches(track.notes()) == std::vector<int>{60, 70, 62, 70, 64, 70, 70});
	CHECK(track.notes()[0].end - track.notes()[0].start == g_beat / 2);
}

TEST_CASE("random modifiers vary each note of a part, the same on every playback", "[integration]")
{
	ModifiedTrack track;
	const std::vector<std::pair<int, int>> notes(4, {60, 64});
	track.add(notes);
	track.add(notes);
	track.modify({{"random",
		{{{"target", "position"}, {"minimum", -g_beatTicks / 4}, {"maximum", g_beatTicks / 4}},
			{{"target", "length"}, {"minimum", 0}, {"maximum", g_beatTicks / 4}}}}});
	const std::vector<RenderNote> first = track.notes();
	REQUIRE(first.size() == 8);
	std::set<int64_t> starts;
	for (const RenderNote& note : first)
	{
		const int64_t beat = (note.start + (g_beat / 2)) / g_beat * g_beat;
		CHECK(note.start >= std::max<int64_t>(0, beat - (g_beat / 4)));
		CHECK(note.start <= beat + (g_beat / 4));
		const int64_t length = note.end - note.start;
		CHECK(length >= g_beat / 2);
		CHECK(length <= (g_beat / 2) + (g_beat / 4));
		starts.insert(note.start);
	}
	CHECK(starts.size() > 4); // the notes on one beat vary too

	// Another change compiles them again with the same values.
	track.modify({{"transpose", 0}});
	const std::vector<RenderNote> again = track.notes();
	for (size_t i = 0; i < first.size(); ++i)
	{
		CHECK(again[i].start == first[i].start);
		CHECK(again[i].end == first[i].end);
	}

	track.modify({{"random",
		{{{"target", "velocity"}, {"minimum", -20}, {"maximum", 20}},
			{{"target", "pitch"}, {"minimum", 0}, {"maximum", 2}}}}});
	for (const RenderNote& note : track.notes())
	{
		CHECK(note.pitch >= 60);
		CHECK(note.pitch <= 62);
		CHECK(midi::velocityToMidi1(note.velocity) >= 44);
		CHECK(midi::velocityToMidi1(note.velocity) <= 84);
	}
}

TEST_CASE("ranges filter and limit the part's notes", "[integration]")
{
	ModifiedTrack track;
	track.add({{30, 20}, {60, 64}, {90, 120}});
	track.modify({{"range", {{{"target", "noteFilter"}, {"minimum", 48}, {"maximum", 72}}}}});
	CHECK(pitches(track.notes()) == std::vector<int>{60});
	track.modify({{"range", {{{"target", "noteLimit"}}}}});
	CHECK(pitches(track.notes()) == std::vector<int>{54, 60, 66});
	track.modify({{"range", {{{"target", "velocityFilter"}, {"minimum", 21}, {"maximum", 119}}}}});
	CHECK(velocities(track.notes()) == std::vector<int>{64});
	track.modify({{"range", {{{"target", "velocityLimit"}}}}});
	CHECK(velocities(track.notes()) == std::vector<int>{21, 64, 119});
	track.modify({{"range", {{{"target", "off"}}}}});
	CHECK(pitches(track.notes()) == std::vector<int>{30, 60, 90});
}

TEST_CASE(
	"the modifiers play the notes played into a track live, each note-off where its note-on went", "[integration]")
{
	ModifiedTrack track;
	track.modify({{"transpose", 12}, {"velocityShift", -20}, {"range", {{{"target", "noteFilter"}, {"maximum", 90}}}}});
	run(track.client, "midi.capture", {{"start", true}});
	run(track.client, "midi.inject",
		{{"channel", track.channel},
			{"messages", {message(10, {0x90, 60, 100}), message(20, {0x90, 80, 100}), message(30, {0xA0, 60, 50})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	// The transpose changes while the note sounds: its note-off still goes to the note it started.
	track.modify({{"transpose", 5}});
	run(track.client, "midi.inject",
		{{"channel", track.channel}, {"messages", {message(100, {0x80, 60, 64}), message(110, {0x80, 80, 64})}}});
	run(track.client, "audio.render", {{"frames", 128}});
	// 80 + 12 is beyond the range: neither its note-on nor its note-off plays.
	CHECK(captured(track.client) ==
		std::vector<std::vector<int64_t>>{{10, 0x90, 72, 80}, {30, 0xA0, 72, 50}, {100, 0x80, 72, 64}});
}

TEST_CASE("a second note-on for a held key ends the note the first one started, if it goes elsewhere", "[integration]")
{
	ModifiedTrack track;
	track.modify({{"transpose", 12}});
	run(track.client, "midi.capture", {{"start", true}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(10, {0x90, 60, 100})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	// The same target again: as without modifiers, the second note-on goes where the first went.
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(70, {0x90, 60, 90})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	// Another target: the first one ends before the second starts, and the key's note-off ends the second.
	track.modify({{"transpose", 5}});
	run(track.client, "midi.inject",
		{{"channel", track.channel}, {"messages", {message(140, {0x90, 60, 80}), message(150, {0x80, 60, 64})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	CHECK(captured(track.client) ==
		std::vector<std::vector<int64_t>>{
			{10, 0x90, 72, 100}, {70, 0x90, 72, 90}, {140, 0x80, 72, 0}, {140, 0x90, 65, 80}, {150, 0x80, 65, 64}});

	// A note a range leaves out the second time: the first one ends, and nothing else plays for the key.
	track.modify({{"transpose", 0}, {"range", {{{"target", "velocityFilter"}, {"minimum", 50}}}}});
	run(track.client, "midi.capture", {{"start", true}});
	run(track.client, "midi.inject",
		{{"channel", track.channel},
			{"messages", {message(200, {0x90, 62, 100}), message(210, {0x90, 62, 20}), message(220, {0x80, 62, 64})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	CHECK(captured(track.client) == std::vector<std::vector<int64_t>>{{200, 0x90, 62, 100}, {210, 0x80, 62, 0}});
}

TEST_CASE("the MIDI modifiers are saved with the project", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "song.dawproject").u8string();
	ModifiedTrack track;
	const Json set = track.modify({{"bypass", true}, {"transpose", -7}, {"lengthCompression", {5, 4}},
		{"random", {{{"target", "length"}, {"minimum", -10}, {"maximum", 10}}}},
		{"range", {Json::object(), {{"target", "velocityFilter"}, {"minimum", 1}}}}});
	run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", 4}, {"velocity", -9}});
	run(track.client, "project.save", {{"path", file}});
	run(track.client, "project.new");
	run(track.client, "project.load", {{"path", file}});
	const Json project = run(track.client, "project.get");
	CHECK(project.at("channels")[0].at("modifiers") == set);
	CHECK(project.at("midiParts")[0].at("transpose") == 4);
	CHECK(project.at("midiParts")[0].at("velocity") == -9);
}

TEST_CASE("a part's transpose and velocity add to the track's modifiers, also while they are bypassed", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}, {64, 50}});
	const Json part =
		run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", 2}, {"velocity", 10}}).at("part");
	CHECK(part.at("transpose") == 2);
	CHECK(part.at("velocity") == 10);
	CHECK(pitches(track.notes()) == std::vector<int>{62, 66});
	CHECK(velocities(track.notes()) == std::vector<int>{110, 60});
	track.modify({{"transpose", 12}, {"velocityShift", -30}});
	CHECK(pitches(track.notes()) == std::vector<int>{74, 78});
	CHECK(velocities(track.notes()) == std::vector<int>{80, 30});
	track.modify({{"bypass", true}});
	CHECK(pitches(track.notes()) == std::vector<int>{62, 66});
	CHECK(velocities(track.notes()) == std::vector<int>{110, 60});

	run(track.client, "history.undo");
	run(track.client, "history.undo");
	run(track.client, "history.undo");
	CHECK(pitches(track.notes()) == std::vector<int>{60, 64});
	CHECK(run(track.client, "project.get").at("midiParts")[0].at("transpose") == 0);
	// Both halves of a split part keep them.
	run(track.client, "history.redo");
	run(track.client, "event.split", {{"events", {track.part}}, {"positions", {g_beat}}});
	const Json split = run(track.client, "project.get");
	REQUIRE(split.at("midiParts").size() == 2);
	for (const Json& half : split.at("midiParts"))
		CHECK(half.at("transpose") == 2);
	CHECK(pitches(track.notes()) == std::vector<int>{62, 66});
	CHECK_THAT(reject(track.client, "midiPart.set", {{"part", track.part}, {"transpose", 128}}),
		ContainsSubstring("transpose"));
	CHECK_THAT(reject(track.client, "midiPart.set", {{"part", track.part}, {"velocity", -128}}),
		ContainsSubstring("velocity"));
}

TEST_CASE("a note a random position moves before its part's start starts there, with its length", "[integration]")
{
	ModifiedTrack track;
	const ObjectId later = track.addPart(4 * g_beatTicks);
	track.add({{60, 100}, {62, 100}}, later);
	track.modify(
		{{"random", {{{"target", "position"}, {"minimum", -g_beatTicks / 4}, {"maximum", -g_beatTicks / 4}}}}});
	const std::vector<RenderNote> notes = track.notes();
	REQUIRE(notes.size() == 2);
	CHECK(notes[0].start == 4 * g_beat);
	CHECK(notes[0].end == (4 * g_beat) + (g_beat / 2));
	CHECK(notes[1].start == (5 * g_beat) - (g_beat / 4));
	CHECK(notes[1].end == (5 * g_beat) + (g_beat / 4));
}

TEST_CASE("glued MIDI parts keep the sound of each part's transpose and velocity in their notes", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}});
	const ObjectId second = track.addPart(4 * g_beatTicks);
	track.add({{64, 50}, {70, 120}}, second);
	run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", 2}, {"velocity", 10}});
	run(track.client, "midiPart.set", {{"part", second}, {"transpose", -3}, {"velocity", -20}});
	track.modify({{"transpose", 1}});
	CHECK(pitches(track.notes()) == std::vector<int>{63, 62, 68});
	CHECK(velocities(track.notes()) == std::vector<int>{110, 30, 100});

	run(track.client, "event.glue", {{"events", {second, track.part}}});
	const Json project = run(track.client, "project.get");
	REQUIRE(project.at("midiParts").size() == 1);
	const Json& glued = project.at("midiParts")[0];
	CHECK(glued.at("transpose") == 2);
	CHECK(glued.at("velocity") == 10);
	// The second part's notes have the differences to the first part's values written into them.
	CHECK(stored(glued) == std::vector<std::pair<int, int>>{{59, 20}, {60, 100}, {65, 90}});
	CHECK(pitches(track.notes()) == std::vector<int>{63, 62, 68});
	CHECK(velocities(track.notes()) == std::vector<int>{110, 30, 100});

	// A note the difference would move beyond 0 to 127: refused, and nothing changes.
	run(track.client, "history.undo");
	run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", -60}});
	run(track.client, "note.add",
		{{"part", second}, {"notes", {{{"position", 0}, {"length", g_beatTicks}, {"pitch", 100}, {"velocity", 0.5}}}}});
	const Json before = run(track.client, "project.get");
	CHECK_THAT(reject(track.client, "event.glue", {{"events", {track.part, second}}}), ContainsSubstring("0 to 127"));
	CHECK(run(track.client, "project.get") == before);
}

TEST_CASE("a random position doesn't pull a note the part hides beyond its end back into it", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}, {62, 100}, {64, 100}, {65, 100}});
	// Shortened to an eighth of a beat before the last note, which the part keeps but hides.
	run(track.client, "midiPart.set", {{"part", track.part}, {"length", (3 * g_beatTicks) - (g_beatTicks / 8)}});
	CHECK(pitches(track.notes()) == std::vector<int>{60, 62, 64});
	track.modify(
		{{"random", {{{"target", "position"}, {"minimum", -g_beatTicks / 4}, {"maximum", -g_beatTicks / 4}}}}});
	CHECK(pitches(track.notes()) == std::vector<int>{60, 62, 64});
}

TEST_CASE("glued notes that the velocity difference pushes beyond 1 to 127 are stored at the end", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}});
	const ObjectId louder = track.addPart(4 * g_beatTicks);
	track.add({{62, 100}, {64, 77}}, louder);
	const ObjectId softer = track.addPart(8 * g_beatTicks);
	track.add({{66, 30}, {68, 51}}, softer);
	run(track.client, "midiPart.set", {{"part", louder}, {"velocity", 50}});
	run(track.client, "midiPart.set", {{"part", softer}, {"velocity", -50}});
	CHECK(velocities(track.notes()) == std::vector<int>{100, 127, 127, 1, 1});

	run(track.client, "event.glue", {{"events", {track.part, louder, softer}}});
	const Json project = run(track.client, "project.get");
	REQUIRE(project.at("midiParts").size() == 1);
	// 150 and 127 are stored at 127, -20 and 1 at 1: a note pushed beyond the end plays at it, as before.
	CHECK(stored(project.at("midiParts")[0]) ==
		std::vector<std::pair<int, int>>{{60, 100}, {62, 127}, {64, 127}, {66, 1}, {68, 1}});
	CHECK(velocities(track.notes()) == std::vector<int>{100, 127, 127, 1, 1});
}

TEST_CASE("glued MIDI parts keep their velocities' sound with a velocity compression other than 1/1", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}});
	const ObjectId second = track.addPart(4 * g_beatTicks);
	track.add({{62, 100}, {64, 101}}, second);
	run(track.client, "midiPart.set", {{"part", second}, {"velocity", -20}});
	track.modify({{"velocityCompression", {1, 2}}});
	// 100 and 101 compressed to 50 and 51 (rounded), then 20 softer.
	CHECK(velocities(track.notes()) == std::vector<int>{50, 30, 31});

	// The difference goes in divided by the compression, so the notes play as before.
	run(track.client, "event.glue", {{"events", {track.part, second}}});
	CHECK(stored(run(track.client, "project.get").at("midiParts")[0]) ==
		std::vector<std::pair<int, int>>{{60, 100}, {62, 60}, {64, 62}});
	CHECK(velocities(track.notes()) == std::vector<int>{50, 30, 31});

	// A louder part whose note would need a stored velocity above 127: 120 plays at 60 + 30, but 180 can't be
	// stored, so it plays at 127 compressed, 64.
	run(track.client, "history.undo");
	const ObjectId louder = track.addPart(8 * g_beatTicks);
	track.add({{66, 120}}, louder);
	run(track.client, "midiPart.set", {{"part", louder}, {"velocity", 30}});
	CHECK(velocities(track.notes()) == std::vector<int>{50, 30, 31, 90});
	run(track.client, "event.glue", {{"events", {track.part, second, louder}}});
	CHECK(velocities(track.notes()) == std::vector<int>{50, 30, 31, 64});
	for (int i = 0; i < 4; ++i) // the glue, the part's velocity, its note and the part
		run(track.client, "history.undo");

	// Bypassed, the track doesn't compress: the difference goes in as it is.
	run(track.client, "history.undo");
	track.modify({{"bypass", true}});
	CHECK(velocities(track.notes()) == std::vector<int>{100, 80, 81});
	run(track.client, "event.glue", {{"events", {track.part, second}}});
	CHECK(velocities(track.notes()) == std::vector<int>{100, 80, 81});
}

TEST_CASE("poly pressure in a modified part presses the key its note plays", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}, {62, 100}});
	// On the first note's key, on a key no note holds then, and on the second note's key while it sounds and after.
	press(track, track.part, {{0, 60}, {0, 61}, {1, 62}, {2, 62}});
	CHECK(pressedKeys(track) == std::vector<int>{60, 61, 62, 62});

	// The track's and the part's transpose and a random pitch move the notes and their pressure; pressure without a
	// note moves by the transpose alone.
	run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", 2}});
	track.modify({{"transpose", 1}, {"random", {{{"target", "pitch"}, {"minimum", 5}, {"maximum", 5}}}}});
	CHECK(pitches(track.notes()) == std::vector<int>{68, 70});
	CHECK(pressedKeys(track) == std::vector<int>{64, 68, 70, 65});
	// MIDI sends before the modifiers get the notes without them, and their pressure where those play: moved by the
	// part's transpose alone.
	run(track.client, "channel.set",
		{{"channel", track.channel}, {"midiSends", {{"pre", true}, {"slots", {{{"effect", "transformer"}}}}}}});
	CHECK(pressedKeys(track, true) == std::vector<int>{62, 63, 64, 64});
	CHECK(pressedKeys(track) == std::vector<int>{64, 68, 70, 65});
	// They get the part's other controllers from the same list, a CC among them.
	run(track.client, "controller.add",
		{{"part", track.part},
			{"controllers", {{{"position", g_beatTicks}, {"type", "controller"}, {"number", 7}, {"value", 0.5}}}}});
	const auto sendsGetCc = [&track]
	{
		for (const RenderChannel& render : track.engine.renderSnapshots().acquire().channels)
			if (render.id == track.channel)
				return std::any_of(render.preControllers.begin(), render.preControllers.end(),
					[](const RenderController& controller)
					{ return controller.type == ControllerType::Control && controller.number == 7; });
		return false;
	};
	CHECK(sendsGetCc());

	// A note a range leaves out has its pressure left out too; pressure moved beyond 127 doesn't play.
	track.modify({{"range", {{{"target", "noteFilter"}, {"maximum", 69}}}}});
	CHECK(pitches(track.notes()) == std::vector<int>{68});
	CHECK(pressedKeys(track) == std::vector<int>{64, 68, 65});
	track.modify({{"transpose", 64}, {"random", {{{"target", "off"}}}}, {"range", {{{"target", "off"}}}}});
	CHECK(pressedKeys(track) == std::vector<int>{126, 127});
}

TEST_CASE("glued MIDI parts move the other parts' poly pressure with their notes", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}});
	press(track, track.part, {{0, 60}});
	const ObjectId second = track.addPart(4 * g_beatTicks);
	track.add({{64, 100}}, second);
	press(track, second, {{0, 64}, {1, 70}});
	run(track.client, "midiPart.set", {{"part", second}, {"transpose", -3}});
	CHECK(pressedKeys(track) == std::vector<int>{60, 61, 67});

	run(track.client, "event.glue", {{"events", {track.part, second}}});
	const Json glued = run(track.client, "project.get").at("midiParts")[0];
	std::vector<int> keys;
	for (const Json& controller : glued.at("controllers"))
		keys.push_back(controller.at("number").get<int>());
	std::sort(keys.begin(), keys.end());
	CHECK(keys == std::vector<int>{60, 61, 67});
	CHECK(pressedKeys(track) == std::vector<int>{60, 61, 67});

	// Poly pressure the difference would move beyond 0 to 127: refused, and nothing changes.
	run(track.client, "history.undo");
	run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", -60}});
	press(track, second, {{2, 100}});
	const Json before = run(track.client, "project.get");
	CHECK_THAT(reject(track.client, "event.glue", {{"events", {track.part, second}}}),
		ContainsSubstring("a poly pressure event of MIDI part"));
	CHECK(run(track.client, "project.get") == before);
}

TEST_CASE("Bounce MIDI moves the poly pressure of a transposed part with its notes (#2158)", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}, {64, 100}});
	// On the first note's key, on a key no note holds then, and on the second note's key.
	press(track, track.part, {{0, 60}, {0, 61}, {1, 64}});
	run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", 2}});
	CHECK(pressedKeys(track) == std::vector<int>{62, 63, 66});

	// The transpose goes into the notes' pitches, and the pressure with them; pressure without a note by the
	// transpose alone, as playback moved it.
	run(track.client, "midi.bounce", {{"parts", {track.part}}});
	CHECK(pitches(track.notes()) == std::vector<int>{62, 66});
	CHECK(pressedKeys(track) == std::vector<int>{62, 63, 66});
}

TEST_CASE("Merge MIDI in Loop moves poly pressure with the notes as they play (#2158)", "[integration]")
{
	ModifiedTrack track;
	const Json added = run(track.client, "track.add", {{"type", "instrument"}});
	const auto destination = added.at("track").at("id").get<ObjectId>();
	const auto destinationChannel = added.at("channel").at("id").get<ObjectId>();
	run(track.client, "channel.set", {{"channel", destinationChannel}, {"instrument", "noteProbe"}});
	track.add({{60, 100}, {62, 100}});
	press(track, track.part, {{0, 60}, {0, 61}, {1, 62}});
	run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", 2}});
	track.modify({{"transpose", 1}, {"random", {{{"target", "pitch"}, {"minimum", 5}, {"maximum", 5}}}}});
	CHECK(pitches(track.notes()) == std::vector<int>{68, 70});
	CHECK(pressedKeys(track) == std::vector<int>{64, 68, 70});
	const auto merge = [&](bool includeInserts)
	{
		run(track.client, "midi.merge",
			{{"start", 0}, {"end", 4 * g_beat}, {"tracks", {track.track}}, {"destination", destination},
				{"includeInserts", includeInserts}});
		return pressedKeys(track, false, destinationChannel);
	};

	// With Include Inserts the merged notes play as the track played them, and the pressure with them.
	CHECK(merge(true) == std::vector<int>{64, 68, 70});
	run(track.client, "history.undo");
	// Without, the part's transpose goes into the notes and the pressure, the track's modifiers stay on the track.
	CHECK(merge(false) == std::vector<int>{62, 63, 64});
	run(track.client, "history.undo");
	// A note that a range leaves out has its pressure left out too.
	track.modify({{"range", {{{"target", "noteFilter"}, {"maximum", 69}}}}});
	CHECK(pressedKeys(track) == std::vector<int>{64, 68});
	CHECK(merge(true) == std::vector<int>{64, 68});
}

TEST_CASE("Merge MIDI in Loop puts poly pressure into the new part of the note it presses (#2158)", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}});
	press(track, track.part, {{0, 60}});
	// The later part's velocity stays on a part of its own, as the track, merged onto itself, compresses the
	// velocity before playback adds the part's.
	const ObjectId later = track.addPart(4 * g_beatTicks);
	run(track.client, "midiPart.set", {{"part", later}, {"velocity", 20}});
	track.add({{64, 64}}, later);
	press(track, later, {{0, 64}});
	track.modify({{"velocityCompression", {1, 2}}});

	run(track.client, "midi.merge",
		{{"start", 0}, {"end", 8 * g_beat}, {"tracks", {track.track}}, {"destination", track.track},
			{"eraseDestination", true}});
	const ObjectId destination = track.track;
	// The keys of each new part's poly pressure, by its part velocity.
	std::map<int, std::vector<int>> pressedIn;
	const Json project = run(track.client, "project.get");
	for (const Json& part : project.at("midiParts"))
		if (part.at("track") == destination)
		{
			std::vector<int>& keys = pressedIn[part.at("velocity").get<int>()];
			for (const Json& controller : part.at("controllers"))
				if (controller.at("type") == "polyPressure")
					keys.push_back(controller.at("number").get<int>());
		}
	CHECK(pressedIn == std::map<int, std::vector<int>>{{0, {60}}, {20, {64}}});
}

TEST_CASE("glued poly pressure moves by the difference at its note's position, which the octave-range fold can change",
	"[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}});
	const ObjectId second = track.addPart(4 * g_beatTicks);
	track.add({{64, 100}}, second);
	// Pressure on the note's key and on a key no note holds, a quarter of a beat after the note starts.
	press(track, second, {{0, 64}, {0, 61}});
	run(track.client, "midiPart.set", {{"part", second}, {"transpose", 6}});
	// Global transpose 0 where the note starts and 2 from an eighth of a beat later, before the pressure. Folded
	// into 7 semitones either way, the second part plays 6 at the note and 8 - 12 = -4 at the pressure, the first
	// part 0 and 2: the parts' difference is 6 at the note and -6 at the pressure.
	run(track.client, "transpose.add", {{"position", 0}, {"value", 0}});
	run(track.client, "transpose.add", {{"position", (4 * g_beatTicks) + (g_beatTicks / 8)}, {"value", 2}});
	run(track.client, "transpose.setTrack", {{"keepInOctave", true}});
	CHECK(pitches(track.notes()) == std::vector<int>{60, 70});
	// The note's pressure presses the key it plays, 70; the other moves by the transposition there, 61 - 4.
	CHECK(pressedKeys(track) == std::vector<int>{57, 70});

	run(track.client, "event.glue", {{"events", {track.part, second}}});
	const Json glued = run(track.client, "project.get").at("midiParts")[0];
	std::vector<int> keys;
	for (const Json& controller : glued.at("controllers"))
		keys.push_back(controller.at("number").get<int>());
	std::sort(keys.begin(), keys.end());
	// The note's pressure gets the difference at the note, 6, and keeps its key; the other the one at its own
	// position, -6.
	CHECK(keys == std::vector<int>{55, 70});
	std::vector<int> played = pitches(track.notes());
	std::sort(played.begin(), played.end());
	CHECK(played == std::vector<int>{60, 70});
	CHECK(pressedKeys(track) == std::vector<int>{57, 70});
}

TEST_CASE("poly pressure on a track with a MIDI channel of its own presses its note on any channel", "[integration]")
{
	ModifiedTrack track("midi");
	const Json note = {{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 2}};
	run(track.client, "note.add", {{"part", track.part}, {"notes", Json::array({note})}});
	const Json pressure = {
		{"position", g_beatTicks / 4}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.5}, {"channel", 1}};
	run(track.client, "controller.add", {{"part", track.part}, {"controllers", Json::array({pressure})}});
	track.modify({{"random", {{{"target", "pitch"}, {"minimum", 5}, {"maximum", 5}}}}});
	// On channels of their own, the pressure presses no note: the random pitch doesn't move it.
	CHECK(pitches(track.notes()) == std::vector<int>{65});
	CHECK(pressedKeys(track) == std::vector<int>{60});
	// Both play on the track's channel: the pressure presses the note, wherever it goes.
	run(track.client, "channel.set", {{"channel", track.channel}, {"midiChannel", 3}});
	CHECK(pressedKeys(track) == std::vector<int>{65});
}

namespace
{
	// What a note plays: its start, end, pitch, velocity and channel.
	std::vector<std::vector<int64_t>> sounding(ModifiedTrack& track)
	{
		std::vector<std::vector<int64_t>> notes;
		for (const RenderNote& note : track.notes())
			notes.push_back({note.start, note.end, note.pitch, note.velocity, note.channel});
		std::sort(notes.begin(), notes.end());
		return notes;
	}

	Json partOf(ModifiedTrack& track, ObjectId id)
	{
		const Json project = run(track.client, "project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == id)
				return part;
		return nullptr;
	}

	Json channelOf(ModifiedTrack& track)
	{
		const Json project = run(track.client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == track.channel)
				return channel;
		return nullptr;
	}

	Json freeze(ModifiedTrack& track)
	{
		return run(track.client, "midi.freezeModifiers", {{"tracks", {track.track}}});
	}
}

TEST_CASE("Freeze MIDI Modifiers writes what the parts play into them and resets the modifiers (#737)", "[integration]")
{
	// Reference manual pp. 1103-1104.
	ModifiedTrack track;
	const Json defaults = channelOf(track).at("modifiers");
	track.add({{60, 100}, {64, 80}, {67, 60}});
	press(track, track.part, {{0, 60}, {1, 64}});
	const ObjectId second = track.addPart(4 * g_beatTicks);
	track.add({{48, 90}, {50, 90}}, second);
	const ObjectId muted = track.addPart(8 * g_beatTicks);
	track.add({{40, 90}}, muted);
	run(track.client, "midiPart.set", {{"part", second}, {"transpose", 2}, {"velocity", 7}});
	run(track.client, "midiPart.set", {{"part", muted}, {"transpose", 3}});
	run(track.client, "event.set", {{"events", {muted}}, {"mute", true}});
	// Beyond the second part's end, so that it doesn't play.
	run(track.client, "note.add",
		{{"part", second},
			{"notes", {{{"position", 5 * g_beatTicks}, {"length", g_beatTicks}, {"pitch", 30}, {"velocity", 0.5}}}}});
	track.modify(
		{{"transpose", 3}, {"velocityShift", -10}, {"velocityCompression", {3, 4}}, {"lengthCompression", {1, 2}},
			{"random",
				{{{"target", "position"}, {"minimum", 0}, {"maximum", g_beatTicks / 4}},
					{{"target", "pitch"}, {"minimum", -5}, {"maximum", 5}}}}});
	const std::vector<std::vector<int64_t>> played = sounding(track);
	const std::vector<int> pressed = pressedKeys(track);
	REQUIRE(played.size() == 5);
	const auto unmuted = [&]
	{
		run(track.client, "event.set", {{"events", {muted}}, {"mute", false}});
		std::vector<std::vector<int64_t>> notes = sounding(track);
		run(track.client, "event.set", {{"events", {muted}}, {"mute", true}});
		return notes;
	};
	const std::vector<std::vector<int64_t>> withMuted = unmuted();
	REQUIRE(withMuted.size() == 6);
	const Json before = run(track.client, "project.get");

	const Json result = freeze(track);
	CHECK(result.at("changedParts") == Json({track.part, second, muted}));
	CHECK(sounding(track) == played);
	CHECK(pressedKeys(track) == pressed);
	CHECK(channelOf(track).at("modifiers") == defaults);
	CHECK(partOf(track, second).at("transpose") == 0);
	CHECK(partOf(track, second).at("velocity") == 0);
	CHECK(partOf(track, muted).at("transpose") == 0);
	CHECK(partOf(track, muted).at("mute") == true);
	// The note that doesn't play stays as it is.
	const Json notes = partOf(track, second).at("notes");
	REQUIRE(notes.size() == 3);
	CHECK(std::any_of(notes.begin(), notes.end(),
		[](const Json& note) { return note.at("position") == 5 * g_beatTicks && note.at("pitch") == 30; }));

	// Nothing is left to freeze, and one undo step takes it back.
	CHECK(freeze(track).at("changedParts").empty());
	CHECK(run(track.client, "history.get").at("steps").back().at("action") == "Freeze MIDI modifiers");
	// The muted part plays as before once it is unmuted (p. 1103: the settings go to the track's events).
	CHECK(unmuted() == withMuted);
	run(track.client, "history.undo");
	run(track.client, "history.undo");
	run(track.client, "history.undo");
	CHECK(run(track.client, "project.get") == before);
}

TEST_CASE("Freeze MIDI Modifiers keeps the dynamics events, which the track goes on mapping (#737)", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}, {64, 80}});
	run(track.client, "controller.add",
		{{"part", track.part},
			{"controllers", {{{"position", g_beatTicks}, {"type", "dynamics"}, {"dynamics", "p"}}}}});
	run(track.client, "track.set",
		{{"track", track.track}, {"dynamicsMapping", {{"active", true}, {"levels", {{"p", {{"velocity", 50}}}}}}}});
	track.modify({{"transpose", 3}});
	const std::vector<std::vector<int64_t>> played = sounding(track);
	CHECK(velocities(track.notes()) == std::vector<int>{100, 40});

	freeze(track);
	CHECK(sounding(track) == played);
	const Json part = partOf(track, track.part);
	CHECK(stored(part) == std::vector<std::pair<int, int>>{{63, 100}, {67, 80}});
	REQUIRE(part.at("controllers").size() == 1);
	CHECK(part.at("controllers").at(0).at("dynamics") == "p");
	CHECK(part.at("controllers").at(0).at("position") == g_beatTicks);
}

TEST_CASE("Freeze MIDI Modifiers plays the MIDI inserts below the divider into the parts (#737)", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}, {64, 80}});
	run(track.client, "note.add",
		{{"part", track.part},
			{"notes",
				{{{"position", 2 * g_beatTicks}, {"length", g_beatTicks}, {"pitch", 70}, {"velocity", 0.5},
					{"mute", true}}}}});
	run(track.client, "channel.set",
		{{"channel", track.channel},
			{"midiInserts",
				{{"divider", 1},
					{"slots",
						{{{"effect", "arpeggiator"}},
							{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}}}}}});
	track.modify({{"transpose", 1}});
	freeze(track);
	CHECK(pitches(track.notes()) == std::vector<int>{61, 73, 65, 77});
	const Json slots = channelOf(track).at("midiInserts").at("slots");
	CHECK(slots.at(0).at("on") == true); // above the divider, where it plays the input
	CHECK(slots.at(1).at("on") == false);
	CHECK(slots.at(1).at("effect") == "chordGenerator");
	// The muted note is still there, muted.
	const Json notes = partOf(track, track.part).at("notes");
	CHECK(notes.size() == 5);
	CHECK(std::count_if(notes.begin(), notes.end(), [](const Json& note) { return note.value("mute", false); }) == 1);
}

TEST_CASE("Freeze MIDI Modifiers applies play probability, velocity variance, program and bank (#737)", "[integration]")
{
	// Reference manual pp. 1103-1104, 1171, 1173.
	ModifiedTrack track("midi");
	Json list = Json::array();
	for (int i = 0; i < 32; ++i)
		list.push_back({{"position", i * g_beatTicks / 8}, {"length", g_beatTicks / 8}, {"pitch", 60},
			{"velocity", 0.5}, {"probability", 0.5}, {"velocityVariance", 0.5}});
	run(track.client, "note.add", {{"part", track.part}, {"notes", std::move(list)}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"program", 12}, {"bank", 3}, {"midiChannel", 4}});
	// What plays on the first pass.
	std::vector<std::pair<int64_t, uint16_t>> expected;
	for (const RenderNote& note : track.notes())
		if (uint16_t velocity = 0; note.playsOn(0, velocity))
			expected.emplace_back(note.start, velocity);
	REQUIRE(!expected.empty());
	REQUIRE(expected.size() < 32);

	freeze(track);
	std::vector<std::pair<int64_t, uint16_t>> frozen;
	for (const RenderNote& note : track.notes())
	{
		CHECK(note.roll.probability == 1.0);
		CHECK(note.roll.velocityVariance == 0.0);
		frozen.emplace_back(note.start, note.velocity);
	}
	CHECK(frozen == expected);
	const Json channel = channelOf(track);
	CHECK(channel.value("program", Json()).is_null());
	CHECK(channel.value("bank", Json()).is_null());
	const Json controllers = partOf(track, track.part).at("controllers");
	REQUIRE(controllers.size() == 1);
	CHECK(controllers.at(0).at("type") == "program");
	CHECK(controllers.at(0).at("position") == 0);
	CHECK(controllers.at(0).at("number") == 12);
	CHECK(controllers.at(0).at("bank") == 3);
	CHECK(controllers.at(0).at("channel") == 4);
}

TEST_CASE("Freeze MIDI Modifiers keeps bypassed modifiers and refuses other tracks (#737)", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}});
	track.modify({{"transpose", 3}, {"bypass", true}});
	const Json before = channelOf(track).at("modifiers");
	CHECK(freeze(track).at("changedParts").empty());
	CHECK(channelOf(track).at("modifiers") == before);

	const Json audio = run(track.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	CHECK_THAT(reject(track.client, "midi.freezeModifiers", {{"tracks", {audio}}}),
		ContainsSubstring("must be a MIDI or instrument track"));
	CHECK_THAT(
		reject(track.client, "midi.freezeModifiers", {{"tracks", Json::array()}}), ContainsSubstring("at least"));
	CHECK_THAT(reject(track.client, "midi.freezeModifiers", {{"tracks", {track.track, track.track}}}),
		ContainsSubstring("named twice"));
}

namespace
{
	void addInserts(ModifiedTrack& track, Json slots)
	{
		run(track.client, "channel.set",
			{{"channel", track.channel}, {"midiInserts", {{"divider", 0}, {"slots", std::move(slots)}}}});
	}

	// The controllers the track plays, each as its position, type, number, MIDI 1.0 value and channel.
	std::vector<std::vector<int64_t>> playedControllers(ModifiedTrack& track)
	{
		std::vector<std::vector<int64_t>> controllers;
		for (const RenderChannel& render : track.engine.renderSnapshots().acquire().channels)
			if (render.id == track.channel)
				for (const RenderController& each : render.controllers)
					controllers.push_back({each.position, static_cast<int64_t>(each.type), each.number,
						static_cast<int64_t>(midi::curveMidi1Value(each.type, each.value)), each.channel});
		std::sort(controllers.begin(), controllers.end());
		return controllers;
	}
}

TEST_CASE(
	"Freeze MIDI Modifiers keeps what inserts play within a part that starts between samples (#737)", "[integration]")
{
	// At 130 BPM and 48 kHz bar 2 is at sample 88615.38, so what plays there lies before the part's start in ticks.
	ModifiedTrack track("midi");
	run(track.client, "project.set", {{"tempo", 130.0}});
	run(track.client, "midiPart.remove", {{"part", track.part}});
	const ObjectId part = track.addPart(4 * g_beatTicks);
	track.add({{60, 100}, {64, 80}}, part);
	run(track.client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", 0}, {"type", "controller"}, {"number", 11}, {"value", 0.5}},
					{{"position", 0}, {"type", "program"}, {"number", 7}}}}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"program", 12}});
	addInserts(track, {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}});
	const std::vector<std::vector<int64_t>> controllers = playedControllers(track);
	freeze(track);
	CHECK(pitches(track.notes()) == std::vector<int>{60, 72, 64, 76});
	const Json frozen = partOf(track, part);
	REQUIRE(frozen.at("notes").size() == 4);
	for (const char* kind : {"notes", "controllers"})
		for (const Json& each : frozen.at(kind))
			CHECK(each.at("position") >= 0);
	CHECK(std::count_if(frozen.at("notes").begin(), frozen.at("notes").end(),
			  [](const Json& note) { return note.at("position") == 0; }) == 2);
	CHECK(track.notes().front().start == 88615);
	run(track.client, "note.set",
		{{"part", part}, {"notes", {{{"id", frozen.at("notes").at(0).at("id")}, {"velocity", 0.25}}}}});
	// With the part's own program change at its start, not the track's.
	CHECK(playedControllers(track) == controllers);
}

TEST_CASE("Freeze MIDI Modifiers plays controller ramps through the inserts (#737)", "[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}});
	run(track.client, "controller.add",
		{{"part", track.part},
			{"controllers",
				{{{"position", 0}, {"type", "controller"}, {"number", 11}, {"value", 1.0}},
					{{"position", 3 * g_beatTicks}, {"type", "controller"}, {"number", 11}, {"value", 0.0},
						{"curve", "ramp"}, {"bend", 0.3}},
					{{"position", 0}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.0}},
					{{"position", g_beatTicks / 4}, {"type", "polyPressure"}, {"number", 60}, {"value", 1.0},
						{"curve", "ramp"}}}}});
	addInserts(track, {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}});
	const std::vector<std::vector<int64_t>> before = playedControllers(track);
	REQUIRE(before.size() > 200); // every MIDI 1.0 value of both
	freeze(track);
	std::vector<std::vector<int64_t>> after = playedControllers(track);
	// The pressure also presses the octave the insert adds, if it does; the rest is as before.
	after.erase(
		std::remove_if(after.begin(), after.end(), [](const std::vector<int64_t>& each) { return each[2] == 72; }),
		after.end());
	CHECK(after == before);
}

TEST_CASE("Freeze MIDI Modifiers keeps the notes of muted drum sounds (#737)", "[integration]")
{
	ModifiedTrack track;
	const Json map = run(track.client, "drumMap.add").at("map").at("id");
	run(track.client, "drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 42}, {"mute", true}}}}});
	run(track.client, "track.set", {{"track", track.track}, {"drumMap", map}});
	track.add({{36, 100}, {42, 80}});
	press(track, track.part, {{0, 36}, {1, 42}});
	track.modify({{"velocityShift", 5}});
	const auto hiHats = [&]
	{
		const Json notes = partOf(track, track.part).at("notes");
		return std::count_if(notes.begin(), notes.end(), [](const Json& note) { return note.at("pitch") == 42; });
	};
	std::vector<int> pressed{36};
	SECTION("without inserts")
	{
		freeze(track);
	}
	SECTION("with an insert")
	{
		addInserts(track, {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}});
		freeze(track);
		// The chord's notes have the note's pressure (#1516).
		pressed.push_back(48);
	}
	CHECK(hiHats() == 1);
	CHECK(pressedKeys(track) == pressed);
	run(track.client, "drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 42}, {"mute", false}}}}});
	const std::vector<int> playing = pitches(track.notes());
	CHECK(std::count(playing.begin(), playing.end(), 42) == 1);
	pressed.push_back(42);
	CHECK(pressedKeys(track) == pressed);
}

TEST_CASE(
	"Freeze MIDI Modifiers leaves a part's program change stored on another channel to win (#737)", "[integration]")
{
	ModifiedTrack track("midi");
	track.add({{60, 100}});
	run(track.client, "controller.add",
		{{"part", track.part}, {"controllers", {{{"position", 0}, {"type", "program"}, {"number", 7}}}}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"program", 12}, {"midiChannel", 3}});
	freeze(track);
	CHECK(channelOf(track).value("program", Json()).is_null());
	const Json controllers = partOf(track, track.part).at("controllers");
	REQUIRE(controllers.size() == 1);
	CHECK(controllers.at(0).at("number") == 7);
}

TEST_CASE(
	"Reset Quantize after Freeze MIDI Modifiers moves the controllers back with their notes (#737)", "[integration]")
{
	ModifiedTrack track;
	const int64_t off = g_beatTicks / 8;
	run(track.client, "note.add",
		{{"part", track.part},
			{"notes", {{{"position", off}, {"length", g_beatTicks / 2}, {"pitch", 60}, {"velocity", 0.5}}}}});
	run(track.client, "controller.add",
		{{"part", track.part},
			{"controllers", {{{"position", 2 * off}, {"type", "controller"}, {"number", 11}, {"value", 0.5}}}}});
	run(track.client, "quantize.apply",
		{{"part", track.part}, {"settings", {{"grid", "1/4"}, {"moveControllers", true}}}});
	REQUIRE(partOf(track, track.part).at("controllers").at(0).at("position") == off);
	track.modify({{"transpose", 2}});
	freeze(track);
	run(track.client, "quantize.reset", {{"part", track.part}});
	const Json part = partOf(track, track.part);
	CHECK(part.at("notes").at(0).at("position") == off);
	CHECK(part.at("controllers").at(0).at("position") == 2 * off);
}

TEST_CASE("Freeze MIDI Modifiers takes shared copies and pattern events with notes before their start (#737)",
	"[integration]")
{
	ModifiedTrack track;
	track.add({{60, 100}, {64, 80}});
	const auto cutStart = [&](ObjectId part)
	{
		run(track.client, "event.resize", {{"events", {part}}, {"edge", "start"}, {"ticks", g_beatTicks}});
		REQUIRE(partOf(track, part).at("hiddenNotes").size() == 1);
	};
	track.modify({{"transpose", 2}});
	SECTION("a shared copy leaves its copies, its hidden note with an id of its own")
	{
		cutStart(track.part);
		const ObjectId copy = run(track.client, "event.duplicate", {{"events", {track.part}}, {"shared", true}})
								  .at("events")
								  .at(0)
								  .get<ObjectId>();
		freeze(track);
		const Json first = partOf(track, track.part);
		const Json second = partOf(track, copy);
		REQUIRE(first.at("hiddenNotes").size() == 1);
		REQUIRE(second.at("hiddenNotes").size() == 1);
		CHECK(first.at("hiddenNotes").at(0).at("id") != second.at("hiddenNotes").at(0).at("id"));
		CHECK(pitches(track.notes()) == std::vector<int>{66, 66});
	}
	SECTION("a pattern event becomes a part without the notes it hid")
	{
		cutStart(track.part);
		const Json pattern = run(track.client, "pattern.add", {{"track", track.track}}).at("pattern").at("id");
		run(track.client, "pattern.set",
			{{"pattern", pattern},
				{"lanes", {{{"pitch", 36}, {"steps", {{{"index", 0}, {"velocity", 100}, {"gate", 1.0}}}}}}}});
		run(track.client, "midiPart.set", {{"part", track.part}, {"pattern", pattern}});
		const std::vector<std::vector<int64_t>> played = sounding(track);
		REQUIRE(!played.empty());
		freeze(track);
		CHECK(sounding(track) == played);
		CHECK(partOf(track, track.part).value("hiddenNotes", Json::array()).empty());
	}
}

namespace
{
	// A track's Hermode settings from project.get.
	Json modifiersOf(Client& client, uint64_t channel)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each.at("modifiers");
		return {};
	}

	// The tuning expressions a channel's render snapshot has, as [position, pitch, cents].
	std::vector<std::tuple<int64_t, int, double>> tunings(Engine& engine, uint64_t channel)
	{
		std::vector<std::tuple<int64_t, int, double>> found;
		const uint32_t tuning = gnubase::plugin::expressionId(gnubase::plugin::NoteExpression::Tuning);
		for (const RenderChannel& render : engine.renderSnapshots().acquire().channels)
			if (render.id == channel)
				for (const RenderExpression& point : render.expressions)
					if (point.type == tuning)
						found.emplace_back(point.position, point.pitch, point.value * 100.0);
		return found;
	}
}

TEST_CASE("Hermode tuning retunes towards pure thirds, fifths and natural sevenths within its depth", "[unit]")
{
	using midi::HmtNote;
	using midi::HmtType;
	std::array<double, 2> offsets{};
	const HmtNote fifth[2] = {{60, true, true}, {67, true, true}};
	midi::hermodeOffsets(fifth, 2, HmtType::Reference, 100, nullptr, offsets.data());
	CHECK(offsets[1] - offsets[0] == Catch::Approx(1.955).margin(0.02));
	CHECK(std::abs(offsets[0]) <= midi::g_hmtMaxCents);
	CHECK(std::abs(offsets[1]) <= midi::g_hmtMaxCents);

	// Classic equalizes a little towards 12-tone equal temperament; depth scales it.
	midi::hermodeOffsets(fifth, 2, HmtType::Classic, 100, nullptr, offsets.data());
	const double classic = offsets[1] - offsets[0];
	CHECK(classic > 1.85);
	CHECK(classic < 1.955);
	midi::hermodeOffsets(fifth, 2, HmtType::Classic, 50, nullptr, offsets.data());
	CHECK(offsets[1] - offsets[0] == Catch::Approx(classic / 2.0).margin(0.001));
	midi::hermodeOffsets(fifth, 2, HmtType::None, 100, nullptr, offsets.data());
	CHECK(offsets[0] == 0.0);
	CHECK(offsets[1] == 0.0);
	midi::hermodeOffsets(fifth, 2, HmtType::Classic, 0, nullptr, offsets.data());
	CHECK(offsets[0] == 0.0);
	CHECK(offsets[1] == 0.0);

	// A major third is tuned narrow, a minor third wide.
	const HmtNote third[2] = {{60, true, true}, {64, true, true}};
	midi::hermodeOffsets(third, 2, HmtType::Reference, 100, nullptr, offsets.data());
	CHECK(offsets[1] - offsets[0] == Catch::Approx(-13.686).margin(0.05));
	const HmtNote minorThird[2] = {{60, true, true}, {63, true, true}};
	midi::hermodeOffsets(minorThird, 2, HmtType::Reference, 100, nullptr, offsets.data());
	CHECK(offsets[1] - offsets[0] == Catch::Approx(15.641).margin(0.05));

	// Only Pop Jazz tunes natural sevenths.
	const HmtNote seventh[2] = {{60, true, true}, {70, true, true}};
	midi::hermodeOffsets(seventh, 2, HmtType::PopJazz, 100, nullptr, offsets.data());
	CHECK(offsets[1] - offsets[0] < -29.5);
	CHECK(offsets[1] - offsets[0] > -31.2);
	midi::hermodeOffsets(seventh, 2, HmtType::Classic, 100, nullptr, offsets.data());
	CHECK(offsets[0] == 0.0);
	CHECK(offsets[1] == 0.0);

	// Analysis only holds the reference at 0; a tuned note outside it moves the whole interval.
	const HmtNote reference[2] = {{60, true, false}, {67, false, true}};
	midi::hermodeOffsets(reference, 2, HmtType::Classic, 100, nullptr, offsets.data());
	CHECK(offsets[0] == 0.0);
	CHECK(offsets[1] > 1.8);
	CHECK(offsets[1] < 1.955);
	// Analysis without Apply Tuning doesn't retune, and without analysis nothing retunes.
	const HmtNote analyzeOnly[2] = {{60, true, false}, {67, true, false}};
	midi::hermodeOffsets(analyzeOnly, 2, HmtType::Reference, 100, nullptr, offsets.data());
	CHECK(offsets[0] == 0.0);
	CHECK(offsets[1] == 0.0);
	const HmtNote tunedOnly[1] = {{67, false, true}};
	midi::hermodeOffsets(tunedOnly, 1, HmtType::Reference, 100, nullptr, offsets.data());
	CHECK(offsets[0] == 0.0);

	// Baroque follows the harmony before: a note keeps its previous offset, before the depth scales it.
	const HmtNote baroqueNote[1] = {{67, true, true}};
	std::array<double, 128> previous{};
	previous[67] = 20.0;
	midi::hermodeOffsets(baroqueNote, 1, HmtType::Baroque, 100, previous.data(), offsets.data());
	CHECK(offsets[0] == Catch::Approx(20.0));
	midi::hermodeOffsets(baroqueNote, 1, HmtType::Baroque, 50, previous.data(), offsets.data());
	CHECK(offsets[0] == Catch::Approx(10.0));
}

TEST_CASE("Hermode tuning's Pop Jazz mode tunes natural sevenths only in dominant sevenths", "[unit]")
{
	using midi::HmtNote;
	using midi::HmtType;
	// C7: a pure major third, fifth and natural seventh from the root.
	const HmtNote dominant7[4] = {{60, true, true}, {64, true, true}, {67, true, true}, {70, true, true}};
	std::array<double, 4> offsets{};
	midi::hermodeOffsets(dominant7, 4, HmtType::PopJazz, 100, nullptr, offsets.data());
	CHECK(offsets[1] - offsets[0] == Catch::Approx(-13.686).margin(0.05));
	CHECK(offsets[2] - offsets[0] == Catch::Approx(1.955).margin(0.05));
	CHECK(offsets[3] - offsets[0] == Catch::Approx(-31.174).margin(0.05));

	// A minor seventh has no dominant seventh: its seventh counts for nothing, as in Classic.
	const HmtNote minorSeventh[4] = {{60, true, true}, {63, true, true}, {67, true, true}, {70, true, true}};
	std::array<double, 4> pop{};
	std::array<double, 4> classic{};
	midi::hermodeOffsets(minorSeventh, 4, HmtType::PopJazz, 100, nullptr, pop.data());
	midi::hermodeOffsets(minorSeventh, 4, HmtType::Classic, 100, nullptr, classic.data());
	for (size_t i = 0; i < pop.size(); ++i)
		CHECK(pop[i] == Catch::Approx(classic[i]).margin(0.001));

	// A sixth chord keeps its pure fifth and major sixth; its second isn't a natural seventh.
	const HmtNote sixth[4] = {{60, true, true}, {64, true, true}, {67, true, true}, {69, true, true}};
	midi::hermodeOffsets(sixth, 4, HmtType::PopJazz, 100, nullptr, offsets.data());
	CHECK(offsets[2] - offsets[0] == Catch::Approx(1.955).margin(0.05));
	CHECK(offsets[3] - offsets[0] == Catch::Approx(-15.641).margin(0.05));

	// A suspended fourth or second, an added ninth or a ninth over a major or minor triad has no natural seventh.
	auto sameAsClassic = [](const HmtNote* notes, size_t count)
	{
		std::array<double, 5> pop{};
		std::array<double, 5> classic{};
		midi::hermodeOffsets(notes, count, HmtType::PopJazz, 100, nullptr, pop.data());
		midi::hermodeOffsets(notes, count, HmtType::Classic, 100, nullptr, classic.data());
		for (size_t i = 0; i < count; ++i)
			CHECK(pop[i] == Catch::Approx(classic[i]).margin(0.001));
	};
	const HmtNote sus4[3] = {{60, true, true}, {65, true, true}, {67, true, true}};
	sameAsClassic(sus4, 3);
	const HmtNote sus2[3] = {{60, true, true}, {62, true, true}, {67, true, true}};
	sameAsClassic(sus2, 3);
	const HmtNote add9[4] = {{60, true, true}, {64, true, true}, {67, true, true}, {74, true, true}};
	sameAsClassic(add9, 4);
	const HmtNote majorNinth[5] = {
		{60, true, true}, {64, true, true}, {67, true, true}, {71, true, true}, {74, true, true}};
	sameAsClassic(majorNinth, 5);
	const HmtNote minorNinth[5] = {
		{60, true, true}, {63, true, true}, {67, true, true}, {70, true, true}, {74, true, true}};
	sameAsClassic(minorNinth, 5);

	// A dominant ninth: the seventh counts only against its root, not against the ninth.
	const HmtNote dominantNinth[5] = {
		{60, true, true}, {64, true, true}, {67, true, true}, {70, true, true}, {74, true, true}};
	std::array<double, 5> ninth{};
	midi::hermodeOffsets(dominantNinth, 5, HmtType::PopJazz, 100, nullptr, ninth.data());
	CHECK(ninth[1] - ninth[0] == Catch::Approx(-13.686).margin(0.05));
	CHECK(ninth[2] - ninth[0] == Catch::Approx(1.955).margin(0.05));
	CHECK(ninth[3] - ninth[0] == Catch::Approx(-31.174).margin(0.05));
	CHECK(ninth[4] - ninth[0] == Catch::Approx(3.91).margin(0.1));
}

TEST_CASE("Hermode tuning's Reference mode is centered and independent of note order", "[unit]")
{
	using midi::HmtNote;
	using midi::HmtType;
	const HmtNote triad[3] = {{60, true, true}, {64, true, true}, {67, true, true}};
	std::array<double, 3> expected{};
	midi::hermodeOffsets(triad, 3, HmtType::Reference, 100, nullptr, expected.data());
	CHECK(expected[0] + expected[1] + expected[2] == Catch::Approx(0.0).margin(0.001));
	CHECK(expected[1] - expected[0] == Catch::Approx(-13.686).margin(0.05));
	std::array<int, 3> order = {0, 1, 2};
	do
	{
		HmtNote notes[3];
		std::array<double, 3> offsets{};
		for (size_t i = 0; i < 3; ++i)
			notes[i] = triad[order[i]];
		midi::hermodeOffsets(notes, 3, HmtType::Reference, 100, nullptr, offsets.data());
		std::array<double, 3> byNote{};
		for (size_t i = 0; i < 3; ++i)
			byNote[static_cast<size_t>(order[i])] = offsets[i];
		for (size_t i = 0; i < 3; ++i)
			CHECK(byNote[i] == Catch::Approx(expected[i]).margin(0.001));
		CHECK(offsets[0] + offsets[1] + offsets[2] == Catch::Approx(0.0).margin(0.001));
	} while (std::next_permutation(order.begin(), order.end()));

	// A third alone is centered too.
	const HmtNote third[2] = {{60, true, true}, {64, true, true}};
	std::array<double, 2> two{};
	midi::hermodeOffsets(third, 2, HmtType::Reference, 100, nullptr, two.data());
	CHECK(two[0] + two[1] == Catch::Approx(0.0).margin(0.001));
	CHECK(two[1] - two[0] == Catch::Approx(-13.686).margin(0.05));

	// More than 32 notes sound together: octaves share their offsets.
	const int pitches[3] = {60, 64, 67};
	std::vector<HmtNote> many(40);
	std::vector<double> manyOffsets(40);
	for (size_t i = 0; i < many.size(); ++i)
		many[i] = {pitches[i % 3], true, true};
	midi::hermodeOffsets(many.data(), many.size(), HmtType::Reference, 100, nullptr, manyOffsets.data());
	for (size_t i = 0; i < many.size(); ++i)
		CHECK(manyOffsets[i] == Catch::Approx(expected[i % 3]).margin(0.001));
}

TEST_CASE("Hermode tuning retunes a track's part notes that apply it from the tracks analyzed", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json piano = run(client, "track.add", {{"type", "instrument"}});
	const Json synth = run(client, "track.add", {{"type", "instrument"}});
	const uint64_t pianoTrack = piano.at("track").at("id").get<uint64_t>();
	const uint64_t pianoChannel = piano.at("channel").at("id").get<uint64_t>();
	const uint64_t synthTrack = synth.at("track").at("id").get<uint64_t>();
	const uint64_t synthChannel = synth.at("channel").at("id").get<uint64_t>();
	const uint64_t pianoPart =
		run(client, "midiPart.add", {{"track", pianoTrack}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t synthPart =
		run(client, "midiPart.add", {{"track", synthTrack}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	run(client, "note.add",
		{{"part", pianoPart},
			{"notes", {{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}}}}});
	run(client, "note.add",
		{{"part", synthPart},
			{"notes", {{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 67}, {"velocity", 0.5}}}}});
	CHECK(tunings(engine, pianoChannel).empty());
	CHECK(tunings(engine, synthChannel).empty());

	// Without a Hermode type the settings change nothing.
	run(client, "channel.set", {{"channel", pianoChannel}, {"modifiers", {{"useForAnalysis", true}}}});
	run(client, "channel.set", {{"channel", synthChannel}, {"modifiers", {{"applyTuning", true}}}});
	CHECK(modifiersOf(client, pianoChannel).at("useForAnalysis") == true);
	CHECK(modifiersOf(client, synthChannel).at("applyTuning") == true);
	CHECK(tunings(engine, synthChannel).empty());

	run(client, "project.set", {{"hmtType", "classic"}, {"hmtDepth", 100}});
	CHECK(run(client, "project.get").at("hmtType") == "classic");
	CHECK(run(client, "project.get").at("hmtDepth") == 100);
	// The piano only analyzes: it stays at 0, and the synth's fifth moves the whole interval.
	CHECK(tunings(engine, pianoChannel).empty());
	std::vector<std::tuple<int64_t, int, double>> played = tunings(engine, synthChannel);
	REQUIRE(played.size() == 1);
	CHECK(std::get<0>(played[0]) == 0);
	CHECK(std::get<1>(played[0]) == 67);
	CHECK(std::get<2>(played[0]) > 1.8); // cents
	CHECK(std::get<2>(played[0]) < 1.955);

	// With both tracks analyzed and applying tuning, both notes move and keep the pure interval between them.
	run(client, "channel.set", {{"channel", pianoChannel}, {"modifiers", {{"applyTuning", true}}}});
	run(client, "channel.set", {{"channel", synthChannel}, {"modifiers", {{"useForAnalysis", true}}}});
	played = tunings(engine, synthChannel);
	REQUIRE(played.size() == 1);
	const std::vector<std::tuple<int64_t, int, double>> pianoTunings = tunings(engine, pianoChannel);
	REQUIRE(pianoTunings.size() == 1);
	CHECK(std::get<1>(pianoTunings[0]) == 60);
	CHECK(std::get<2>(played[0]) - std::get<2>(pianoTunings[0]) > 1.85);
	CHECK(std::get<2>(played[0]) - std::get<2>(pianoTunings[0]) < 1.955);
	CHECK(std::get<2>(pianoTunings[0]) < 0.0);
	CHECK(std::get<2>(played[0]) > 0.0);

	// Depth scales the retuning; bypass plays the notes as they are.
	const double tuned = std::get<2>(played[0]);
	run(client, "project.set", {{"hmtDepth", 50}});
	played = tunings(engine, synthChannel);
	REQUIRE(played.size() == 1);
	CHECK(std::get<2>(played[0]) == Catch::Approx(tuned / 2.0).margin(0.01));
	run(client, "channel.set", {{"channel", synthChannel}, {"modifiers", {{"bypass", true}}}});
	CHECK(tunings(engine, synthChannel).empty());
	run(client, "history.undo");
	CHECK(!tunings(engine, synthChannel).empty());
	run(client, "project.set", {{"hmtType", "none"}});
	CHECK(tunings(engine, synthChannel).empty());
}

TEST_CASE("Hermode tuning settings are saved with the project", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "hermode.dawproject").u8string();
	ModifiedTrack track;
	run(track.client, "project.set", {{"hmtType", "baroque"}, {"hmtDepth", 75}});
	const Json set = track.modify({{"applyTuning", true}, {"useForAnalysis", true}});
	CHECK(set.at("applyTuning") == true);
	CHECK(set.at("useForAnalysis") == true);
	run(track.client, "project.save", {{"path", file}});
	run(track.client, "project.new");
	run(track.client, "project.load", {{"path", file}});
	const Json project = run(track.client, "project.get");
	CHECK(project.at("hmtType") == "baroque");
	CHECK(project.at("hmtDepth") == 75);
	CHECK(project.at("channels")[0].at("modifiers") == set);
}

TEST_CASE("Hermode tuning retunes notes played into a track live", "[integration]")
{
	ModifiedTrack track;
	run(track.client, "project.set", {{"hmtType", "classic"}, {"hmtDepth", 100}});
	track.modify({{"applyTuning", true}, {"useForAnalysis", true}});
	run(track.client, "midi.capture", {{"start", true}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(10, {0x90, 60, 100})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(70, {0x90, 67, 100})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	const auto played = captured(track.client);
	// The first note starts at 0; the second note's start retunes both held notes.
	const double half = 1.9073 / 2.0 / 100.0; // cents to semitones
	const uint32_t low = midi::pitchBendToMidi1(midi::semitonesToBend(-half, midi::g_mpePitchRange));
	const uint32_t high = midi::pitchBendToMidi1(midi::semitonesToBend(half, midi::g_mpePitchRange));
	const uint32_t center = midi::pitchBendToMidi1(midi::semitonesToBend(0.0, midi::g_mpePitchRange));
	const auto bend = [](uint32_t value)
	{ return std::vector<int64_t>{static_cast<int64_t>(value & 0x7FU), static_cast<int64_t>((value >> 7U) & 0x7FU)}; };
	const std::vector<int64_t> centerBytes = bend(center);
	const std::vector<int64_t> highBytes = bend(high);
	const std::vector<int64_t> lowBytes = bend(low);
	const std::vector<std::vector<int64_t>> expected = {{10, 0xE0, centerBytes[0], centerBytes[1]}, {10, 0x90, 60, 100},
		{70, 0xE0, highBytes[0], highBytes[1]}, {70, 0x90, 67, 100}, {70, 0xE0, lowBytes[0], lowBytes[1]}};
	CHECK(played == expected);
}

TEST_CASE("Hermode tuning adds its offsets to a note's own tuning expression", "[integration]")
{
	ModifiedTrack track;
	run(track.client, "project.set", {{"hmtType", "classic"}, {"hmtDepth", 100}});
	track.modify({{"applyTuning", true}, {"useForAnalysis", true}});
	const Json notes = Json::array({{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
										{"expressions",
											{{{"type", "tuning"}, {"position", 0}, {"value", 0.5}},
												{{"type", "tuning"}, {"position", g_beatTicks}, {"value", 1.0}}}}},
		{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 67}, {"velocity", 0.5}}});
	run(track.client, "note.add", {{"part", track.part}, {"notes", notes}});
	const midi::HmtNote hm[2] = {{60, true, true}, {67, true, true}};
	std::array<double, 2> cents{};
	midi::hermodeOffsets(hm, 2, midi::HmtType::Classic, 100, nullptr, cents.data());
	const auto found = tunings(track.engine, track.channel);
	REQUIRE(found.size() == 3);
	double startC = 0.0;
	double laterC = 0.0;
	double startG = 0.0;
	for (const auto& [position, pitch, value] : found)
		if (position == 0 && pitch == 60)
			startC = value;
		else if (position == g_beat && pitch == 60)
			laterC = value;
		else if (position == 0 && pitch == 67)
			startG = value;
	CHECK(startC == Catch::Approx(50.0 + cents[0]).margin(0.01));
	CHECK(laterC == Catch::Approx(100.0 + cents[0]).margin(0.01));
	CHECK(startG == Catch::Approx(cents[1]).margin(0.01));
}

TEST_CASE("Hermode tuning leaves held notes' tuning alone when another note ends", "[integration]")
{
	ModifiedTrack track;
	run(track.client, "project.set", {{"hmtType", "classic"}, {"hmtDepth", 100}});
	track.modify({{"applyTuning", true}, {"useForAnalysis", true}});
	const Json notes = Json::array({{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}},
		{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 67}, {"velocity", 0.5}}});
	run(track.client, "note.add", {{"part", track.part}, {"notes", notes}});
	const midi::HmtNote hm[2] = {{60, true, true}, {67, true, true}};
	std::array<double, 2> cents{};
	midi::hermodeOffsets(hm, 2, midi::HmtType::Classic, 100, nullptr, cents.data());
	const auto found = tunings(track.engine, track.channel);
	REQUIRE(found.size() == 2);
	for (const auto& [position, pitch, value] : found)
	{
		CHECK(position == 0);
		CHECK(value == Catch::Approx(pitch == 60 ? cents[0] : cents[1]).margin(0.01));
	}
}

TEST_CASE("Hermode tuning adds its offsets to live notes' own tuning", "[integration]")
{
	ModifiedTrack track;
	run(track.client, "project.set", {{"hmtType", "classic"}, {"hmtDepth", 100}});
	track.modify({{"applyTuning", true}, {"useForAnalysis", true}});
	run(track.client, "noteExpression.set",
		{{"track", track.track},
			{"inputs", {{{"type", "tuning"}, {"input", "pitchBend"}, {"min", -12.0}, {"max", 12.0}}}}});
	run(track.client, "midi.capture", {{"start", true}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(10, {0x90, 60, 100})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(70, {0x90, 67, 100})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(130, {0xE0, 127, 127})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	const midi::HmtNote hm[2] = {{60, true, true}, {67, true, true}};
	std::array<double, 2> cents{};
	midi::hermodeOffsets(hm, 2, midi::HmtType::Classic, 100, nullptr, cents.data());
	const auto bytesOf = [](double semitones)
	{
		const uint32_t bend = midi::pitchBendToMidi1(midi::semitonesToBend(semitones, midi::g_mpePitchRange));
		return std::vector<int64_t>{
			130, 0xE0, static_cast<int64_t>(bend & 0x7FU), static_cast<int64_t>((bend >> 7U) & 0x7FU)};
	};
	std::vector<std::vector<int64_t>> found;
	for (const std::vector<int64_t>& each : captured(track.client))
		if (each.size() == 4 && each[0] == 130 && each[1] == 0xE0)
			found.push_back(each);
	const std::vector<std::vector<int64_t>> expected = {
		bytesOf(12.0 + (cents[0] / 100.0)), bytesOf(12.0 + (cents[1] / 100.0))};
	CHECK(found == expected);
}

TEST_CASE("Hermode tuning leaves held live notes' tuning alone when another note is released", "[integration]")
{
	ModifiedTrack track;
	run(track.client, "project.set", {{"hmtType", "classic"}, {"hmtDepth", 100}});
	track.modify({{"applyTuning", true}, {"useForAnalysis", true}});
	run(track.client, "midi.capture", {{"start", true}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(10, {0x90, 60, 100})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(70, {0x90, 67, 100})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", {message(130, {0x80, 60, 0})}}});
	run(track.client, "audio.render", {{"frames", 64}});
	for (const std::vector<int64_t>& each : captured(track.client))
		if (each.size() > 1 && each[1] == 0xE0)
			CHECK(each[0] < 130);
}

TEST_CASE("Hermode tuning analyzes tracks that another track's solo silences", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json piano = run(client, "track.add", {{"type", "instrument"}});
	const Json synth = run(client, "track.add", {{"type", "instrument"}});
	const uint64_t pianoTrack = piano.at("track").at("id").get<uint64_t>();
	const uint64_t synthTrack = synth.at("track").at("id").get<uint64_t>();
	const uint64_t synthChannel = synth.at("channel").at("id").get<uint64_t>();
	const uint64_t pianoPart =
		run(client, "midiPart.add", {{"track", pianoTrack}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t synthPart =
		run(client, "midiPart.add", {{"track", synthTrack}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	run(client, "note.add",
		{{"part", pianoPart},
			{"notes", {{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}}}}});
	run(client, "note.add",
		{{"part", synthPart},
			{"notes", {{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 67}, {"velocity", 0.5}}}}});
	run(client, "channel.set", {{"channel", piano.at("channel").at("id")}, {"modifiers", {{"useForAnalysis", true}}}});
	run(client, "channel.set", {{"channel", synthChannel}, {"modifiers", {{"applyTuning", true}}}});
	run(client, "project.set", {{"hmtType", "classic"}, {"hmtDepth", 100}});
	std::vector<std::tuple<int64_t, int, double>> played = tunings(engine, synthChannel);
	REQUIRE(played.size() == 1);
	const double tuned = std::get<2>(played[0]);
	CHECK(tuned > 1.8);
	CHECK(tuned < 1.955);
	run(client, "channel.set", {{"channel", synthChannel}, {"solo", true}});
	played = tunings(engine, synthChannel);
	REQUIRE(played.size() == 1);
	CHECK(std::get<2>(played[0]) == Catch::Approx(tuned).margin(0.001));
}

TEST_CASE("Hermode tuning analyzes a solo-silenced MIDI track's notes", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json analysis = run(client, "track.add", {{"type", "midi"}});
	const Json synth = run(client, "track.add", {{"type", "instrument"}});
	const uint64_t analysisTrack = analysis.at("track").at("id").get<uint64_t>();
	const uint64_t analysisChannel = analysis.at("channel").at("id").get<uint64_t>();
	const uint64_t synthTrack = synth.at("track").at("id").get<uint64_t>();
	const uint64_t synthChannel = synth.at("channel").at("id").get<uint64_t>();
	const uint64_t analysisPart =
		run(client, "midiPart.add", {{"track", analysisTrack}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t synthPart =
		run(client, "midiPart.add", {{"track", synthTrack}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	run(client, "note.add",
		{{"part", analysisPart},
			{"notes", {{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}}}}});
	run(client, "note.add",
		{{"part", synthPart},
			{"notes", {{{"position", 0}, {"length", 2 * g_beatTicks}, {"pitch", 67}, {"velocity", 0.5}}}}});
	run(client, "channel.set", {{"channel", analysisChannel}, {"modifiers", {{"useForAnalysis", true}}}});
	run(client, "channel.set", {{"channel", synthChannel}, {"modifiers", {{"applyTuning", true}}}});
	run(client, "project.set", {{"hmtType", "classic"}, {"hmtDepth", 100}});
	const auto before = tunings(engine, analysisChannel);
	REQUIRE(tunings(engine, synthChannel).size() == 1);
	run(client, "channel.set", {{"channel", synthChannel}, {"solo", true}});
	const auto played = tunings(engine, synthChannel);
	REQUIRE(played.size() == 1);
	CHECK(std::get<2>(played[0]) > 1.8);
	CHECK(std::get<2>(played[0]) < 1.955);
	CHECK(tunings(engine, analysisChannel).empty());
	CHECK(before.empty());
}

TEST_CASE("Freeze MIDI Modifiers keeps Hermode tuning's switches", "[integration]")
{
	ModifiedTrack track;
	const Json defaults = channelOf(track).at("modifiers");
	track.add({{60, 100}});
	track.modify({{"applyTuning", true}, {"useForAnalysis", true}});
	const Json switchOnly = channelOf(track).at("modifiers");
	// Only Hermode tuning's switches are on: nothing to freeze, and they stay.
	CHECK(freeze(track).at("changedParts").empty());
	CHECK(channelOf(track).at("modifiers") == switchOnly);
	// Another modifier is frozen; the switches stay.
	track.modify({{"transpose", 3}});
	const Json result = freeze(track);
	CHECK(result.at("changedParts") == Json({track.part}));
	Json expected = defaults;
	expected["applyTuning"] = true;
	expected["useForAnalysis"] = true;
	CHECK(channelOf(track).at("modifiers") == expected);
}
