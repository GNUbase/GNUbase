// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/sequencer.h"
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/midivalues.h"
#include "engine/plugins/effectevents.h"
#include "engine/processors/midieffects.h"
#include "platform/log.h"
#include "platform/rt/realtime.h"
#include "plugin/checkedplugin.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	// 120 BPM at 48 kHz: a beat is 24000 samples, a sixteenth 6000.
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

	Json message(int64_t position, std::vector<int> bytes)
	{
		return Json{{"position", position}, {"bytes", std::move(bytes)}};
	}

	// An instrument track playing the note probe, with a part of four beats from 0.
	struct EffectTrack
	{
		explicit EffectTrack(int blockSize = 64) : engine(gnubase::audio::makeBackends())
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 1}});
			const Json added = run(client, "track.add", {{"type", "instrument"}});
			channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
			track = added.at("track").at("id").get<ObjectId>();
			part = run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_beatTicks}})
					   .at("part")
					   .at("id")
					   .get<ObjectId>();
			run(client, "midi.capture", {{"start", true}});
		}

		// Adds notes to the part: position and length in beats, pitch and MIDI 1.0 velocity.
		void add(const std::vector<std::vector<double>>& notes)
		{
			Json list = Json::array();
			for (const std::vector<double>& note : notes)
				list.push_back({{"position", static_cast<int64_t>(note[0] * g_beatTicks)},
					{"length", static_cast<int64_t>(note[1] * g_beatTicks)}, {"pitch", static_cast<int>(note[2])},
					{"velocity", note[3] / 127.0}});
			run(client, "note.add", {{"part", part}, {"notes", std::move(list)}});
		}

		Json set(const char* section, Json rack, ObjectId on = 0)
		{
			return run(client, "channel.set", {{"channel", on == 0 ? channel : on}, {section, std::move(rack)}})
				.at("channel")
				.at(section);
		}

		void inject(std::vector<Json> messages)
		{
			run(client, "midi.inject", {{"channel", channel}, {"messages", std::move(messages)}});
		}

		// Renders in steps of at most a second, as audio.render takes.
		void render(int64_t frames)
		{
			for (; frames > 0; frames -= 48000)
				run(client, "audio.render", {{"frames", std::min<int64_t>(frames, 48000)}});
		}

		// What the instruments played since the last call, a line per message: its position and its bytes in hex.
		std::string captured() { return capturedBy()[0]; }

		// The same by instrument track channel, and all of it at 0.
		std::map<ObjectId, std::string> capturedBy()
		{
			std::map<ObjectId, std::string> texts;
			const Json capture = run(client, "midi.capture");
			for (const Json& c : capture.at("captured"))
			{
				std::string text = std::to_string(c.at("position").get<int64_t>());
				for (const int byte : c.at("bytes").get<std::vector<int>>())
				{
					char hex[4] = {};
					std::snprintf(hex, sizeof hex, " %02x", byte);
					text += hex;
				}
				text += "\n";
				texts[0] += text;
				texts[c.at("channel").get<ObjectId>()] += text;
			}
			return texts;
		}

		// Adds an instrument track playing the note probe; returns its channel.
		ObjectId addInstrument()
		{
			const ObjectId added =
				run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", added}, {"instrument", "noteProbe"}});
			return added;
		}

		Engine engine;
		Client client{engine};
		ObjectId channel = 0;
		ObjectId track = 0;
		ObjectId part = 0;
	};

	Json slot(const char* effect, Json parameters = Json::object())
	{
		return {{"effect", effect}, {"parameters", std::move(parameters)}};
	}

	void checkGolden(const std::string& name, const std::string& text)
	{
		const std::string report = gnubase::test::compareTextWithGolden(name, text);
		INFO(report);
		CHECK(report.empty());
	}

	// C4, E4 and G4 played into the track at frame 0 in the order E, C, G, released at frame 48000.
	void playChord(EffectTrack& track)
	{
		track.inject({message(0, {0x90, 64, 100}), message(0, {0x90, 60, 80}), message(0, {0x90, 67, 90}),
			message(48000, {0x80, 64, 64}), message(48000, {0x80, 60, 64}), message(48000, {0x80, 67, 64})});
	}
}

TEST_CASE("midiEffect.list lists the built-in MIDI effects with their parameters", "[integration]")
{
	EffectTrack track;
	const Json effects = run(track.client, "midiEffect.list").at("effects");
	REQUIRE(effects.size() == 3);
	CHECK(effects[0].at("id") == "arpeggiator");
	CHECK(effects[1].at("id") == "chordGenerator");
	CHECK(effects[2].at("id") == "transformer");
	const Json& mode = effects[0].at("parameters")[0];
	CHECK(mode.at("key") == "mode");
	CHECK(mode.at("options") == Json{"Up", "Down", "Up/Down", "As played"});
	for (const processors::BuiltinInfo& info : processors::midiEffects())
		for (size_t i = 0; i < info.parameters.size(); ++i)
			CHECK(info.parameters[i].id == i);
}

TEST_CASE("the sequencer remembers the automated values of every MIDI effect's parameters", "[unit]")
{
	// A parameter beyond them would play its static value in a new instance of its effect.
	for (const processors::BuiltinInfo& info : processors::midiEffects())
		for (const processors::ParameterInfo& parameter : info.parameters)
		{
			INFO(info.id << " " << parameter.name);
			CHECK(parameter.id < MidiSequencer::g_automated);
		}
}

TEST_CASE("the arpeggiator plays the held notes in each mode at its rate, gate and octaves", "[integration]")
{
	std::string text;
	for (const char* mode : {"Up", "Down", "Up/Down", "As played"})
	{
		EffectTrack track;
		track.set("midiInserts",
			{{"slots", {slot("arpeggiator", {{"mode", mode}, {"rate", "1/16"}, {"gate", 50}, {"octaves", 2}})}}});
		playChord(track);
		track.render(50000);
		text += std::string("# ") + mode + "\n" + track.captured();
	}
	checkGolden("midi-effect-arpeggiator", text);
}

TEST_CASE("the chord generator plays a chord for every note, shared pitches once", "[integration]")
{
	EffectTrack track;
	track.set("midiInserts", {{"slots", {slot("chordGenerator", {{"chord", "Major"}})}}});
	track.inject({message(100, {0x90, 60, 100})});
	track.render(1000);
	// A new chord while C sounds: its note-off still ends the major chord, and E minor shares E and G with it.
	track.set("midiInserts", {{"slots", {slot("chordGenerator", {{"chord", "Minor"}})}}});
	track.inject({message(1100, {0x90, 64, 90}), message(1200, {0x80, 60, 64}), message(1300, {0x80, 64, 64}),
		message(1400, {0x90, 127, 70}), message(1500, {0x80, 127, 64})});
	track.render(1000);
	checkGolden("midi-effect-chord-generator", track.captured());
}

TEST_CASE("the chord generator plays the chords of single keys", "[integration]")
{
	// Reference manual p. 1336 (#3372).
	EffectTrack track;
	Json generator = slot("chordGenerator", {{"chord", "Power"}});
	generator["chords"] = {{{"key", 60}, {"chord", "Am"}, {"pitches", {45, 57, 60, 64}}},
		{{"key", 61}, {"chord", "F"}, {"pitches", {41, 57, 60, 65}}}};
	CHECK(track.set("midiInserts", {{"slots", {generator}}}).at("slots")[0].at("chords") == generator.at("chords"));
	// A and C sound until the second chord, which shares them, ends; a key without a chord plays the chosen one. What a
	// shared note gets from the key that is left goes to it.
	track.inject({message(10, {0x90, 60, 100}), message(20, {0x90, 61, 90}), message(25, {0xA0, 61, 50}),
		message(30, {0x80, 60, 64}), message(40, {0x80, 61, 64}), message(50, {0x90, 62, 80}),
		message(60, {0x80, 62, 64})});
	track.render(100);
	CHECK(track.captured() ==
		"10 90 2d 64\n10 90 39 64\n10 90 3c 64\n10 90 40 64\n"
		"20 90 29 5a\n20 90 41 5a\n"
		"25 a0 29 32\n25 a0 41 32\n"
		"30 80 2d 40\n30 a0 39 32\n30 a0 3c 32\n30 80 40 40\n"
		"40 80 29 40\n40 80 39 40\n40 80 3c 40\n40 80 41 40\n"
		"50 90 3e 50\n50 90 45 50\n60 80 3e 40\n60 80 45 40\n");

	// A key on each side holds the pitch that the released one started: the one below gets it.
	generator["chords"] = {{{"key", 59}, {"chord", "C"}, {"pitches", {60}}},
		{{"key", 60}, {"chord", "C"}, {"pitches", {60}}}, {{"key", 61}, {"chord", "C"}, {"pitches", {60}}}};
	track.set("midiInserts", {{"slots", {generator}}});
	track.inject({message(110, {0x90, 60, 100}), message(111, {0x90, 61, 90}), message(112, {0x90, 59, 80}),
		message(113, {0xA0, 59, 20}), message(114, {0xA0, 61, 30}), message(120, {0x80, 60, 64}),
		message(130, {0x80, 59, 64}), message(140, {0x80, 61, 64})});
	track.render(100);
	CHECK(track.captured() == "110 90 3c 64\n120 a0 3c 14\n130 a0 3c 1e\n140 80 3c 40\n");

	// Without its chords the key plays the chosen chord again.
	const Json set = track.set("midiInserts", {{"slots", {{{"chords", Json::array()}}}}});
	CHECK(!set.at("slots")[0].contains("chords"));
	track.inject({message(210, {0x90, 60, 100}), message(220, {0x80, 60, 64})});
	track.render(100);
	CHECK(track.captured() == "210 90 3c 64\n210 90 43 64\n220 80 3c 40\n220 80 43 40\n");

	// Only the chord generator has chords, on MIDI notes.
	const auto refused = [&track](const Json& slot)
	{
		return !track.client.call("channel.set", {{"channel", track.channel}, {"midiInserts", {{"slots", {slot}}}}})
					.ok();
	};
	Json arpeggiator = slot("arpeggiator");
	arpeggiator["chords"] = generator.at("chords");
	CHECK(refused(arpeggiator));
	generator["chords"][0]["pitches"] = {200};
	CHECK(refused(generator));
	generator["chords"] = {{{"key", 60}}};
	CHECK(refused(generator));
}

TEST_CASE(
	"the transformer changes the notes that meet its condition, note-offs where their note-ons went", "[integration]")
{
	std::string text;
	const std::vector<std::pair<const char*, Json>> settings = {
		{"velocity below 64 up an octave",
			{{"condition", "Velocity"}, {"maximum", 63}, {"action", "Transpose"}, {"value", 12}}},
		{"pitch from 62 deleted", {{"condition", "Pitch"}, {"minimum", 62}, {"action", "Delete"}}},
		{"all set to velocity 30", {{"action", "Set velocity"}, {"value", 30}}},
		{"all 20 louder", {{"action", "Add velocity"}, {"value", 20}}},
		{"channel 1 to channel 3", {{"condition", "Channel"}, {"maximum", 1}, {"action", "Set channel"}, {"value", 3}}},
	};
	for (const auto& [name, parameters] : settings)
	{
		EffectTrack track;
		track.set("midiInserts", {{"slots", {slot("transformer", parameters)}}});
		track.inject({message(10, {0x90, 60, 50}), message(20, {0x91, 62, 120}), message(30, {0xA0, 60, 40}),
			message(40, {0xB0, 1, 99}), message(50, {0x80, 60, 64}), message(60, {0x81, 62, 64})});
		track.render(128);
		text += std::string("# ") + name + "\n" + track.captured();
	}
	checkGolden("midi-effect-transformer", text);
}

TEST_CASE("inserts run in order on the part's notes, and sends play beside them, before or after the inserts",
	"[integration]")
{
	std::string text;
	for (const bool pre : {false, true})
	{
		EffectTrack track;
		track.add({{0, 1, 60, 100}, {2, 1, 62, 80}});
		track.set("midiInserts",
			{{"slots",
				{slot("chordGenerator", {{"chord", "Major"}}),
					slot("arpeggiator", {{"rate", "1/8"}, {"gate", 100}})}}});
		track.set(
			"midiSends", {{"pre", pre}, {"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 24}})}}});
		run(track.client, "transport.play");
		track.render(4 * g_beat);
		text += std::string("# sends ") + (pre ? "pre" : "post") + "\n" + track.captured();
	}
	checkGolden("midi-effect-inserts-and-sends", text);
}

TEST_CASE("slots that are off, a bypassed section and an empty slot play the events as they are", "[integration]")
{
	EffectTrack plain;
	plain.inject({message(10, {0x90, 60, 100}), message(30, {0x80, 60, 64})});
	plain.render(64);
	const std::string expected = plain.captured();

	const Json transpose = slot("transformer", {{"value", 7}});
	for (const Json& rack : {Json{{"slots", {{{"effect", "transformer"}, {"on", false}}}}},
			 Json{{"bypass", true}, {"slots", {transpose}}}, Json{{"slots", {slot("")}}}})
	{
		EffectTrack track;
		track.set("midiInserts", rack);
		track.set("midiSends", rack);
		track.inject({message(10, {0x90, 60, 100}), message(30, {0x80, 60, 64})});
		track.render(64);
		CHECK(track.captured() == expected);
	}
}

TEST_CASE("an arpeggio plays the same for every block size", "[integration]")
{
	std::string first;
	for (const int blockSize : {64, 999})
	{
		EffectTrack track(blockSize);
		track.add({{0, 2, 60, 100}, {0, 2, 64, 100}, {1, 2, 67, 100}});
		track.set("midiInserts", {{"slots", {slot("arpeggiator", {{"mode", "Up/Down"}, {"gate", 30}})}}});
		run(track.client, "transport.play");
		track.render(4 * g_beat);
		const std::string text = track.captured();
		if (first.empty())
			first = text;
		CHECK(text == first);
	}
	CHECK(!first.empty());
}

TEST_CASE("changing the effects while their notes sound ends those notes", "[integration]")
{
	EffectTrack track;
	track.set("midiInserts", {{"slots", {slot("chordGenerator")}}});
	track.inject({message(10, {0x90, 60, 100})});
	track.render(64);
	track.set("midiInserts", {{"slots", {slot("")}}});
	track.render(64);
	track.inject({message(200, {0x80, 60, 64})});
	track.render(128);
	CHECK(track.captured() ==
		"10 90 3c 64\n10 90 40 64\n10 90 43 64\n64 80 3c 00\n64 80 40 00\n64 80 43 00\n"
		"200 80 3c 40\n");
}

TEST_CASE("a MIDI track's effects apply to its events, the instrument track's only to its own", "[integration]")
{
	EffectTrack track;
	const ObjectId midi = run(track.client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	run(track.client, "channel.set", {{"channel", midi}, {"output", track.channel}});
	track.set("midiInserts", {{"slots", {slot("transformer", {{"value", 12}})}}});
	track.set("midiInserts", {{"slots", {slot("transformer", {{"value", 1}})}}}, midi);
	run(track.client, "midi.inject", {{"channel", midi}, {"messages", {message(10, {0x90, 60, 100})}}});
	track.inject({message(20, {0x90, 60, 100})});
	track.render(64);
	CHECK(track.captured() == "10 90 3d 64\n20 90 48 64\n");
}

TEST_CASE("a MIDI track routed away from an instrument ends the notes its effects played there", "[integration]")
{
	EffectTrack track;
	const ObjectId midi = run(track.client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	run(track.client, "channel.set", {{"channel", midi}, {"output", track.channel}});
	track.set("midiInserts", {{"slots", {slot("chordGenerator", {{"chord", "Major"}})}}}, midi);
	run(track.client, "midi.inject", {{"channel", midi}, {"messages", {message(10, {0x90, 60, 100})}}});
	track.render(64);
	run(track.client, "channel.set", {{"channel", midi}, {"output", 0}});
	track.render(64);
	CHECK(track.captured() == "10 90 3c 64\n10 90 40 64\n10 90 43 64\n64 80 3c 00\n64 80 40 00\n64 80 43 00\n");
}

TEST_CASE("merging with Include Inserts and Include Sends plays what the track's MIDI effects played", "[integration]")
{
	// The effects run in time and play the notes as the sequencer sends them to them.
	struct Case
	{
		const char* name;
		std::vector<std::vector<double>> notes;
		Json inserts;
		Json sends;
	};
	const Json octaveSend = {{"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 12}})}}};
	const std::vector<Case> cases = {
		{"an arpeggio, a chord for each of its notes and a send an octave higher",
			{{0, 1, 60, 100}, {0, 1, 64, 90}, {2, 1.5, 67, 80}},
			{{"slots",
				{slot("arpeggiator", {{"mode", "Up/Down"}, {"rate", "1/8"}, {"gate", 30}}),
					slot("chordGenerator", {{"chord", "Power"}})}}},
			octaveSend},
		// The second note of a pitch ends the first, and its end counts.
		{"two notes of one pitch that overlap, and one within another",
			{{0, 1, 60, 100}, {0.3, 1, 60, 90}, {2, 1.5, 62, 80}, {2.2, 0.5, 62, 70}},
			{{"slots", {slot("chordGenerator", {{"chord", "Power"}}), slot("arpeggiator", {{"rate", "1/8"}})}}},
			octaveSend},
		// Notes at one position by pitch, not as they were added; one shorter than a sample doesn't play, and doesn't
		// end a longer note of its pitch either.
		{"notes at one position and one shorter than a sample",
			{{0, 1, 67, 100}, {0, 1, 60, 90}, {2, 1.0 / 200000, 64, 80}, {3, 0.9, 62, 70},
				{3.25, 1.0 / 200000, 62, 60}},
			{{"slots", {slot("arpeggiator", {{"mode", "As played"}, {"rate", "1/8"}})}}}, Json()},
	};
	for (const Case& each : cases)
		DYNAMIC_SECTION(each.name)
		{
			const auto setUp = [&each](EffectTrack& track)
			{
				track.add(each.notes);
				track.set("midiInserts", each.inserts);
				if (!each.sends.is_null())
					track.set("midiSends", each.sends);
			};
			EffectTrack played;
			setUp(played);
			run(played.client, "transport.play");
			played.render(4 * g_beat);
			const std::string expected = played.captured();
			REQUIRE(!expected.empty());

			// Merged onto a new MIDI track that plays into the instrument, whose own effects don't apply to it, with
			// the track's part muted.
			EffectTrack merged;
			setUp(merged);
			const Json changes = run(merged.client, "midi.merge",
				{{"start", 0}, {"end", 4 * g_beat}, {"tracks", {merged.track}}, {"includeInserts", true},
					{"includeSends", true}});
			REQUIRE(changes.at("tracks").size() == 1);
			run(merged.client, "event.set", {{"events", {merged.part}}, {"mute", true}});
			run(merged.client, "transport.play");
			merged.render(4 * g_beat);
			CHECK(merged.captured() == expected);
		}
}

TEST_CASE("an articulation map's key switches go past the MIDI inserts", "[integration]")
{
	EffectTrack track;
	const Json map = run(track.client, "articulationMap.add",
		{{"name", "Strings"},
			{"slots",
				{{{"name", "Arco"}, {"outputs", {{{"status", "note"}, {"data1", 24}, {"data2", 100}}}}},
					{{"name", "Pizzicato"}, {"trigger", 37},
						{"outputs", {{{"status", "note"}, {"data1", 25}, {"data2", 100}}}}}}}});
	run(track.client, "track.set", {{"track", track.track}, {"articulationMap", map.at("map").at("id")}});
	track.add({{1, 1, 60, 64}});
	track.set("midiInserts", {{"slots", {slot("chordGenerator", {{"chord", "Octave"}}), slot("transformer")}}});
	run(track.client, "transport.play");
	track.render(3 * g_beat);
	CHECK(track.captured() ==
		"23999 90 18 64\n24000 80 18 00\n24000 90 3c 40\n24000 90 48 40\n48000 80 3c 00\n48000 80 48 00\n");
	// Those that a remote trigger played into the track selects, too.
	run(track.client, "transport.stop");
	track.render(64);
	run(track.client, "midi.capture");
	const auto position = run(track.client, "audio.get").at("position").get<int64_t>();
	track.inject({message(position, {0x90, 37, 100})});
	track.render(64);
	const std::string at = std::to_string(position);
	CHECK(track.captured() == at + " 90 19 64\n" + at + " 80 19 00\n");
}

TEST_CASE("merging through the MIDI effects keeps the per-note expression and attributes of the notes they play",
	"[integration]")
{
	// An attribute whose sound slot plays its notes a semitone higher, so that it shows in what plays; the merged
	// notes keep it and the new track's map plays the slot after the effects, as playback did before them (#2000).
	const auto setUp = [](EffectTrack& track)
	{
		const Json map = run(track.client, "articulationMap.add",
			{{"name", "Strings"}, {"articulations", {{{"name", "Accent"}, {"type", "attribute"}, {"group", 0}}}},
				{"slots",
					{{{"name", "Normal"}}, {{"name", "Accent"}, {"articulations", {"Accent"}}, {"transpose", 1}}}}});
		run(track.client, "track.set", {{"track", track.track}, {"articulationMap", map.at("map").at("id")}});
		run(track.client, "note.add",
			{{"part", track.part},
				{"notes",
					{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}, {"channel", 2},
						{"articulations", {"Accent"}},
						{"expressions",
							{{{"type", "tuning"}, {"position", g_beatTicks / 4}, {"value", 12.0}},
								{{"type", "tuning"}, {"position", g_beatTicks / 2}, {"value", -3.0}}}}}}}});
		track.set("midiInserts", {{"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 12}})}}});
		track.set("midiSends", {{"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 24}})}}});
	};
	EffectTrack played;
	setUp(played);
	run(played.client, "transport.play");
	played.render(2 * g_beat);
	const std::string expected = played.captured();
	// The note through the insert and through the send to the track's own instrument, each a semitone higher by its
	// slot and with its bends, which as MIDI 1.0 are its channel's.
	REQUIRE(expected ==
		"0 e2 00 40\n0 92 49 40\n0 e2 00 40\n0 92 61 40\n6000 e2 00 50\n6000 e2 00 50\n12000 e2 00 3c\n"
		"12000 e2 00 3c\n24000 82 49 00\n24000 82 61 00\n");

	EffectTrack merged;
	setUp(merged);
	run(merged.client, "midi.merge",
		{{"start", 0}, {"end", 4 * g_beat}, {"tracks", {merged.track}}, {"includeInserts", true},
			{"includeSends", true}});
	run(merged.client, "event.set", {{"events", {merged.part}}, {"mute", true}});
	run(merged.client, "transport.play");
	merged.render(2 * g_beat);
	CHECK(merged.captured() == expected);
}

TEST_CASE("Merge MIDI in Loop keeps MIDI note expressions through inserts and sends", "[integration]")
{
	// A send's poly pressure becomes a controller event, while the original note can keep its own point. Their
	// messages can arrive in either order at the same sample on different keys; their times and bytes must match.
	const auto messages = [](const std::string& capture)
	{
		std::istringstream stream(capture);
		std::vector<std::string> lines;
		for (std::string line; std::getline(stream, line);)
			lines.push_back(std::move(line));
		std::sort(lines.begin(), lines.end());
		return lines;
	};
	struct Case
	{
		const char* name;
		bool inserts;
		bool sends;
		bool pre;
	};
	const std::vector<Case> cases = {{"insert", true, false, false}, {"send", false, true, false},
		{"post send after an insert", true, true, false}, {"pre send before an insert", true, true, true}};
	for (const Case& each : cases)
		DYNAMIC_SECTION(each.name)
		{
			const auto setUp = [&each](EffectTrack& track)
			{
				const Json expressions = {{{"type", "cc0"}, {"position", g_beatTicks / 8}, {"value", 0.5}},
					{{"type", "cc74"}, {"position", g_beatTicks / 4}, {"value", 0.5}},
					{{"type", "pitchBend"}, {"position", 3 * g_beatTicks / 8}, {"value", 0.5}},
					{{"type", "aftertouch"}, {"position", g_beatTicks / 2}, {"value", 0.5}},
					{{"type", "polyPressure"}, {"position", 3 * g_beatTicks / 4}, {"value", 0.5}},
					{{"type", "cc127"}, {"position", 7 * g_beatTicks / 8}, {"value", 0.5}},
					{{"type", "cc1"}, {"position", g_beatTicks}, {"value", 1.0}}};
				const Json note = {{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"channel", 2}, {"expressions", expressions}};
				run(track.client, "note.add", {{"part", track.part}, {"notes", Json::array({note})}});
				if (each.inserts)
					track.set(
						"midiInserts", {{"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 12}})}}});
				if (each.sends)
					track.set("midiSends",
						{{"pre", each.pre},
							{"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 24}})}}});
			};
			EffectTrack played;
			setUp(played);
			run(played.client, "transport.play");
			played.render(2 * g_beat);
			const std::string expected = played.captured();
			CHECK_THAT(expected, ContainsSubstring("3000 b2 00 40"));
			CHECK_THAT(expected, ContainsSubstring("6000 b2 4a 40"));
			CHECK_THAT(expected, ContainsSubstring("9000 e2 00 40"));
			CHECK_THAT(expected, ContainsSubstring("12000 d2 40"));
			CHECK_THAT(expected, ContainsSubstring("18000 a2 "));
			CHECK_THAT(expected, ContainsSubstring("21000 b2 7f 40"));
			CHECK_THAT(expected, !ContainsSubstring(" b2 01 "));

			EffectTrack merged;
			setUp(merged);
			run(merged.client, "midi.merge",
				{{"start", 0}, {"end", 2 * g_beat}, {"tracks", {merged.track}}, {"includeInserts", each.inserts},
					{"includeSends", each.sends}});
			run(merged.client, "event.set", {{"events", {merged.part}}, {"mute", true}});
			run(merged.client, "transport.play");
			merged.render(2 * g_beat);
			CHECK(messages(merged.captured()) == messages(expected));
		}
}

TEST_CASE("Merge MIDI in Loop keeps channel controllers once through an own-output send without notes", "[integration]")
{
	const auto setUp = [](EffectTrack& track)
	{
		run(track.client, "controller.add",
			{{"part", track.part},
				{"controllers",
					{{{"position", g_beatTicks / 4}, {"type", "controller"}, {"number", 74}, {"value", 0.5}}}}});
		track.set("midiInserts", {{"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 12}})}}});
		track.set("midiSends", {{"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 24}})}}});
	};
	EffectTrack played;
	setUp(played);
	run(played.client, "transport.play");
	played.render(g_beat);
	const std::string expected = played.captured();
	CHECK_THAT(expected, ContainsSubstring("6000 b0 4a 40"));

	EffectTrack merged;
	setUp(merged);
	run(merged.client, "midi.merge",
		{{"start", 0}, {"end", g_beat}, {"tracks", {merged.track}}, {"includeInserts", true}, {"includeSends", true}});
	run(merged.client, "event.set", {{"events", {merged.part}}, {"mute", true}});
	run(merged.client, "transport.play");
	merged.render(g_beat);
	CHECK(merged.captured() == expected);
}

TEST_CASE("merging with Include Inserts plays the controllers and poly pressure into the MIDI inserts with the notes",
	"[integration]")
{
	// The sequencer sends a part's controllers through the inserts with its notes, its poly pressure on the key that
	// playback presses (#2186): a note's through the part's transpose, else moved by it. Pressure at its note's start
	// reaches the inserts before the note-on, so the transformer doesn't move it; the pressure of a note that doesn't
	// play is left out.
	struct Case
	{
		const char* name;
		Json inserts;
		std::vector<const char*> pressed; // what the pressure plays as, which the merged part has to play too
	};
	const std::vector<Case> cases = {
		{"poly pressure of a transposed part through an insert that keeps the pitches",
			{{"slots", {slot("transformer", {{"action", "Set velocity"}, {"value", 90}})}}}, {" a0 3e ", " a0 48 "}},
		// The transformer moves the pressure of the notes it transposes with them, the one without a note stays.
		{"a transformer insert that moves the notes' poly pressure with them",
			{{"slots", {slot("transformer", {{"action", "Transpose"}, {"value", 12}})}}},
			{"0 a0 3e ", " a0 4a ", " a0 48 "}},
	};
	for (const Case& each : cases)
		DYNAMIC_SECTION(each.name)
		{
			const auto setUp = [&each](EffectTrack& track)
			{
				track.add({{0, 2, 60, 100}});
				run(track.client, "note.add",
					{{"part", track.part},
						{"notes",
							{{{"position", 2 * g_beatTicks}, {"length", g_beatTicks}, {"pitch", 64}, {"velocity", 0.5},
								{"probability", 0.0}}}}});
				run(track.client, "controller.add",
					{{"part", track.part},
						{"controllers",
							{{{"position", 0}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.5}},
								{{"position", g_beatTicks / 2}, {"type", "controller"}, {"number", 1}, {"value", 0.5}},
								{{"position", 5 * g_beatTicks / 2}, {"type", "polyPressure"}, {"number", 64},
									{"value", 0.5}},
								{{"position", g_beatTicks}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.25}},
								{{"position", g_beatTicks}, {"type", "polyPressure"}, {"number", 70}, {"value", 0.75}},
								{{"position", 3 * g_beatTicks}, {"type", "pitchBend"}, {"value", 0.75}}}}});
				run(track.client, "midiPart.set", {{"part", track.part}, {"transpose", 2}});
				track.set("midiInserts", each.inserts);
			};
			EffectTrack played;
			setUp(played);
			run(played.client, "transport.play");
			played.render(4 * g_beat);
			const std::string expected = played.captured();
			for (const char* pressure : each.pressed)
				CHECK_THAT(expected, ContainsSubstring(pressure));
			CHECK_THAT(expected, ContainsSubstring(" b0 01 "));
			CHECK_THAT(expected, ContainsSubstring(" e0 "));
			CHECK_THAT(expected, !ContainsSubstring(" a0 42 ") && !ContainsSubstring(" a0 4e "));

			EffectTrack merged;
			setUp(merged);
			run(merged.client, "midi.merge",
				{{"start", 0}, {"end", 4 * g_beat}, {"tracks", {merged.track}}, {"includeInserts", true}});
			run(merged.client, "event.set", {{"events", {merged.part}}, {"mute", true}});
			run(merged.client, "transport.play");
			merged.render(4 * g_beat);
			CHECK(merged.captured() == expected);
		}
}

TEST_CASE("the arpeggiator returns when its output is full, and ends its note once there is room", "[unit]")
{
	using namespace gnubase::engine::graph;
	EventBuffer in(4);
	EventBuffer out(1);
	TransportBlock transport;
	transport.tempo = 120.0;
	const std::shared_ptr<processors::MidiEffect> arpeggiator = processors::createMidiEffect("arpeggiator");
	arpeggiator->prepareFor(48000.0, 48000);
	for (const int key : {60, 64})
	{
		ProcessEvent note;
		note.type = ProcessEvent::Type::NoteOn;
		note.key = static_cast<uint8_t>(key);
		note.velocity = 0x8000;
		in.add(note);
	}
	// A sixteenth is 6000 frames: a block of a second holds eight steps, each with a note-on and a note-off.
	arpeggiator->process({nullptr, 0, 48000, in, out, transport});
	REQUIRE(out.size() == 1);
	CHECK(out.begin()->type == ProcessEvent::Type::NoteOn);
	CHECK(out.begin()->key == 60);
	in.clear();
	out.clear();
	arpeggiator->process({nullptr, 0, 48000, in, out, transport});
	REQUIRE(out.size() == 1);
	CHECK(out.begin()->type == ProcessEvent::Type::NoteOff);
	CHECK(out.begin()->key == 60);
	CHECK(out.begin()->offset == 0);
	for (int block = 0; block < 4; ++block)
	{
		out.clear();
		arpeggiator->process({nullptr, 0, 48000, in, out, transport});
		CHECK(out.size() == 1);
	}
}

namespace
{
	using graph::EventBuffer;
	using graph::ProcessEvent;

	ProcessEvent noteAt(ProcessEvent::Type type, uint32_t offset, int key, uint8_t channel = 0)
	{
		ProcessEvent note;
		note.offset = offset;
		note.type = type;
		note.channel = channel;
		note.key = static_cast<uint8_t>(key);
		note.velocity = 0x8000;
		return note;
	}

	// Follows out's notes in held, as channel * 128 + pitch.
	void follow(const EventBuffer& out, std::vector<int>& held)
	{
		for (const ProcessEvent& e : out)
		{
			const int index = (e.channel * 128) + e.key;
			if (e.type == ProcessEvent::Type::NoteOn)
				held.push_back(index);
			else if (e.type == ProcessEvent::Type::NoteOff)
				held.erase(std::remove(held.begin(), held.end(), index), held.end());
		}
	}

	// The notes out still holds after its events, as channel * 128 + pitch.
	std::vector<int> hanging(const EventBuffer& out)
	{
		std::vector<int> held;
		follow(out, held);
		return held;
	}
}

TEST_CASE("the arpeggiator skips the steps it missed with its output full instead of playing them at once", "[unit]")
{
	EventBuffer in(4);
	EventBuffer full(1);
	EventBuffer out(64);
	graph::TransportBlock transport;
	transport.tempo = 120.0;
	const std::shared_ptr<processors::MidiEffect> arpeggiator = processors::createMidiEffect("arpeggiator");
	arpeggiator->prepareFor(48000.0, 48000);
	in.add(noteAt(ProcessEvent::Type::NoteOn, 0, 60));
	in.add(noteAt(ProcessEvent::Type::NoteOn, 0, 64));
	// Eight steps of a sixteenth in a second; only the first note-on fits.
	arpeggiator->process({nullptr, 0, 48000, in, full, transport});
	in.clear();
	arpeggiator->process({nullptr, 0, 48000, in, out, transport});
	// The first note ends at once; the steps of the first block are gone, those of this one play on time.
	REQUIRE(out.size() == 17);
	CHECK(out[0].type == ProcessEvent::Type::NoteOff);
	CHECK(out[0].offset == 0);
	for (size_t i = 1; i < out.size(); i += 2)
	{
		CHECK(out[i].type == ProcessEvent::Type::NoteOn);
		CHECK(out[i].offset == (i / 2) * 6000);
		CHECK(out[i + 1].type == ProcessEvent::Type::NoteOff);
		CHECK(out[i + 1].offset == ((i / 2) * 6000) + 3000);
	}
}

TEST_CASE("an arpeggio follows a tempo ramp step by step, the same for every block size", "[integration]")
{
	std::string first;
	for (const int blockSize : {64, 999})
	{
		EffectTrack track(blockSize);
		run(track.client, "project.set", {{"tempoTrackActive", true}});
		run(track.client, "tempo.add", {{"position", 4 * g_beatTicks}, {"bpm", 240.0}, {"ramp", true}});
		track.add({{0, 4, 60, 100}, {0, 4, 64, 100}});
		track.set("midiInserts", {{"slots", {slot("arpeggiator", {{"rate", "1/32"}})}}});
		run(track.client, "transport.play");
		track.render(3 * g_beat);
		const std::string text = track.captured();
		if (first.empty())
			first = text;
		CHECK(text == first);
	}
	// The steps get shorter as the tempo rises: from 120 BPM to about 210 after three beats.
	std::vector<int64_t> starts;
	for (size_t line = 0; line < first.size(); line = first.find('\n', line) + 1)
		if (first.compare(first.find(' ', line), 3, " 90") == 0)
			starts.push_back(std::stoll(first.substr(line, first.find(' ', line) - line)));
	REQUIRE(starts.size() > 10);
	const int64_t firstStep = starts[1] - starts[0];
	const int64_t lastStep = starts.back() - starts[starts.size() - 2];
	CHECK(firstStep == 3000);
	CHECK(lastStep < firstStep * 3 / 4);
	CHECK(lastStep > firstStep / 2);
}

TEST_CASE("the chord generator and the transformer give note-offs room in a full output", "[unit]")
{
	EventBuffer in(4);
	const graph::TransportBlock transport;
	SECTION("chord generator")
	{
		// Three note-ons fill all but one place; the note-offs take the places of note-ons and the controller.
		EventBuffer out(4);
		const std::shared_ptr<processors::MidiEffect> chords = processors::createMidiEffect("chordGenerator");
		in.add(noteAt(ProcessEvent::Type::NoteOn, 0, 60));
		in.add(noteAt(ProcessEvent::Type::Controller, 5, 1));
		in.add(noteAt(ProcessEvent::Type::NoteOff, 10, 60));
		chords->process({nullptr, 0, 64, in, out, transport});
		CHECK(hanging(out).empty());
		CHECK(out[out.size() - 1].type == ProcessEvent::Type::NoteOff);
	}
	SECTION("transformer")
	{
		EventBuffer out(2);
		const std::shared_ptr<processors::MidiEffect> transformer = processors::createMidiEffect("transformer");
		transformer->setParameter(processors::Transformer::Value, 12);
		in.add(noteAt(ProcessEvent::Type::NoteOn, 0, 60));
		in.add(noteAt(ProcessEvent::Type::Controller, 5, 1));
		in.add(noteAt(ProcessEvent::Type::NoteOff, 10, 60));
		transformer->process({nullptr, 0, 64, in, out, transport});
		REQUIRE(out.size() == 2);
		CHECK(out[0].type == ProcessEvent::Type::NoteOn);
		CHECK(out[1].type == ProcessEvent::Type::NoteOff);
		CHECK(out[1].key == 72);
	}
}

TEST_CASE("a pedal release the rules pass or make takes the place of another event in a full output", "[unit]")
{
	EventBuffer out(1);
	out.add(noteAt(ProcessEvent::Type::Controller, 0, 1));
	REQUIRE(out.size() == 1);
	SECTION("rules that don't find it")
	{
		// Rules that see the notes only, as the transformer's do: the sustain pedal passes them.
		const std::array<midi::FilterLine, 1> filters = {{{0, midi::LogicalTarget::Type, midi::LogicalCondition::Equal,
			static_cast<double>(midi::LogicalType::Note), 0.0, 0, midi::LogicalBool::And}}};
		const processors::LogicalRulesView rules{
			filters.data(), filters.size(), midi::LogicalFunction::Transform, nullptr, 0};
		processors::LogicalStage stage;
		ProcessEvent release = noteAt(ProcessEvent::Type::Controller, 1, 64);
		release.value = 0;
		stage.handle(release, rules, out);
		REQUIRE(out.size() == 1);
		CHECK(out[0].offset == 1);
		CHECK(out[0].type == ProcessEvent::Type::Controller);
		CHECK(out[0].key == 64);
		CHECK(out[0].value == 0);
	}
	SECTION("rules that make it of another controller")
	{
		const std::array<midi::FilterLine, 1> filters = {{{0, midi::LogicalTarget::Type, midi::LogicalCondition::Equal,
			static_cast<double>(midi::LogicalType::Controller), 0.0, 0, midi::LogicalBool::And}}};
		const std::array<midi::ActionLine, 2> actions = {{
			{midi::LogicalTarget::Subtype, midi::LogicalOperation::SetFixed, 64.0, 0.0},
			{midi::LogicalTarget::MainValue, midi::LogicalOperation::SetFixed, 0.0, 0.0},
		}};
		const processors::LogicalRulesView rules{
			filters.data(), filters.size(), midi::LogicalFunction::Transform, actions.data(), actions.size()};
		processors::LogicalStage stage;
		ProcessEvent controller = noteAt(ProcessEvent::Type::Controller, 2, 1);
		controller.value = 0xFFFFFFFFU;
		stage.handle(controller, rules, out);
		REQUIRE(out.size() == 1);
		CHECK(out[0].offset == 2);
		CHECK(out[0].type == ProcessEvent::Type::Controller);
		CHECK(out[0].key == 64);
		CHECK(out[0].value == 0);
	}
}

TEST_CASE("the transformer ends a note two notes share when the last of them ends", "[integration]")
{
	// Set channel: C4 on channels 1 and 2 both play on channel 3, once, until both are released.
	EffectTrack track;
	track.set("midiInserts", {{"slots", {slot("transformer", {{"action", "Set channel"}, {"value", 3}})}}});
	track.inject({message(10, {0x90, 60, 100}), message(20, {0x91, 60, 90}), message(30, {0x80, 60, 64}),
		message(40, {0x81, 60, 64})});
	track.render(64);
	CHECK(track.captured() == "10 92 3c 64\n40 82 3c 40\n");
	// Transpose by pitch: C4 up an octave meets the C5 that passes.
	EffectTrack transpose;
	transpose.set(
		"midiInserts", {{"slots", {slot("transformer", {{"condition", "Pitch"}, {"maximum", 60}, {"value", 12}})}}});
	transpose.inject({message(10, {0x90, 72, 100}), message(20, {0x90, 60, 90}), message(30, {0x80, 72, 64}),
		message(40, {0x80, 60, 64})});
	transpose.render(64);
	CHECK(transpose.captured() == "10 90 48 64\n40 80 48 40\n");
}

TEST_CASE("sends play the notes their effects make, the track's other events reach the output once", "[integration]")
{
	for (const bool pre : {false, true})
	{
		EffectTrack track;
		track.set("midiSends",
			{{"pre", pre}, {"slots", {slot("transformer", {{"value", 12}}), slot("transformer", {{"value", 24}})}}});
		track.inject({message(10, {0x90, 60, 100}), message(20, {0xB0, 1, 99}), message(25, {0xE0, 0, 80}),
			message(30, {0xA0, 60, 40}), message(40, {0x80, 60, 64})});
		track.render(64);
		INFO("pre " << pre);
		CHECK(track.captured() ==
			"10 90 3c 64\n10 90 48 64\n10 90 54 64\n20 b0 01 63\n25 e0 00 50\n30 a0 3c 28\n30 a0 48 28\n"
			"30 a0 54 28\n40 80 3c 40\n40 80 48 40\n40 80 54 40\n");
	}
}

TEST_CASE(
	"channel.set changes a track's MIDI inserts and sends, which project.get shows and undo restores", "[integration]")
{
	EffectTrack track;
	const Json channel = run(track.client, "project.get").at("channels")[0];
	const Json empty = {{"effect", ""}, {"on", true}, {"parameters", Json::object()}};
	Json send = empty;
	send["output"] = 0;
	CHECK(
		channel.at("midiInserts") == Json{{"bypass", false}, {"divider", 0}, {"slots", {empty, empty, empty, empty}}});
	CHECK(channel.at("midiSends") == Json{{"bypass", false}, {"pre", false}, {"slots", {send, send, send, send}}});

	Json set = track.set("midiInserts", {{"slots", {Json::object(), slot("arpeggiator", {{"octaves", 3}})}}});
	CHECK(set.at("slots")[0] == empty);
	CHECK(set.at("slots")[1] ==
		Json{{"effect", "arpeggiator"}, {"on", true},
			{"parameters", {{"mode", 0}, {"rate", 2}, {"gate", 50.0}, {"octaves", 3}}}});
	// Only what it has changes; another effect starts from its defaults.
	set = track.set("midiInserts", {{"bypass", true}, {"slots", {Json::object(), {{"parameters", {{"mode", 1}}}}}}});
	CHECK(set.at("bypass") == true);
	CHECK(set.at("slots")[1].at("parameters") == Json{{"mode", 1}, {"rate", 2}, {"gate", 50.0}, {"octaves", 3}});
	set = track.set("midiInserts", {{"slots", {Json::object(), {{"effect", "chordGenerator"}, {"on", false}}}}});
	CHECK(set.at("slots")[1] == Json{{"effect", "chordGenerator"}, {"on", false}, {"parameters", {{"chord", 0}}}});
	CHECK(run(track.client, "project.get").at("channels")[0].at("midiInserts") == set);
	CHECK(track.set("midiSends", {{"pre", true}}).at("pre") == true);
	CHECK(track.set("midiInserts", {{"divider", 2}}).at("divider") == 2);

	run(track.client, "history.undo");
	run(track.client, "history.undo");
	run(track.client, "history.undo");
	CHECK(run(track.client, "project.get").at("channels")[0].at("midiInserts").at("slots")[1].at("effect") ==
		"arpeggiator");
	run(track.client, "history.undo");
	run(track.client, "history.undo");
	CHECK(run(track.client, "project.get").at("channels")[0] == channel);
}

TEST_CASE("channel.set refuses unknown MIDI effects, parameters out of range and tracks without notes", "[integration]")
{
	EffectTrack track;
	const auto refused = [&track](Json rack)
	{ return reject(track.client, "channel.set", {{"channel", track.channel}, {"midiInserts", std::move(rack)}}); };
	CHECK_THAT(refused({{"slots", {slot("chorus")}}}), ContainsSubstring("midiInserts.slots[0].effect"));
	CHECK_THAT(refused({{"slots", {slot("arpeggiator", {{"octaves", 5}})}}}), ContainsSubstring("1 to 4"));
	CHECK_THAT(refused({{"slots", {slot("arpeggiator", {{"mode", "Sideways"}})}}}),
		ContainsSubstring("midiInserts.slots[0].parameters.mode"));
	CHECK_THAT(refused({{"slots", {slot("arpeggiator", {{"tempo", 1}})}}}), ContainsSubstring("no parameter tempo"));
	CHECK_THAT(refused({{"slots", {{{"parameters", {{"mode", 1}}}}}}}), ContainsSubstring("no effect"));
	CHECK_THAT(refused({{"slots", Json::array({slot(""), slot(""), slot(""), slot(""), slot("")})}}),
		ContainsSubstring("at most 4"));
	CHECK_THAT(refused({{"pre", true}}), ContainsSubstring("midiInserts.pre"));
	CHECK_THAT(refused({{"divider", 5}}), ContainsSubstring("0 to 4"));
	CHECK_THAT(refused({{"slots", {{{"output", track.channel}}}}}), ContainsSubstring("only the MIDI sends"));
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", track.channel}, {"midiSends", {{"divider", 1}}}}),
		ContainsSubstring("only the MIDI inserts"));
	const ObjectId midi = run(track.client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	Json sent = slot("transformer");
	sent["output"] = midi;
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", track.channel}, {"midiSends", {{"slots", {sent}}}}}),
		ContainsSubstring("instrument track's channel"));
	// Two instrument tracks can't send to each other.
	const ObjectId other = track.addInstrument();
	sent["output"] = other;
	track.set("midiSends", {{"slots", {sent}}});
	sent["output"] = track.channel;
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", other}, {"midiSends", {{"slots", {sent}}}}}),
		ContainsSubstring("loop"));
	CHECK_THAT(refused(5), ContainsSubstring("midiInserts must be object"));

	const ObjectId audio = run(track.client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", audio}, {"midiSends", {{"bypass", true}}}}),
		ContainsSubstring("only MIDI and instrument tracks"));
}

TEST_CASE("the MIDI inserts and sends are saved with the project", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "song.dawproject").u8string();
	EffectTrack track;
	const Json inserts = track.set("midiInserts",
		{{"bypass", true},
			{"slots", {slot("arpeggiator", {{"gate", 75.5}}), {{"effect", "transformer"}, {"on", false}}}}});
	const ObjectId other = track.addInstrument();
	Json sent = slot("chordGenerator");
	sent["output"] = other;
	const Json sends = track.set("midiSends", {{"pre", true}, {"slots", {Json::object(), sent}}});
	CHECK(sends.at("slots")[1].at("output") == other);
	track.set("midiInserts", {{"divider", 1}});
	run(track.client, "project.save", {{"path", file}});
	run(track.client, "project.new");
	run(track.client, "project.load", {{"path", file}});
	const Json channel = run(track.client, "project.get").at("channels")[0];
	Json divided = inserts;
	divided["divider"] = 1;
	CHECK(channel.at("midiInserts") == divided);
	CHECK(channel.at("midiSends") == sends);
}

TEST_CASE("a controller the rules turn into a note shares it with a held note and ends in a full output", "[unit]")
{
	using midi::LogicalTarget;
	// The sustain pedal plays C1, as a bass drum: a note-on while it is down, a note-off when it comes up.
	const std::array<midi::FilterLine, 1> filters = {{{0, LogicalTarget::Type, midi::LogicalCondition::Equal,
		static_cast<double>(midi::LogicalType::Controller), 0.0, 0, midi::LogicalBool::And}}};
	const std::array<midi::ActionLine, 2> actions = {
		{{LogicalTarget::Type, midi::LogicalOperation::SetFixed, static_cast<double>(midi::LogicalType::Note), 0.0},
			{LogicalTarget::Subtype, midi::LogicalOperation::SetFixed, 36.0, 0.0}}};
	const processors::LogicalRulesView rules{
		filters.data(), filters.size(), midi::LogicalFunction::Transform, actions.data(), actions.size()};
	const auto pedal = [](uint32_t offset, bool down)
	{
		ProcessEvent event = noteAt(ProcessEvent::Type::Controller, offset, 64);
		event.value = down ? 0xFFFFFFFFU : 0U;
		return event;
	};

	// Held by the key and by the pedal, C1 plays once and ends with the last of them.
	processors::LogicalStage stage;
	EventBuffer out(8);
	stage.handle(noteAt(ProcessEvent::Type::NoteOn, 0, 36), rules, out);
	stage.handle(pedal(1, true), rules, out);
	stage.handle(pedal(2, true), rules, out); // a pedal moved further down plays nothing new
	stage.handle(pedal(3, false), rules, out);
	CHECK(hanging(out) == std::vector<int>{36});
	CHECK(out.size() == 1);
	stage.handle(noteAt(ProcessEvent::Type::NoteOff, 4, 36), rules, out);
	CHECK(hanging(out).empty());
	CHECK(out.size() == 2);

	// The pedal's note-off takes the place of another event in a full output.
	processors::LogicalStage full;
	EventBuffer one(1);
	full.handle(pedal(0, true), rules, one);
	REQUIRE(one.size() == 1);
	full.handle(pedal(1, false), rules, one);
	REQUIRE(one.size() == 1);
	CHECK(one[0].type == ProcessEvent::Type::NoteOff);
	CHECK(one[0].key == 36);
}

TEST_CASE("sends before the modifiers get the parts' notes and the input as they are", "[integration]")
{
	std::string text;
	for (const bool pre : {false, true})
	{
		EffectTrack track;
		track.add({{0, 0.5, 60, 100}});
		run(track.client, "channel.set", {{"channel", track.channel}, {"modifiers", {{"transpose", 12}}}});
		track.set("midiSends", {{"pre", pre}, {"slots", {slot("transformer", {{"value", 1}})}}});
		run(track.client, "transport.play");
		track.inject({message(100, {0x90, 64, 100}), message(200, {0x80, 64, 64})});
		track.render(g_beat);
		text += std::string("# sends ") + (pre ? "pre" : "post") + "\n" + track.captured();
	}
	CHECK(text ==
		"# sends post\n0 90 48 64\n0 90 49 64\n100 90 4c 64\n100 90 4d 64\n200 80 4c 40\n200 80 4d 40\n"
		"12000 80 48 00\n12000 80 49 00\n"
		"# sends pre\n0 90 48 64\n0 90 3d 64\n100 90 4c 64\n100 90 41 64\n200 80 4c 40\n200 80 41 40\n"
		"12000 80 48 00\n12000 80 3d 00\n");
}

TEST_CASE("a send before the modifiers ends its notes when the modifiers stop changing them", "[integration]")
{
	EffectTrack track;
	track.add({{0, 2, 60, 100}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"modifiers", {{"transpose", 12}}}});
	track.set("midiSends", {{"pre", true}, {"slots", {slot("arpeggiator")}}});
	run(track.client, "transport.play");
	track.render(g_beat);
	CHECK(track.captured().find(" 90 3c ") != std::string::npos); // the arpeggio plays the unmodified note
	// The send takes the track's own events now: an arpeggiator that kept the note it holds would never get its
	// note-off and play on.
	run(track.client, "channel.set", {{"channel", track.channel}, {"modifiers", {{"transpose", 0}}}});
	track.render(2 * g_beat);
	const std::string played = track.captured();
	std::string late; // note-ons after the part's note ended
	for (size_t line = 0; line < played.size(); line = played.find('\n', line) + 1)
		if (std::stoll(played.substr(line)) >= 2 * g_beat && played.compare(played.find(' ', line), 4, " 90 ") == 0)
			late += played.substr(line, played.find('\n', line) + 1 - line);
	CHECK(late.empty());
}

TEST_CASE("a send's buffer is there whenever it has an output, also while it doesn't play", "[unit]")
{
	MidiSequencer sequencer;
	auto sequence = std::make_unique<MidiSequence>();
	sequence->sends.bypass = true;
	sequence->sendOutputs[1] = 7;
	sequencer.setSequence(std::move(sequence));
	CHECK(sequencer.sendOutput(1).capacity() != 0);
}

TEST_CASE("a send plays its effect to another instrument track, with the track's other events", "[integration]")
{
	EffectTrack track;
	const ObjectId other = track.addInstrument();
	Json sent = slot("transformer", {{"value", 12}});
	sent["output"] = other;
	track.set("midiSends", {{"slots", {sent}}});
	track.inject({message(10, {0x90, 60, 100}), message(20, {0xB0, 64, 127}), message(25, {0xE0, 0, 80}),
		message(30, {0x80, 60, 64}), message(40, {0x90, 62, 100})});
	track.render(64);
	std::map<ObjectId, std::string> played = track.capturedBy();
	CHECK(played[track.channel] == "10 90 3c 64\n20 b0 40 7f\n25 e0 00 50\n30 80 3c 40\n40 90 3e 64\n");
	CHECK(played[other] == "10 90 48 64\n20 b0 40 7f\n25 e0 00 50\n30 80 48 40\n40 90 4a 64\n");

	// Back to the track's output: the note it played there ends there; the track's own note sounds on (#1157).
	sent["output"] = 0;
	track.set("midiSends", {{"slots", {sent}}});
	track.render(64);
	played = track.capturedBy();
	CHECK(played[other] == "64 80 4a 00\n");
	CHECK(played[track.channel].empty());
}

TEST_CASE(
	"a send to another instrument track ends its notes there when it goes, and its track when removed", "[integration]")
{
	EffectTrack track;
	const ObjectId other = track.addInstrument();
	Json sent = slot("chordGenerator", {{"chord", "Power"}});
	sent["output"] = other;
	track.set("midiSends", {{"slots", {sent}}});
	track.inject({message(10, {0x90, 60, 100})});
	track.render(64);
	CHECK(track.capturedBy()[other] == "10 90 3c 64\n10 90 43 64\n");
	// Bypassed, the send goes: the instrument there ends what it played.
	track.set("midiSends", {{"bypass", true}});
	track.render(64);
	CHECK(track.capturedBy()[other] == "64 80 3c 00\n64 80 43 00\n");

	// Removing the track it plays to clears its output.
	const auto channelOf = [&track](ObjectId id)
	{
		const Json project = run(track.client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return channel;
		return Json();
	};
	run(track.client, "track.remove", {{"track", channelOf(other).at("track")}});
	CHECK(channelOf(track.channel).at("midiSends").at("slots")[0].at("output") == 0);
}

TEST_CASE("automation plays a MIDI effect's parameters at their samples, and parameter.list has them", "[integration]")
{
	EffectTrack track;
	const ObjectId other = track.addInstrument();
	track.add({{0, 0.25, 60, 100}, {2, 0.25, 60, 100}, {3, 0.25, 60, 100}});
	track.set("midiInserts", {{"slots", {Json::object(), slot("transformer")}}});
	const Json target = {{"type", "midiEffect"}, {"number", 1}, {"parameter", processors::Transformer::Value}};
	const auto lane = run(track.client, "automationLane.add", {{"track", track.track}, {"target", target}})
						  .at("lane")
						  .at("id")
						  .get<ObjectId>();
	run(track.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0}, {"shape", "step"}},
					{{"position", 2 * g_beatTicks}, {"value", 12}, {"shape", "step"}}}}});
	run(track.client, "transport.play");
	track.render((5 * g_beat) / 2);
	// An unrelated edit gives the track a new sequence, but the effect keeps its automated value.
	run(track.client, "channel.set", {{"channel", other}, {"recordEnable", true}});
	track.render(g_beat);
	// The second note plays where the value has changed, its note-off where its note-on went.
	CHECK(track.captured() ==
		"0 90 3c 64\n6000 80 3c 00\n48000 90 48 64\n54000 80 48 00\n72000 90 48 64\n78000 80 48 00\n");

	// parameter.list lists the effects' parameters; parameter.set sets the slot's.
	const Json parameters = run(track.client, "parameter.list", {{"channel", track.channel}}).at("parameters");
	const auto found = std::find_if(parameters.begin(), parameters.end(),
		[&target](const Json& parameter) { return parameter.at("target") == target; });
	REQUIRE(found != parameters.end());
	CHECK(found->at("name") == "Value");
	run(track.client, "parameter.set", {{"channel", track.channel}, {"target", target}, {"value", 5}});
	CHECK(run(track.client, "project.get")
			  .at("channels")[0]
			  .at("midiInserts")
			  .at("slots")[1]
			  .at("parameters")
			  .at("value") == 5);

	// Only slots with an effect, and only their parameters.
	CHECK_THAT(reject(track.client, "automationLane.add",
				   {{"track", track.track}, {"target", {{"type", "midiEffect"}, {"number", 0}, {"parameter", 0}}}}),
		ContainsSubstring("holds no effect"));
	CHECK_THAT(reject(track.client, "automationLane.add",
				   {{"track", track.track}, {"target", {{"type", "midiEffect"}, {"number", 1}, {"parameter", 9}}}}),
		ContainsSubstring("no parameter 9"));

	// Another effect in the slot: the lane goes with the transformer, and comes back with undo.
	track.set("midiInserts", {{"slots", {Json::object(), slot("chordGenerator")}}});
	CHECK(run(track.client, "project.get").at("automation").empty());
	run(track.client, "history.undo");
	CHECK(run(track.client, "project.get").at("automation").size() == 1);
}

TEST_CASE("an effect after a changed insert starts afresh, without the notes the old chain gave it", "[integration]")
{
	EffectTrack track;
	track.set("midiInserts",
		{{"slots", {slot("chordGenerator", {{"chord", "Major"}}), slot("arpeggiator", {{"rate", "1/16"}})}}});
	run(track.client, "transport.play");
	track.inject({message(10, {0x90, 60, 100})});
	track.render(g_beat);
	// The chord generator goes while the note sounds: an arpeggiator that kept the chord's notes would step on
	// through them after the note ends.
	track.set("midiInserts", {{"slots", {slot("")}}});
	track.render(g_beat);
	track.inject({message(2 * g_beat, {0x80, 60, 64})});
	track.render(2 * g_beat);
	const std::string played = track.captured();
	for (size_t line = 0; line < played.size(); line = played.find('\n', line) + 1)
		if (std::stoll(played.substr(line)) > 2 * g_beat)
			CHECK(played.compare(played.find(' ', line), 4, " 90 ") != 0);
}

TEST_CASE("a send whose source changes ends its own notes only, not the track's", "[integration]")
{
	EffectTrack track;
	track.add({{0, 2, 60, 100}});
	track.set("midiSends", {{"pre", true}, {"slots", {slot("transformer", {{"value", 12}})}}});
	run(track.client, "transport.play");
	track.render(g_beat);
	CHECK(track.captured() == "0 90 3c 64\n0 90 48 64\n");
	// Switching Pre gives the send a new instance: its note ends, the part's note sounds on to its end.
	track.set("midiSends", {{"pre", false}});
	track.render(g_beat + 64);
	const std::string played = track.captured();
	CHECK(played.find(std::to_string(g_beat) + " 80 48 00\n") == 0);
	CHECK(played.find("80 3c") == played.find(std::to_string(2 * g_beat) + " 80 3c") + 6);
}

TEST_CASE("an effect that starts afresh takes its automated values, not the slot's", "[integration]")
{
	EffectTrack track;
	track.set("midiInserts", {{"slots", {slot("transformer")}}});
	const Json target = {{"type", "midiEffect"}, {"number", 0}, {"parameter", processors::Transformer::Value}};
	const auto lane = run(track.client, "automationLane.add", {{"track", track.track}, {"target", target}})
						  .at("lane")
						  .at("id")
						  .get<ObjectId>();
	run(track.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 12}, {"shape", "step"}}}}});
	run(track.client, "transport.play");
	track.render(64);
	// Switched off and on, the slot plays a new instance, which the lane doesn't send its value again.
	track.set("midiInserts", {{"slots", {{{"on", false}}}}});
	track.render(64);
	track.set("midiInserts", {{"slots", {{{"on", true}}}}});
	track.render(64);
	track.inject({message(200, {0x90, 60, 100})});
	track.render(64);
	CHECK(track.captured() == "200 90 48 64\n");
	// Moved across the divider, the insert plays a new instance too.
	track.set("midiInserts", {{"divider", 1}});
	track.render(64);
	track.inject({message(330, {0x90, 62, 100})});
	track.render(64);
	CHECK(track.captured() == "256 80 48 00\n330 90 4a 64\n"); // the old instance's note ends
}

TEST_CASE("a send that starts afresh when Pre is switched takes its automated values", "[integration]")
{
	EffectTrack track;
	track.set("midiSends", {{"slots", {slot("transformer")}}});
	const Json target = {{"type", "midiEffect"}, {"number", 4}, {"parameter", processors::Transformer::Value}};
	const auto lane = run(track.client, "automationLane.add", {{"track", track.track}, {"target", target}})
						  .at("lane")
						  .at("id")
						  .get<ObjectId>();
	run(track.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 12}, {"shape", "step"}}}}});
	run(track.client, "transport.play");
	track.render(64);
	track.set("midiSends", {{"pre", true}});
	track.render(64);
	// The track's own note and the send's, an octave up.
	track.inject({message(150, {0x90, 60, 100})});
	track.render(64);
	const std::string played = track.captured();
	CHECK(played.find("150 90 3c 64\n") != std::string::npos);
	CHECK(played.find("150 90 48 64\n") != std::string::npos);
}

TEST_CASE("the inserts above the divider take their automation at its sample", "[integration]")
{
	EffectTrack track;
	track.set("midiInserts", {{"divider", 1}, {"slots", {slot("transformer")}}});
	const Json target = {{"type", "midiEffect"}, {"number", 0}, {"parameter", processors::Transformer::Value}};
	const auto lane = run(track.client, "automationLane.add", {{"track", track.track}, {"target", target}})
						  .at("lane")
						  .at("id")
						  .get<ObjectId>();
	run(track.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0}, {"shape", "step"}},
					{{"position", g_beatTicks + (25 * g_beatTicks / g_beat)}, {"value", 12}, {"shape", "step"}}}}});
	run(track.client, "transport.play");
	track.render(g_beat);
	// The value changes 25 samples into the block, between its two notes.
	track.inject({message(g_beat + 10, {0x90, 60, 100}), message(g_beat + 40, {0x90, 62, 100})});
	track.render(64);
	CHECK(
		track.captured() == std::to_string(g_beat + 10) + " 90 3c 64\n" + std::to_string(g_beat + 40) + " 90 4a 64\n");
}

TEST_CASE("a send that goes leaves the notes another track's send holds on the instrument", "[integration]")
{
	EffectTrack track;
	const ObjectId second = track.addInstrument();
	const ObjectId target = track.addInstrument();
	Json sent = slot("transformer");
	sent["output"] = target;
	track.set("midiSends", {{"slots", {sent}}});
	track.set("midiSends", {{"slots", {sent}}}, second);
	track.inject({message(10, {0x90, 60, 100})});
	run(track.client, "midi.inject", {{"channel", second}, {"messages", {message(20, {0x90, 60, 100})}}});
	track.render(64);
	CHECK(track.capturedBy()[target] == "10 90 3c 64\n20 90 3c 64\n");
	// The second track goes with its send; the first one's still holds the note there.
	const Json project = run(track.client, "project.get");
	for (const Json& channel : project.at("channels"))
		if (channel.at("id") == second)
			run(track.client, "track.remove", {{"track", channel.at("track")}});
	track.render(64);
	CHECK(track.capturedBy()[target] == "");
}

TEST_CASE(
	"a send slot without an effect has no output, also in an older project, and counts for no loop", "[integration]")
{
	EffectTrack track;
	const ObjectId other = track.addInstrument();
	Json sent = slot("transformer");
	sent["output"] = other;
	track.set("midiSends", {{"slots", {sent}}});
	const auto refused = [&](const Json& slot)
	{ return reject(track.client, "channel.set", {{"channel", track.channel}, {"midiSends", {{"slots", {slot}}}}}); };
	// Removing the effect with an output given is refused too, and the slot keeps its effect and its output.
	CHECK_THAT(refused({{"effect", ""}, {"output", other}}), ContainsSubstring("without an effect has no output"));
	Json kept;
	const Json project = run(track.client, "project.get");
	for (const Json& channel : project.at("channels"))
		if (channel.at("id") == track.channel)
			kept = channel.at("midiSends").at("slots")[0];
	CHECK(kept.at("effect") == "transformer");
	CHECK(kept.at("output") == other);
	CHECK(track.set("midiSends", {{"slots", {slot("")}}}).at("slots")[0].at("output") == 0);
	// Nor does an empty slot take an output, with or without the effect given.
	CHECK_THAT(refused({{"output", other}}), ContainsSubstring("without an effect has no output"));
	CHECK_THAT(refused({{"effect", ""}, {"output", other}}), ContainsSubstring("without an effect has no output"));
	// A project saved with an output on an empty slot loads without it.
	Json saved = run(track.client, "project.get");
	for (Json& channel : saved.at("channels"))
		if (channel.at("id") == track.channel)
			channel.at("midiSends").at("slots")[0]["output"] = other;
	CHECK(projectFromJson(saved).channels.at(track.channel).midiSends.slots[0].output == 0);
	sent["output"] = track.channel;
	CHECK(track.set("midiSends", {{"slots", {sent}}}, other).at("slots")[0].at("output") == track.channel);
}

namespace
{
	namespace plugin = gnubase::plugin;

	// Makes the built-in MIDI effects, each behind a plugin::CheckedPlugin that counts the calls on the wrong thread or
	// in the wrong state, and behind a FailingEffect that fails its blocks while failing is set, if it is the effect
	// only names (its plugin id) or only is empty. The audio thread is
	// the real-time context; while idle, no block processes the effects, so they may stop processing there too, as a
	// plugin slot stops its plugin before it deactivates it.
	class TestEffects final : public plugin::Factory, public plugin::ThreadCheck
	{
	public:
		explicit TestEffects(bool fail = false) : failing(fail) {}

		std::atomic<bool> failing{false};
		std::string only; // set before the effects are made
		std::atomic<bool> idle{true};
		std::atomic<uint32_t> violations{0};
		std::atomic<const char*> lastViolation{nullptr};
		bool recording = false; // set before the effects are made: they note the events they get in seen
		std::vector<plugin::Event> seen;

		size_t count() const override { return m_builtins.count(); }
		const plugin::Descriptor& descriptor(size_t index) const override { return m_builtins.descriptor(index); }
		std::unique_ptr<plugin::Plugin> create(std::string_view id, plugin::Host& host) override;

		bool isMainThread() const noexcept override { return !gnubase::rt::isRealtimeContext(); }
		bool isAudioThread() const noexcept override { return gnubase::rt::isRealtimeContext() || idle; }

	private:
		static void violated(const char* message, void* context) noexcept
		{
			auto* self = static_cast<TestEffects*>(context);
			self->violations.fetch_add(1);
			self->lastViolation.store(message);
		}

		processors::BuiltinFactory m_builtins;
	};

	// A plugin that fails every block it gets while failing is set, as a third-party one might.
	class FailingEffect final : public plugin::Plugin
	{
	public:
		FailingEffect(std::unique_ptr<plugin::Plugin> plugin, const std::atomic<bool>& failing, bool fails)
			: m_plugin(std::move(plugin)), m_failing(failing), m_fails(fails)
		{
		}

		const plugin::Descriptor& descriptor() const override { return m_plugin->descriptor(); }
		bool init() override { return m_plugin->init(); }
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override
		{
			return m_plugin->activate(sampleRate, minFrames, maxFrames);
		}
		void deactivate() override { m_plugin->deactivate(); }
		bool startProcessing() noexcept override { return m_plugin->startProcessing(); }
		void stopProcessing() noexcept override { m_plugin->stopProcessing(); }
		void reset() noexcept override { (*m_plugin).reset(); }
		plugin::ProcessStatus process(const plugin::Process& process) noexcept override
		{
			return m_fails && m_failing ? plugin::ProcessStatus::Error : m_plugin->process(process);
		}
		void* extension(std::string_view id) override { return m_plugin->extension(id); }

	private:
		std::unique_ptr<plugin::Plugin> m_plugin;
		const std::atomic<bool>& m_failing;
		bool m_fails;
	};

	// A plugin that notes the events it gets, then processes them as the effect it wraps does.
	class RecordingEffect final : public plugin::Plugin
	{
	public:
		RecordingEffect(std::unique_ptr<plugin::Plugin> plugin, std::vector<plugin::Event>& seen)
			: m_plugin(std::move(plugin)), m_seen(seen)
		{
		}

		const plugin::Descriptor& descriptor() const override { return m_plugin->descriptor(); }
		bool init() override { return m_plugin->init(); }
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override
		{
			return m_plugin->activate(sampleRate, minFrames, maxFrames);
		}
		void deactivate() override { m_plugin->deactivate(); }
		bool startProcessing() noexcept override { return m_plugin->startProcessing(); }
		void stopProcessing() noexcept override { m_plugin->stopProcessing(); }
		void reset() noexcept override { (*m_plugin).reset(); }
		plugin::ProcessStatus process(const plugin::Process& process) noexcept override
		{
			for (const plugin::Event& event : process.eventsIn)
				if (m_seen.size() < m_seen.capacity()) // reserved: the audio thread allocates nothing
					m_seen.push_back(event);
			return m_plugin->process(process);
		}
		void* extension(std::string_view id) override { return m_plugin->extension(id); }

	private:
		std::unique_ptr<plugin::Plugin> m_plugin;
		std::vector<plugin::Event>& m_seen;
	};

	std::unique_ptr<plugin::Plugin> TestEffects::create(std::string_view id, plugin::Host& host)
	{
		std::unique_ptr<plugin::Plugin> made = m_builtins.create(id, host);
		if (made && recording)
		{
			seen.reserve(64);
			made = std::make_unique<RecordingEffect>(std::move(made), seen);
		}
		if (made)
			made = std::make_unique<FailingEffect>(std::move(made), failing, only.empty() || id == only);
		if (made)
			made = std::make_unique<plugin::CheckedPlugin>(std::move(made), *this, &TestEffects::violated, this);
		return made;
	}

	// A sequence with the effect in the first insert slot, or none.
	std::unique_ptr<MidiSequence> withInsert(const std::string& effect)
	{
		auto sequence = std::make_unique<MidiSequence>();
		sequence->inserts.slots[0].effect = effect;
		return sequence;
	}

	// Plays a block of 128 frames with the events as the sequencer's input, on the audio thread, while stopped, or
	// playing from the position if there is one. recorded: what the track's input played, which the track records.
	EventBuffer playBlock(MidiSequencer& sequencer, const std::vector<ProcessEvent>& events, int64_t position = -1,
		std::vector<int>* recorded = nullptr)
	{
		const EventBuffer in(4);
		EventBuffer out(256);
		graph::TransportSegment segment;
		segment.frames = 128;
		segment.position = position;
		graph::TransportBlock transport;
		if (position >= 0)
		{
			transport.playing = true;
			transport.position = position;
			transport.segments = &segment;
			transport.segmentCount = 1;
		}
		for (const ProcessEvent& event : events)
			sequencer.queueInjected(event, 0, false, transport.position);
		{
			const gnubase::rt::ScopedRealtimeContext audioThread;
			sequencer.process({nullptr, 0, 128, in, out, transport});
		}
		if (recorded != nullptr)
			follow(sequencer.input(), *recorded);
		sequencer.input().clear();
		return out;
	}

	// The note-ons among the events.
	size_t noteOns(const EventBuffer& events)
	{
		return static_cast<size_t>(std::count_if(
			events.begin(), events.end(), [](const ProcessEvent& e) { return e.type == ProcessEvent::Type::NoteOn; }));
	}

	// Plays blocks without input, following what they play in held and what send slot 2, to another instrument
	// track, plays in sent. Returns the note-ons they played.
	size_t playBlocks(MidiSequencer& sequencer, int blocks, std::vector<int>& held, std::vector<int>* sent = nullptr)
	{
		size_t ons = 0;
		for (int i = 0; i < blocks; ++i)
		{
			const EventBuffer out = playBlock(sequencer, {});
			follow(out, held);
			ons += noteOns(out);
			if (sent == nullptr)
				continue;
			follow(sequencer.sendOutput(1), *sent);
			ons += noteOns(sequencer.sendOutput(1));
		}
		return ons;
	}

	// The log's text so far.
	std::string logged(const std::filesystem::path& file)
	{
		gnubase::logging::flush();
		return gnubase::test::readText(file);
	}

	// How often the text has the part.
	size_t occurrences(const std::string& text, std::string_view part)
	{
		size_t count = 0;
		for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1))
			++count;
		return count;
	}
}

TEST_CASE(
	"the sequencer starts its effects on the audio thread and stops and deactivates them before they go", "[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	{
		auto sequencer = std::make_shared<MidiSequencer>(effects);
		sequencer->prepareFor(48000.0, 128);
		effects->idle = false;
		sequencer->setSequence(withInsert("transformer"));
		CHECK(hanging(playBlock(*sequencer, {noteAt(ProcessEvent::Type::NoteOn, 0, 60)})) == std::vector<int>{60});
		// The effect leaves its slot; it goes once the audio thread took the sequence without it.
		sequencer->setSequence(withInsert(""));
		playBlock(*sequencer, {});
		effects->idle = true;
		sequencer->setSequence(withInsert(""));
		// Again, and the sequencer goes with the effect active.
		effects->idle = false;
		sequencer->setSequence(withInsert("chordGenerator"));
		CHECK(!playBlock(*sequencer, {noteAt(ProcessEvent::Type::NoteOn, 0, 60)}).empty());
		// A new sample rate activates it again; the audio thread starts it again.
		effects->idle = true;
		sequencer->prepareFor(44100.0, 128);
		effects->idle = false;
		CHECK(!playBlock(*sequencer, {noteAt(ProcessEvent::Type::NoteOn, 0, 62)}).empty());
		effects->idle = true;
	}
	const char* last = effects->lastViolation.load();
	INFO((last != nullptr ? last : "none"));
	CHECK(effects->violations == 0);
}

TEST_CASE("an effect that fails a block passes its events on as they came, and the log says so", "[unit]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gnubase.log";
	gnubase::logging::flush(); // what earlier tests logged goes to stderr, not into this log
	const gnubase::logging::Session log(file);
	auto effects = std::make_shared<TestEffects>(true);
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	sequencer.setSequence(withInsert("chordGenerator"));
	effects->idle = false;
	const EventBuffer on = playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)});
	REQUIRE(on.size() == 1);
	CHECK(on[0].type == ProcessEvent::Type::NoteOn);
	CHECK(on[0].key == 60);
	CHECK(on[0].offset == 5);
	const EventBuffer off = playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60)});
	REQUIRE(off.size() == 1);
	CHECK(off[0].type == ProcessEvent::Type::NoteOff);
	effects->idle = true;
	CHECK(effects->violations == 0);
	const std::string text = logged(file);
	CHECK_THAT(text, ContainsSubstring("chordGenerator in MIDI insert 1 failed"));
	// Once while it fails, not every block.
	CHECK(occurrences(text, "failed a block") == 1);
}

TEST_CASE("an insert that starts to fail ends the notes it played, which would hang otherwise", "[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	sequencer.setSequence(withInsert("chordGenerator"));
	effects->idle = false;
	std::vector<int> held;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}), held);
	REQUIRE(held.size() > 1); // the chord
	// It fails from now on: the notes of the chord end, and the note-off that passes it ends the note again.
	effects->failing = true;
	follow(playBlock(sequencer, {}), held);
	CHECK(held.empty());
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60)}), held);
	CHECK(held.empty());
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE("a send that starts to fail ends its notes and plays nothing while it fails", "[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = std::make_unique<MidiSequence>();
	sequence->sends.slots[0].effect = "chordGenerator";
	sequencer.setSequence(std::move(sequence));
	effects->idle = false;
	std::vector<int> held;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}), held);
	REQUIRE(held.size() > 2); // the note, and the chord the send played
	effects->failing = true;
	// The send's chord ends; the track's own note sounds on, and a new note plays once, not again through the send.
	const EventBuffer failed = playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 62)});
	follow(failed, held);
	std::sort(held.begin(), held.end());
	held.erase(std::unique(held.begin(), held.end()), held.end()); // both played 60
	CHECK(held == std::vector<int>{60, 62});
	CHECK(std::count_if(failed.begin(), failed.end(),
			  [](const ProcessEvent& e) { return e.type == ProcessEvent::Type::NoteOn && e.key == 62; }) == 1);
	follow(
		playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60), noteAt(ProcessEvent::Type::NoteOff, 7, 62)}),
		held);
	CHECK(held.empty());
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE("the effects after an insert that starts to fail start afresh, so that its chord's arpeggios end", "[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	effects->only = "builtin:chordGenerator";
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = withInsert("chordGenerator");
	sequence->inserts.slots[1].effect = "arpeggiator";
	// Sends after the inserts, to the track's output and to another instrument track.
	sequence->sends.slots[0].effect = "arpeggiator";
	sequence->sends.slots[1].effect = "arpeggiator";
	sequence->sendOutputs[1] = 7;
	sequencer.setSequence(std::move(sequence));
	effects->idle = false;
	std::vector<int> held;
	std::vector<int> sent;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}), held);
	follow(sequencer.sendOutput(1), sent);
	CHECK(playBlocks(sequencer, 200, held, &sent) > 0); // the arpeggios step through the chord
	// The chord generator passes the key on as it came, whose note-on the arpeggiators after it got before: they
	// start afresh, without the chord.
	effects->failing = true;
	CHECK(playBlocks(sequencer, 200, held, &sent) == 0);
	CHECK(held.empty());
	CHECK(sent.empty());
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60)}), held);
	CHECK(playBlocks(sequencer, 200, held, &sent) == 0);
	CHECK(held.empty());
	CHECK(sent.empty());
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE(
	"an effect that processes again after failing forgets the notes whose note-offs passed it meanwhile", "[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	sequencer.setSequence(withInsert("arpeggiator"));
	effects->idle = false;
	std::vector<int> held;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}), held);
	CHECK(playBlocks(sequencer, 100, held) > 0);
	effects->failing = true;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60)}), held);
	CHECK(held.empty());
	// It processes again, without the key it never saw released: no arpeggio.
	effects->failing = false;
	CHECK(playBlocks(sequencer, 200, held) == 0);
	CHECK(held.empty());
	// Its next notes play as usual.
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 62)}), held);
	CHECK(playBlocks(sequencer, 100, held) > 0);
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 62)}), held);
	CHECK(held.empty());
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE("an effect that processes again after failing ends the notes that passed it meanwhile", "[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	sequencer.setSequence(withInsert("arpeggiator"));
	effects->idle = false;
	effects->failing = true;
	std::vector<int> held;
	// The key passes the failing arpeggiator as it came.
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}), held);
	CHECK(held == std::vector<int>{60});
	// It processes again, started afresh without the key: the note ends, as the arpeggiator swallows its note-off.
	effects->failing = false;
	follow(playBlock(sequencer, {}), held);
	CHECK(held.empty());
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60)}), held);
	CHECK(playBlocks(sequencer, 200, held) == 0);
	CHECK(held.empty());
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE("an insert above the divider that starts to fail ends the notes it played in what the track records, not "
		  "the parts' notes",
	"[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = withInsert("chordGenerator");
	sequence->inserts.divider = 1;
	RenderNote part;
	part.start = 0;
	part.end = 48000;
	part.pitch = 48;
	part.velocity = 40000;
	sequence->notes.push_back(part);
	sequencer.setSequence(std::move(sequence));
	effects->idle = false;
	std::vector<int> held;
	std::vector<int> recorded;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}, 0, &recorded), held);
	REQUIRE(recorded.size() > 1); // the chord
	REQUIRE(held.size() == recorded.size() + 1);
	// The chord ends where the track plays and where it records; the part's note sounds on.
	effects->failing = true;
	follow(playBlock(sequencer, {}, 128, &recorded), held);
	CHECK(recorded.empty());
	CHECK(held == std::vector<int>{48});
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60)}, 256, &recorded), held);
	CHECK(recorded.empty());
	CHECK(held == std::vector<int>{48});
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE("a send to another instrument track that starts to fail ends its notes there", "[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = std::make_unique<MidiSequence>();
	sequence->sends.slots[1].effect = "chordGenerator";
	sequence->sendOutputs[1] = 7;
	sequencer.setSequence(std::move(sequence));
	effects->idle = false;
	std::vector<int> held;
	std::vector<int> sent;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}), held);
	follow(sequencer.sendOutput(1), sent);
	REQUIRE(sent.size() > 1); // the chord
	CHECK(held == std::vector<int>{60});
	// The chord ends there, and it plays nothing while it fails; the track's own note sounds on.
	effects->failing = true;
	CHECK(playBlocks(sequencer, 1, held, &sent) == 0);
	CHECK(sent.empty());
	CHECK(held == std::vector<int>{60});
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 62)}), held);
	CHECK(noteOns(sequencer.sendOutput(1)) == 0);
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE(
	"the effects after a chord generator that processes again start afresh, so that its key's arpeggios end", "[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	effects->only = "builtin:chordGenerator";
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = withInsert("chordGenerator");
	sequence->inserts.slots[1].effect = "arpeggiator";
	// Sends after the inserts, to the track's output and to another instrument track.
	sequence->sends.slots[0].effect = "arpeggiator";
	sequence->sends.slots[1].effect = "arpeggiator";
	sequence->sendOutputs[1] = 7;
	sequencer.setSequence(std::move(sequence));
	effects->idle = false;
	effects->failing = true;
	std::vector<int> held;
	std::vector<int> sent;
	// The key passes the failing chord generator as it came, and the arpeggiators after it step through it.
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}), held);
	follow(sequencer.sendOutput(1), sent);
	CHECK(playBlocks(sequencer, 200, held, &sent) > 0);
	// It processes again, started afresh without the key: the arpeggiators after it start afresh too.
	effects->failing = false;
	playBlocks(sequencer, 1, held, &sent);
	CHECK(held.empty());
	CHECK(sent.empty());
	CHECK(playBlocks(sequencer, 200, held, &sent) == 0);
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60)}), held);
	CHECK(playBlocks(sequencer, 200, held, &sent) == 0);
	CHECK(held.empty());
	CHECK(sent.empty());
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE("an insert above the divider that goes while its key is held ends the notes it played in what the track "
		  "records",
	"[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = withInsert("chordGenerator");
	sequence->inserts.divider = 1;
	sequencer.setSequence(std::move(sequence));
	effects->idle = false;
	std::vector<int> held;
	std::vector<int> recorded;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}, -1, &recorded), held);
	const std::vector<int> chord = recorded;
	REQUIRE(chord.size() > 1);
	SECTION("removed")
	{
		sequencer.setSequence(withInsert(""));
	}
	SECTION("replaced by another insert above the divider")
	{
		auto replaced = withInsert("transformer");
		replaced->inserts.divider = 1;
		sequencer.setSequence(std::move(replaced));
	}
	SECTION("moved below the divider")
	{
		sequencer.setSequence(withInsert("chordGenerator"));
	}
	SECTION("the divider moved down, so that the insert below it moves above")
	{
		// It never saw the key's note-on: the chord ends through the count of the inserts above the divider alone.
		auto moved = withInsert("chordGenerator");
		moved->inserts.divider = 1;
		moved->inserts.slots[1].effect = "transformer";
		sequencer.setSequence(std::move(moved));
		follow(playBlock(sequencer, {}, -1, &recorded), held);
		REQUIRE(recorded == chord);
		auto down = withInsert("chordGenerator");
		down->inserts.divider = 2;
		down->inserts.slots[1].effect = "transformer";
		sequencer.setSequence(std::move(down));
	}
	// The chord ends where the track plays and where it records, and the track holds none of its notes.
	follow(playBlock(sequencer, {}, -1, &recorded), held);
	CHECK(recorded.empty());
	CHECK(held.empty());
	for (const int note : chord)
		CHECK(!sequencer.holds(static_cast<uint16_t>(note)));
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOff, 7, 60)}, -1, &recorded), held);
	CHECK(recorded.empty());
	CHECK(held.empty());
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE("a key pressed in the block in which the last insert above the divider goes sounds, though it plays a pitch "
		  "of the chord that ends",
	"[unit]")
{
	auto effects = std::make_shared<TestEffects>();
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = withInsert("chordGenerator");
	sequence->inserts.divider = 1;
	sequencer.setSequence(std::move(sequence));
	effects->idle = false;
	std::vector<int> held;
	std::vector<int> recorded;
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 5, 60)}, -1, &recorded), held);
	const std::vector<int> chord = recorded;
	REQUIRE(chord.size() > 1);
	const int pitch = chord[0] != 60 ? chord[0] : chord[1];
	// Late input comes at offset 0, as the chord's note-offs do: they go first, and the new key sounds.
	sequencer.setSequence(withInsert(""));
	follow(playBlock(sequencer, {noteAt(ProcessEvent::Type::NoteOn, 0, pitch)}, -1, &recorded), held);
	CHECK(recorded == std::vector<int>{pitch});
	CHECK(held == std::vector<int>{pitch});
	effects->idle = true;
	CHECK(effects->violations == 0);
}

TEST_CASE("events that don't fit an effect's event lists are dropped, and the log says so", "[unit]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gnubase.log";
	gnubase::logging::flush(); // what earlier tests logged goes to stderr, not into this log
	const gnubase::logging::Session log(file);
	MidiSequencer sequencer;
	sequencer.prepareFor(48000.0, 128);
	sequencer.setSequence(withInsert("transformer"));
	// More SysEx than a block's event lists hold.
	std::vector<uint8_t> dump(70000, 0x10);
	dump.front() = 0xF0;
	dump.back() = 0xF7;
	ProcessEvent sysex;
	sysex.type = ProcessEvent::Type::SysEx;
	sysex.data = dump.data();
	sysex.size = static_cast<uint32_t>(dump.size());
	CHECK(playBlock(sequencer, {sysex}).empty());
	// Once while it drops them, not every block, and again when it drops some after a block without.
	playBlock(sequencer, {sysex});
	playBlock(sequencer, {});
	playBlock(sequencer, {sysex});
	const std::string text = logged(file);
	CHECK_THAT(text, ContainsSubstring("transformer in MIDI insert 1 dropped events"));
	CHECK(occurrences(text, "dropped events") == 2);
}

TEST_CASE("the sequencer clears the drumSound flag of the notes it maps, so the inserts below never see it", "[unit]")
{
	// midi.inject drumSounds (docs/features/drum-editor.md): the key is a sound's pitch, which the drum map plays as
	// its O-note. Past the sequencer the note is what plays, and a flag left set would reach the inserts below the
	// divider and the instrument as plugin::Event::DrumSound.
	MidiSequencer sequencer;
	sequencer.prepareFor(48000.0, 128);
	auto sequence = withInsert("");
	sequence->drumInput.resize(2 * static_cast<size_t>(g_drumSounds));
	for (size_t i = 0; i < sequence->drumInput.size(); ++i)
		sequence->drumInput[i].key = static_cast<uint8_t>(i % 128);
	sequence->drumInput[g_drumSounds + 45] = {50, 9, false}; // the sound itself: O-note 50 on channel 10
	sequencer.setSequence(std::move(sequence));
	for (const ProcessEvent::Type type : {ProcessEvent::Type::NoteOn, ProcessEvent::Type::NoteOff})
	{
		ProcessEvent played = noteAt(type, 0, 45);
		played.drumSound = true;
		const EventBuffer out = playBlock(sequencer, {played});
		REQUIRE(out.size() == 1);
		CHECK(out[0].type == type);
		CHECK(out[0].key == 50);
		CHECK(out[0].channel == 9);
		CHECK(!out[0].drumSound);
	}
}

namespace
{
	// A registered or assignable controller as the sequencer plays it into the MIDI effects: one event.
	ProcessEvent parameterAt(bool registered, uint32_t offset, uint32_t number, uint32_t value, uint8_t channel = 0)
	{
		ProcessEvent event;
		event.offset = offset;
		event.type = ProcessEvent::Type::Controller;
		event.controllerKind =
			registered ? ProcessEvent::ControllerKind::Registered : ProcessEvent::ControllerKind::Assignable;
		event.channel = channel;
		event.parameter = number;
		event.value = value;
		return event;
	}

	// The control changes among the events, each a channel, controller and 7-bit value.
	std::vector<std::vector<int>> controlChanges(const EventBuffer& events)
	{
		std::vector<std::vector<int>> changes;
		for (const ProcessEvent& event : events)
		{
			REQUIRE(event.type == ProcessEvent::Type::Controller);
			REQUIRE(!graph::isParameterController(event));
			changes.push_back({event.channel, event.key, midi::controllerToMidi1(event.value)});
		}
		return changes;
	}
}

TEST_CASE("a registered or assignable controller passes the MIDI effects as one event and plays as its four control "
		  "changes",
	"[unit]")
{
	// Bank 2, index 3 at half of the 14 bits, then an assignable one at all of them, on channel 5.
	const std::vector<std::vector<int>> expected = {
		{0, 101, 2}, {0, 100, 3}, {0, 6, 64}, {0, 38, 0}, {4, 99, 1}, {4, 98, 9}, {4, 6, 127}, {4, 38, 127}};
	for (const char* effect : {"", "arpeggiator", "chordGenerator", "transformer"})
	{
		INFO("insert " << effect);
		MidiSequencer sequencer;
		sequencer.prepareFor(48000.0, 128);
		auto sequence = withInsert(effect);
		RenderController registered;
		registered.position = 10;
		registered.type = ControllerType::Registered;
		registered.number = (2 * 128) + 3;
		registered.value = 0x80000000U;
		RenderController assignable = registered;
		assignable.position = 20;
		assignable.type = ControllerType::Assignable;
		assignable.number = (1 * 128) + 9;
		assignable.value = 0xFFFFFFFFU;
		assignable.channel = 4;
		sequence->controllers = {registered, assignable};
		sequencer.setSequence(std::move(sequence));
		const EventBuffer out = playBlock(sequencer, {}, 0);
		CHECK(controlChanges(out) == expected);
		CHECK(out[0].offset == 10);
		CHECK(out[3].offset == 10);
		CHECK(out[4].offset == 20);
	}
}

TEST_CASE("the MIDI effects' events carry a registered or assignable controller as one MIDI 2.0 packet", "[unit]")
{
	plugin::EventList list(8, 0, 0);
	const ProcessEvent registered = parameterAt(true, 7, 16383, 0x12345678U, 9);
	plugins::convertEffectEvent(registered, 64, list);
	const ProcessEvent assignable = parameterAt(false, 70, 300, 0xFFFFFFFFU);
	plugins::convertEffectEvent(assignable, 64, list);
	ProcessEvent control;
	control.offset = 70;
	control.type = ProcessEvent::Type::Controller;
	control.key = 74;
	control.value = 0x80000000U;
	plugins::convertEffectEvent(control, 64, list);
	REQUIRE(list.size() == 3);
	// Message type 4, status 2 or 3 and the channel, the bank and the index; then the value.
	CHECK(list[0].data[0] == 0x40297F7FU);
	CHECK(list[0].data[1] == 0x12345678U);
	CHECK(list[0].offset == 7);
	CHECK(list[1].offset == 63); // clamped to the block
	CHECK(list[1].data[0] == 0x4030022CU);
	for (size_t i = 0; i < 2; ++i)
	{
		ProcessEvent back;
		REQUIRE(plugins::toGraphEffectEvent(list[i], list, back));
		const ProcessEvent& was = i == 0 ? registered : assignable;
		CHECK(back.type == ProcessEvent::Type::Controller);
		CHECK(back.controllerKind == was.controllerKind);
		CHECK(back.channel == was.channel);
		CHECK(back.parameter == was.parameter);
		CHECK(back.value == was.value);
		CHECK(back.key == 0);
	}
	ProcessEvent back;
	REQUIRE(plugins::toGraphEffectEvent(list[2], list, back));
	CHECK(!graph::isParameterController(back));
	CHECK(back.key == 74);
}

TEST_CASE("the rules see a registered or assignable controller as an event of its own", "[unit]")
{
	using midi::LogicalTarget;
	const auto filter = [](LogicalTarget target, midi::LogicalType type)
	{
		return midi::FilterLine{
			0, target, midi::LogicalCondition::Equal, static_cast<double>(type), 0.0, 0, midi::LogicalBool::And};
	};
	const std::array<midi::FilterLine, 1> filters = {filter(LogicalTarget::Type, midi::LogicalType::Registered)};
	EventBuffer out(8);
	processors::LogicalStage stage;
	const ProcessEvent registered = parameterAt(true, 3, 1007, 0x80000000U, 2);
	SECTION("a value set")
	{
		const std::array<midi::ActionLine, 1> actions = {
			{{LogicalTarget::MainValue, midi::LogicalOperation::SetFixed, 16383.0, 0.0}}};
		const processors::LogicalRulesView rules{
			filters.data(), filters.size(), midi::LogicalFunction::Transform, actions.data(), actions.size()};
		stage.handle(registered, rules, out);
		stage.handle(parameterAt(false, 4, 1007, 0x80000000U, 2), rules, out); // the other kind isn't found
		REQUIRE(out.size() == 2);
		CHECK(graph::isParameterController(out[0]));
		CHECK(out[0].controllerKind == ProcessEvent::ControllerKind::Registered);
		CHECK(out[0].parameter == 1007);
		CHECK(out[0].channel == 2);
		CHECK(out[0].value == 0xFFFFFFFFU);
		CHECK(out[1].controllerKind == ProcessEvent::ControllerKind::Assignable);
		CHECK(out[1].value == 0x80000000U);
	}
	SECTION("a number changed")
	{
		const std::array<midi::ActionLine, 1> actions = {
			{{LogicalTarget::Subtype, midi::LogicalOperation::Add, 5.0, 0.0}}};
		const processors::LogicalRulesView rules{
			filters.data(), filters.size(), midi::LogicalFunction::Transform, actions.data(), actions.size()};
		stage.handle(registered, rules, out);
		REQUIRE(out.size() == 1);
		CHECK(out[0].parameter == 1012);
		CHECK(out[0].value == 0x80000000U);
	}
	SECTION("turned into a control change")
	{
		const std::array<midi::ActionLine, 3> actions = {{{LogicalTarget::Type, midi::LogicalOperation::SetFixed,
															  static_cast<double>(midi::LogicalType::Controller), 0.0},
			{LogicalTarget::Subtype, midi::LogicalOperation::SetFixed, 74.0, 0.0},
			{LogicalTarget::MainValue, midi::LogicalOperation::SetFixed, 100.0, 0.0}}};
		const processors::LogicalRulesView rules{
			filters.data(), filters.size(), midi::LogicalFunction::Transform, actions.data(), actions.size()};
		stage.handle(registered, rules, out);
		REQUIRE(out.size() == 1);
		CHECK(!graph::isParameterController(out[0]));
		CHECK(out[0].key == 74);
		CHECK(out[0].parameter == 0);
		CHECK(midi::controllerToMidi1(out[0].value) == 100);
	}
	SECTION("a control change the rules would turn into one stays")
	{
		const std::array<midi::FilterLine, 1> controls = {filter(LogicalTarget::Type, midi::LogicalType::Controller)};
		const std::array<midi::ActionLine, 1> actions = {{{LogicalTarget::Type, midi::LogicalOperation::SetFixed,
			static_cast<double>(midi::LogicalType::Registered), 0.0}}};
		const processors::LogicalRulesView rules{
			controls.data(), controls.size(), midi::LogicalFunction::Transform, actions.data(), actions.size()};
		ProcessEvent control;
		control.type = ProcessEvent::Type::Controller;
		control.key = 7;
		stage.handle(control, rules, out);
		REQUIRE(out.size() == 1);
		CHECK(!graph::isParameterController(out[0]));
		CHECK(out[0].key == 7);
	}
}

namespace
{
	// The registered controller of bank 2, index 3 at half of its 14 bits, at 10 on the first channel, as its four
	// control changes (each a channel, controller and 7-bit value).
	std::vector<std::vector<int>> registeredChanges()
	{
		return {{0, 101, 2}, {0, 100, 3}, {0, 6, 64}, {0, 38, 0}};
	}

	RenderController registeredController()
	{
		RenderController controller;
		controller.position = 10;
		controller.type = ControllerType::Registered;
		controller.number = (2 * 128) + 3;
		controller.value = 0x80000000U;
		return controller;
	}

	// Checks that the effect got the registered controller as the one MIDI 2.0 packet of status 2 (the bank, the index
	// and the value) that the effects get it as.
	void checkSeenAsOnePacket(const std::vector<plugin::Event>& seen)
	{
		REQUIRE(seen.size() == 1);
		CHECK(seen[0].type == plugin::EventType::Midi2);
		CHECK(seen[0].data[0] == 0x40200203U);
		CHECK(seen[0].data[1] == 0x80000000U);
	}
}

TEST_CASE("an effect in an insert, a send or a send before the modifiers gets a registered controller as one event, "
		  "which plays as its four control changes where it ends up",
	"[unit]")
{
	enum class Place : uint8_t
	{
		Insert,
		Send,
		SendBeforeModifiers
	};
	const Place place = GENERATE(Place::Insert, Place::Send, Place::SendBeforeModifiers);
	CAPTURE(static_cast<int>(place));
	auto effects = std::make_shared<TestEffects>();
	effects->recording = true;
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = std::make_unique<MidiSequence>();
	if (place == Place::Insert)
	{
		sequence->inserts.slots[0].effect = "transformer";
	}
	else
	{
		// To another instrument track, which gets every event.
		sequence->sends.slots[0].effect = "transformer";
		sequence->sendOutputs[0] = 7;
		sequence->sends.pre = place == Place::SendBeforeModifiers;
		sequence->modifiers.transpose = place == Place::SendBeforeModifiers ? 12 : 0;
	}
	sequence->controllers = {registeredController()};
	sequencer.setSequence(std::move(sequence));
	const EventBuffer out = playBlock(sequencer, {}, 0);
	checkSeenAsOnePacket(effects->seen);
	if (place != Place::Insert)
	{
		// The other instrument gets the four control changes, and no event of its own.
		CHECK(controlChanges(sequencer.sendOutput(0)) == registeredChanges());
		CHECK(sequencer.sendOutput(0)[0].offset == 10);
		CHECK(sequencer.sendOutput(0)[3].offset == 10);
	}
	CHECK(controlChanges(out) == registeredChanges()); // the track's own output has them too
}

TEST_CASE("a chased registered controller reaches the effects as one event, plays as its four control changes and "
		  "reaches the strip of a routed track as them",
	"[unit]")
{
	const bool intoStrip = GENERATE(false, true);
	CAPTURE(intoStrip);
	auto effects = std::make_shared<TestEffects>();
	effects->recording = true;
	MidiSequencer sequencer(effects);
	sequencer.prepareFor(48000.0, 128);
	auto sequence = withInsert("transformer");
	sequence->chase.push_back(makeChaseTrack({registeredController()}, {}, *sequence));
	sequence->chaseIntoStrip = intoStrip;
	sequencer.setSequence(std::move(sequence));
	MidiChase chase;
	chase.controllers = true;
	sequencer.setChase(chase);
	// The block starts a jump after the controller, which the chase then sends.
	const EventBuffer out = playBlock(sequencer, {}, 100);
	if (intoStrip)
	{
		// To the strip alone: its effects and its output have nothing of it.
		CHECK(effects->seen.empty());
		CHECK(out.empty());
		CHECK(controlChanges(*sequencer.stripChase()) == registeredChanges());
	}
	else
	{
		checkSeenAsOnePacket(effects->seen);
		CHECK(controlChanges(out) == registeredChanges());
		CHECK(sequencer.stripChase()->empty());
	}
}
