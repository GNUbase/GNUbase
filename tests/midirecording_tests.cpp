// SPDX-License-Identifier: GPL-3.0-or-later
// MIDI recording (#97, reference manual pp. 347-355, 1609-1616): record-enabled MIDI and instrument tracks record
// their MIDI input into parts, by the MIDI record mode, with record filter, auto quantize, snapping parts to bars,
// the catch range and retrospective recording, and they play all MIDI inputs while monitoring or record-enabled.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "platform/midi/sysex.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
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

	Json message(int64_t position, std::vector<int> bytes)
	{
		return {{"position", position}, {"bytes", std::move(bytes)}};
	}

	// Waits for the event, null after 10 s.
	Json waitFor(Client& client, const std::string& name)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> next = client.wait(std::chrono::milliseconds(50));
			const auto* event = next ? std::get_if<Event>(&*next) : nullptr;
			if (event != nullptr && event->name == name)
				return event->data;
		}
		return nullptr;
	}

	// The note-ons (0x90) and note-offs (0x80) an instrument played, as [status, pitch, frame].
	std::vector<std::vector<int64_t>> notesPlayed(Client& client)
	{
		std::vector<std::vector<int64_t>> notes;
		const Json capture = run(client, "midi.capture");
		for (const Json& captured : capture.at("captured"))
		{
			const auto status = captured.at("bytes").at(0).get<int64_t>() & 0xF0;
			if (status == 0x90 || status == 0x80)
				notes.push_back(
					{status, captured.at("bytes").at(1).get<int64_t>(), captured.at("position").get<int64_t>()});
		}
		return notes;
	}

	// A record-enabled instrument track playing the note probe, on the dummy device.
	struct Setup
	{
		explicit Setup(int blockSize = 64, std::vector<std::unique_ptr<gnubase::midi::Backend>> midi = {})
			: engine(gnubase::audio::makeBackends(), {}, std::move(midi))
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 1}});
			const Json added = run(client, "track.add", {{"type", "instrument"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"recordEnable", true}});
		}

		void inject(std::vector<Json> messages)
		{
			run(client, "midi.inject", {{"channel", channel}, {"messages", std::move(messages)}});
		}

		// Stops and waits until the recording is in the project.
		Json stop()
		{
			run(client, "transport.stop");
			run(client, "audio.render", {{"frames", 640}});
			return waitFor(client, "recording.added");
		}

		std::vector<Json> parts()
		{
			std::vector<Json> result;
			const Json project = run(client, "project.get");
			for (const Json& part : project.at("midiParts"))
				if (part.at("track") == track)
					result.push_back(part);
			std::sort(result.begin(), result.end(),
				[](const Json& a, const Json& b) { return a.at("position") < b.at("position"); });
			return result;
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
	};

	// The notes of a part as [position, length, pitch], sorted.
	std::vector<std::vector<int64_t>> notesOf(const Json& part)
	{
		std::vector<std::vector<int64_t>> notes;
		for (const Json& note : part.at("notes"))
			notes.push_back({note.at("position").get<int64_t>(), note.at("length").get<int64_t>(),
				note.at("pitch").get<int64_t>()});
		std::sort(notes.begin(), notes.end());
		return notes;
	}

	Json note(int64_t position, int64_t length, int pitch)
	{
		return {{"position", position}, {"length", length}, {"pitch", pitch}, {"velocity", 0.75}};
	}
}

TEST_CASE("MIDI injected through MCP is recorded with exact timing and plays back where it was played", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	Setup setup(blockSize);
	Client& client = setup.client;
	CHECK(run(client, "transport.record").at("recording") == true); // from frame 0 at position 0
	setup.inject({message(1000, {0x90, 60, 100}), message(2500, {0x90, 64, 90}), message(3000, {0x80, 60, 0}),
		message(4000, {0xB0, 1, 64}), message(5000, {0x90, 64, 0})});
	run(client, "audio.render", {{"frames", 6000}});
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(added.at("parts").size() == 1);

	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(parts[0].at("position") == 0); // snapped to the bars around it, by default
	CHECK(parts[0].at("length") == 4 * g_beatTicks);
	REQUIRE(parts[0].at("notes").size() == 2);
	REQUIRE(parts[0].at("controllers").size() == 1);
	CHECK(parts[0].at("controllers")[0].at("type") == "controller");
	CHECK(parts[0].at("controllers")[0].at("number") == 1);
	CHECK(std::abs(parts[0].at("controllers")[0].at("value").get<double>() - 0.5) < 0.01);

	// Playing it back, the instrument gets each note at the frame it was played at, counted from where playback
	// starts.
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 6000}});
	CHECK(notesPlayed(client) ==
		std::vector<std::vector<int64_t>>{
			{0x90, 60, start + 1000}, {0x90, 64, start + 2500}, {0x80, 60, start + 3000}, {0x80, 64, start + 5000}});
}

TEST_CASE("recording.get and recording.changed show what MIDI tracks record so far (#2884)", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	// The disk thread takes the input after the audio thread: waits for the state that has it.
	const auto recorded = [&](const std::function<bool(const Json& track)>& done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		Json track;
		do
		{
			const Json tracks = run(client, "recording.get").at("tracks");
			track = tracks.empty() ? Json() : tracks.at(0);
			if (!track.is_null() && done(track))
				return track;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		} while (std::chrono::steady_clock::now() < deadline);
		INFO("recording.get shows " << track.dump());
		FAIL("recording.get never showed what was played");
		return track;
	};

	SECTION("notes, held ones too, and controllers")
	{
		run(client, "transport.record");
		setup.inject({message(1000, {0x90, 60, 100}), message(2500, {0x80, 60, 0}), message(3000, {0x90, 64, 90}),
			message(4000, {0xB0, 1, 64})});
		run(client, "audio.render", {{"frames", 6400}});
		const Json track = recorded([](const Json& each) { return each.at("controllers").size() == 1; });
		CHECK(track.at("track") == setup.track);
		CHECK(track.at("recording") == true);
		CHECK(track.at("takes") == Json::array({{{"position", 0}, {"length", 6400}}}));
		REQUIRE(track.at("notes").size() == 2);
		CHECK(track.at("notes").at(0).at("position") == 1000);
		CHECK(track.at("notes").at(0).at("length") == 1500);
		CHECK(!track.at("notes").at(0).contains("held"));
		CHECK(track.at("notes").at(1).at("position") == 3000);
		CHECK(track.at("notes").at(1).at("held") == true);
		CHECK(track.at("notes").at(1).at("length") == 3400);
		CHECK(setup.parts().empty()); // nothing in the project yet
		const Json changed = waitFor(client, "recording.changed");
		REQUIRE(changed.is_object());
		CHECK(changed.at("tracks").at(0).at("track") == setup.track);

		// The held note and the take grow with playback until the key is released.
		run(client, "audio.render", {{"frames", 3200}});
		const Json grown = run(client, "recording.get").at("tracks").at(0);
		CHECK(grown.at("takes").at(0).at("length") == 9600);
		CHECK(grown.at("notes").at(1).at("length") == 6600);
		setup.inject({message(9600 + 400, {0x80, 64, 0})});
		run(client, "audio.render", {{"frames", 3200}});
		const Json released = recorded([](const Json& each) { return !each.at("notes").at(1).contains("held"); });
		CHECK(released.at("notes").at(1).at("length") == 7000);

		REQUIRE(setup.stop().is_object());
		CHECK(run(client, "recording.get").at("tracks").empty());
		REQUIRE(setup.parts().size() == 1);
		CHECK(setup.parts()[0].at("notes").size() == 2);
	}
	SECTION("cycle laps")
	{
		run(client, "transport.set", {{"left", 0}, {"right", 4800}, {"cycle", true}});
		run(client, "transport.record");
		setup.inject({message(1000, {0x90, 60, 100}), message(6400, {0x90, 62, 100})});
		run(client, "audio.render", {{"frames", 8000}});
		const Json track = recorded([](const Json& each) { return each.at("notes").size() == 2; });
		CHECK(track.at("takes") ==
			Json::array({{{"position", 0}, {"length", 4800}}, {{"position", 0}, {"length", 3200}}}));
		CHECK(track.at("notes").at(0).at("take") == 0);
		CHECK(track.at("notes").at(0).at("length") == 3800); // up to the lap's end
		CHECK(track.at("notes").at(1).at("take") == 1);
		CHECK(track.at("notes").at(1).at("position") == 1600);
		CHECK(track.at("notes").at(1).at("held") == true);
		REQUIRE(setup.stop().is_object());
	}
	SECTION("punch in")
	{
		run(client, "transport.set", {{"left", 2400}, {"punchIn", true}});
		run(client, "transport.play");
		setup.inject({message(1000, {0x90, 60, 100}), message(1500, {0x80, 60, 0}), message(3000, {0x90, 62, 100})});
		run(client, "audio.render", {{"frames", 4800}});
		const Json track = recorded([](const Json& each) { return !each.at("notes").empty(); });
		CHECK(track.at("takes") == Json::array({{{"position", 2400}, {"length", 2400}}}));
		REQUIRE(track.at("notes").size() == 1);
		CHECK(track.at("notes").at(0).at("pitch") == 62);
		REQUIRE(setup.stop().is_object());
	}
	SECTION("a recording without input ends with recording.changed")
	{
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 1600}});
		recorded([](const Json& each) { return each.at("takes").size() == 1; });
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 640}});
		Json changed;
		do
			changed = waitFor(client, "recording.changed");
		while (changed.is_object() && !changed.at("tracks").empty());
		CHECK(changed.is_object());
		CHECK(run(client, "recording.get").at("tracks").empty());
		CHECK(setup.parts().empty());
	}
}

TEST_CASE("recorded controllers take Type of New Controller Events, but CC 0, 32, 64, 98 to 101 and 120 to 122 "
		  "stay steps",
	"[integration]")
{
	// #737, reference manual p. 1159: the setting applies to recorded MIDI CC events, but bank select, sustain, the
	// parameter numbers of registered and assignable controllers and the channel mode messages are always recorded as
	// steps.
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.newControllerEvents"}, {"value", "ramp"}});
	CHECK(run(client, "transport.record").at("recording") == true);
	setup.inject({message(1000, {0xB0, 7, 64}), message(2000, {0xB0, 0, 5}), message(3000, {0xB0, 32, 5}),
		message(4000, {0xB0, 64, 127}), message(5000, {0xB0, 98, 5}), message(6000, {0xB0, 101, 1}),
		message(7000, {0xB0, 120, 0}), message(8000, {0xB0, 121, 0}), message(9000, {0xB0, 122, 0})});
	run(client, "audio.render", {{"frames", 10000}});
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	std::map<int, Json> byNumber;
	for (const Json& controller : parts[0].at("controllers"))
		byNumber[controller.at("number").get<int>()] = controller;
	REQUIRE(byNumber.size() == 9);
	CHECK(byNumber.at(7).at("curve") == "ramp");
	for (const int number : {0, 32, 64, 98, 101, 120, 121, 122})
		CHECK(!byNumber.at(number).contains("curve"));
}

TEST_CASE("only record-enabled MIDI tracks record, and only what comes while the transport records", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const Json other = run(client, "track.add", {{"type", "midi"}});
	run(client, "channel.set", {{"channel", other.at("channel").at("id")}, {"output", setup.channel}});
	run(client, "midi.inject",
		{{"channel", other.at("channel").at("id")},
			{"messages", {message(1000, {0x90, 50, 100}), message(1500, {0x80, 50, 0})}}});
	setup.inject({message(200, {0x90, 40, 100}), message(300, {0x80, 40, 0})}); // before recording
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.record");
	setup.inject({message(1000, {0x90, 62, 100}), message(1500, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 2000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("notes").size() == 1);
	CHECK(parts[0].at("notes")[0].at("pitch") == 62);
	const Json project = run(client, "project.get");
	for (const Json& part : project.at("midiParts"))
		CHECK(part.at("track") == setup.track);

	// Disarmed, the track records nothing.
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	run(client, "transport.record");
	setup.inject({message(5000, {0x90, 62, 100}), message(5500, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 4000}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	CHECK(setup.parts().size() == 1);
}

TEST_CASE("cycle recording mixes every lap into one part, notes held at a lap's end end there", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}});
	run(client, "transport.record");
	setup.inject(
		{message(g_beat, {0x90, 60, 100}), message(2 * g_beat, {0x80, 60, 0}), message(3 * g_beat, {0x90, 62, 100}),
			message((4 + 2) * g_beat, {0x90, 64, 100}), message((4 + 3) * g_beat, {0x80, 64, 0})});
	run(client, "audio.render", {{"frames", 8 * g_beat}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(parts[0].at("position") == 0);
	CHECK(parts[0].at("length") == 4 * g_beatTicks);
	CHECK(notesOf(parts[0]) ==
		std::vector<std::vector<int64_t>>{
			{g_beatTicks, g_beatTicks, 60}, {2 * g_beatTicks, g_beatTicks, 64}, {3 * g_beatTicks, g_beatTicks, 62}});
}

TEST_CASE(
	"recording.add puts MIDI into new parts, merges it into a part or replaces what the part had", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const auto existing = [&client, &setup]
	{
		const ObjectId part =
			run(client, "midiPart.add", {{"track", setup.track}, {"position", 0}, {"length", 4 * g_beatTicks}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		run(client, "note.add",
			{{"part", part}, {"notes", {note(0, g_beatTicks, 48), note(2 * g_beatTicks, g_beatTicks, 50)}}});
		return part;
	};
	const auto record = [&client, &setup](const std::string& mode)
	{
		return run(client, "recording.add",
			{{"midiMode", mode},
				{"tracks",
					{{{"track", setup.track}, {"takes", {{{"position", 2 * g_beat}, {"length", 4 * g_beat}}}},
						{"notes", {note(2 * g_beat, g_beat, 60), note(5 * g_beat, g_beat, 62)}}}}}});
	};

	SECTION("new parts")
	{
		existing();
		CHECK(record("newParts").at("parts").size() == 1);
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 2);
		CHECK(parts[1].at("position") == 2 * g_beatTicks); // not snapped without snapToBars
		CHECK(parts[1].at("length") == 4 * g_beatTicks);
		CHECK(notesOf(parts[1]) ==
			std::vector<std::vector<int64_t>>{{0, g_beatTicks, 60}, {3 * g_beatTicks, g_beatTicks, 62}});
		CHECK(notesOf(parts[0]).size() == 2);
		run(client, "history.undo"); // one undo step
		CHECK(setup.parts().size() == 1);
	}
	SECTION("merge")
	{
		const ObjectId part = existing();
		CHECK(record("merge").at("parts") == Json::array({part}));
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(parts[0].at("position") == 0);
		CHECK(parts[0].at("length") == 6 * g_beatTicks); // grown to hold the recording
		CHECK(notesOf(parts[0]) ==
			std::vector<std::vector<int64_t>>{{0, g_beatTicks, 48}, {2 * g_beatTicks, g_beatTicks, 50},
				{2 * g_beatTicks, g_beatTicks, 60}, {5 * g_beatTicks, g_beatTicks, 62}});
	}
	SECTION("replace")
	{
		existing();
		record("replace");
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(notesOf(parts[0]) ==
			std::vector<std::vector<int64_t>>{
				{0, g_beatTicks, 48}, {2 * g_beatTicks, g_beatTicks, 60}, {5 * g_beatTicks, g_beatTicks, 62}});
	}
	SECTION("snapped to bars")
	{
		run(client, "recording.add",
			{{"snapToBars", true},
				{"tracks",
					{{{"track", setup.track}, {"takes", {{{"position", 5 * g_beat}, {"length", 4 * g_beat}}}},
						{"notes", {note(6 * g_beat, g_beat, 60)}}}}}});
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(parts[0].at("position") == 4 * g_beatTicks); // bar 2 to bar 4
		CHECK(parts[0].at("length") == 8 * g_beatTicks);
		CHECK(notesOf(parts[0]) == std::vector<std::vector<int64_t>>{{2 * g_beatTicks, g_beatTicks, 60}});
	}
	SECTION("replace snapped to bars removes only what the take overlaps")
	{
		const ObjectId part =
			run(client, "midiPart.add", {{"track", setup.track}, {"position", 0}, {"length", 8 * g_beatTicks}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		run(client, "note.add",
			{{"part", part},
				{"notes", {note(4 * g_beatTicks, g_beatTicks, 48), note(6 * g_beatTicks, g_beatTicks, 50)}}});
		// Bar 2 beat 3 to bar 3 beat 2.
		run(client, "recording.add",
			{{"midiMode", "replace"}, {"snapToBars", true},
				{"tracks",
					{{{"track", setup.track}, {"takes", {{{"position", 6 * g_beat}, {"length", 3 * g_beat}}}},
						{"notes", {note(7 * g_beat, g_beat, 60)}}}}}});
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(parts[0].at("position") == 0);
		CHECK(parts[0].at("length") == 12 * g_beatTicks); // grown to the end of bar 3
		CHECK(notesOf(parts[0]) ==
			std::vector<std::vector<int64_t>>{
				{4 * g_beatTicks, g_beatTicks, 48}, {7 * g_beatTicks, g_beatTicks, 60}}); // bar 2 beat 1 survives
	}
}

TEST_CASE("recording.add checks what it gets for MIDI and audio tracks", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	CHECK_THAT(reject(client, "recording.add",
				   {{"tracks", {{{"track", setup.track}, {"path", "x.wav"}, {"takes", Json::array()}}}}}),
		ContainsSubstring("records MIDI"));
	CHECK_THAT(reject(client, "recording.add", {{"tracks", {{{"track", setup.track}, {"takes", Json::array()}}}}}),
		ContainsSubstring("needs a take"));
	const ObjectId audio = run(client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "recording.add",
				   {{"tracks", {{{"track", audio}, {"takes", {{{"position", 0}, {"length", 10}}}}}}}}),
		ContainsSubstring("needs the path"));
	CHECK_THAT(reject(client, "recording.add", {{"midiMode", "overdub"}, {"tracks", Json::array()}}),
		ContainsSubstring("midiMode"));
}

TEST_CASE("auto quantize quantizes recorded notes", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "quantize.set", {{"autoQuantize", true}, {"settings", {{"grid", "1/4"}}}});
	run(client, "recording.add",
		{{"tracks",
			{{{"track", setup.track}, {"takes", {{{"position", 0}, {"length", 4 * g_beat}}}},
				{"notes", {note(g_beat + 300, g_beat, 60)}}}}}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("notes").size() == 1);
	CHECK(parts[0].at("notes")[0].at("position") == g_beatTicks);
}

TEST_CASE("the record filter leaves MIDI out of recordings but lets it play", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set",
		{{"key", "midi.recordFilter"}, {"value", {{"types", {"controllers"}}, {"channels", {2}}}}});
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 7, 100}), message(1000, {0x90, 60, 100}), message(1000, {0x91, 61, 100}),
		message(1500, {0x80, 60, 0}), message(1500, {0x81, 61, 0}), message(1600, {0xE0, 0, 80})});
	run(client, "audio.render", {{"frames", 2000}});
	CHECK(run(client, "midi.capture").at("captured").size() >= 6); // everything played
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("notes").size() == 1);
	CHECK(parts[0].at("notes")[0].at("pitch") == 60);
	REQUIRE(parts[0].at("controllers").size() == 1);
	CHECK(parts[0].at("controllers")[0].at("type") == "pitchBend");
}

TEST_CASE("the catch range records input from just before recording started at its start", "[integration]")
{
	const bool caught = GENERATE(false, true);
	Setup setup(100);
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	if (caught)
		run(client, "settings.set", {{"key", "midi.recordCatchRange"}, {"value", 50}}); // 2400 frames
	setup.inject({message(500, {0x90, 60, 100})});
	run(client, "audio.render", {{"frames", 1000}});
	run(client, "transport.record"); // from frame 1000, at position 0
	setup.inject({message(3000, {0x80, 60, 0}), message(3500, {0x90, 62, 100}), message(4000, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 5000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	const std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	if (caught)
	{
		REQUIRE(notes.size() == 2);
		CHECK(notes[0][0] == 0);
		CHECK(notes[0][2] == 60);
	}
	else
	{
		REQUIRE(notes.size() == 1);
		CHECK(notes[0][2] == 62);
	}
}

TEST_CASE(
	"notes caught at a recording's start aren't caught again by the next one within the catch range", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "settings.set", {{"key", "midi.recordCatchRange"}, {"value", 1000}}); // 48000 frames
	setup.inject({message(500, {0x90, 60, 100}), message(600, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 1000}});
	run(client, "transport.record"); // shorter than the catch range
	run(client, "audio.render", {{"frames", 5000}});
	REQUIRE(setup.stop().is_object());
	run(client, "transport.locate", {{"position", 48000}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "transport.record");
	setup.inject({message(1000, {0x90, 62, 100}), message(2000, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 5000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 2);
	REQUIRE(notesOf(parts[0]).size() == 1);
	CHECK(notesOf(parts[0])[0][2] == 60);
	const std::vector<std::vector<int64_t>> notes = notesOf(parts[1]);
	REQUIRE(notes.size() == 1);
	CHECK(notes[0][2] == 62);
}

TEST_CASE("the catch range leaves out input from before the audio device was set again", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "settings.set", {{"key", "midi.recordCatchRange"}, {"value", 1000}}); // 48000 frames
	run(client, "audio.render", {{"frames", 20000}});
	setup.inject({message(20100, {0x90, 60, 100}), message(20200, {0x80, 60, 0})}); // in stop mode, recorded by none
	run(client, "audio.render", {{"frames", 1000}});
	// The new device counts its frames from 0 again: the note's old frames are within the next start's catch range.
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	run(client, "audio.render", {{"frames", 30000}});
	run(client, "transport.record"); // from the new device's frame 30000
	setup.inject({message(31000, {0x90, 62, 100}), message(32000, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 5000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	const std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	REQUIRE(notes.size() == 1);
	CHECK(notes[0][2] == 62);
}

TEST_CASE("retrospective recording inserts what a track's input played while it didn't record", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}}), ContainsSubstring("nothing"));

	// In stop mode, at the cursor, with its timing.
	setup.inject({message(1000, {0x90, 60, 100}), message(1000 + g_beat, {0x80, 60, 0}),
		message(1000 + g_beat, {0x90, 62, 100}), message(1000 + (2 * g_beat), {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 1000 + (3 * g_beat)}});
	run(client, "transport.locate", {{"position", 2 * g_beat}});
	run(client, "audio.render", {{"frames", 64}});
	// A locked track takes nothing (#2929), and the buffer keeps it.
	run(client, "track.set", {{"track", setup.track}, {"lock", true}});
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}}), ContainsSubstring("locked"));
	run(client, "track.set", {{"track", setup.track}, {"lock", false}});
	const Json added = run(client, "midi.insertRetrospective", {{"track", setup.track}});
	CHECK(added.at("parts").size() == 1);
	std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(parts[0].at("position") == 2 * g_beatTicks);
	CHECK(notesOf(parts[0]) == std::vector<std::vector<int64_t>>{{0, g_beatTicks, 60}, {g_beatTicks, g_beatTicks, 62}});

	// New input after an insert starts the buffer afresh; during playback it goes where it played.
	const auto now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.locate", {{"position", 8 * g_beat}});
	run(client, "transport.play");
	setup.inject({message(now + g_beat, {0x90, 64, 100}), message(now + (2 * g_beat), {0x80, 64, 0})});
	run(client, "audio.render", {{"frames", 3 * g_beat}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}});
	parts = setup.parts();
	REQUIRE(parts.size() == 2);
	CHECK(parts[1].at("position") == 9 * g_beatTicks);
	CHECK(notesOf(parts[1]) == std::vector<std::vector<int64_t>>{{0, g_beatTicks, 64}});

	run(client, "midi.clearRetrospective", {{"track", setup.track}});
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}}), ContainsSubstring("nothing"));
}

TEST_CASE("Insert from All MIDI Inputs inserts into the track what came in at all MIDI inputs (#641)", "[integration]")
{
	// Reference manual p. 354: its own buffer, before the tracks' routing, so a track that neither monitors nor is
	// record-enabled, and whose own buffer holds nothing, gets it too.
	Setup setup;
	Client& client = setup.client;
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"midiInput", "none"}});
	const auto key = [&](std::vector<int> bytes)
	{
		run(client, "midi.keyboard", {{"messages", Json::array({{{"bytes", std::move(bytes)}}})}});
		run(client, "audio.render", {{"frames", 640}});
	};
	key({0x90, 60, 100});
	key({0x80, 60, 0});
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}}), ContainsSubstring("nothing"));
	run(client, "midi.insertRetrospective", {{"track", setup.track}, {"allInputs", true}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("notes").size() == 1);
	CHECK(parts[0].at("notes")[0].at("pitch") == 60);

	// Empty All Buffers empties it too.
	key({0x90, 62, 100});
	run(client, "midi.clearRetrospective");
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}, {"allInputs", true}}),
		ContainsSubstring("nothing"));
}

TEST_CASE("input in stop mode on the next audio device leaves out the old device's input in stop mode", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	run(client, "audio.render", {{"frames", 20000}});
	setup.inject({message(20100, {0x90, 60, 100}), message(20200, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 1000}});
	// The new device counts its frames from 0 again, far less than 30 s after the old one's last input.
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	setup.inject({message(1000, {0x90, 62, 100}), message(1000 + g_beat, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 1000 + (2 * g_beat)}});
	run(client, "transport.locate", {{"position", 2 * g_beat}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(parts[0].at("position") == 2 * g_beatTicks);
	CHECK(notesOf(parts[0]) == std::vector<std::vector<int64_t>>{{0, g_beatTicks, 62}});
}

TEST_CASE("input in stop mode on the next device leaves out only the old device's input in stop mode, after a "
		  "pause it starts the buffer afresh",
	"[integration]")
{
	// Stop mode, playback, then stop mode again on the next device, before or after the playback, or on the same
	// device after a pause of over 30 s (reference manual p. 354). The insert places input in stop mode by its frames,
	// which can't be counted across devices, but input during playback where it played.
	const int next = GENERATE(0, 1, 2); // the device changes before the playback, after it, or not at all
	Setup setup(4096);
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	const auto now = [&client] { return run(client, "audio.get").at("position").get<int64_t>(); };
	const auto play = [&]
	{
		const int64_t from = now();
		run(client, "transport.locate", {{"position", 8 * g_beat}});
		run(client, "transport.play");
		setup.inject({message(from + g_beat, {0x90, 64, 100}), message(from + (2 * g_beat), {0x80, 64, 0})});
		run(client, "audio.render", {{"frames", 3 * g_beat}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 4096}});
	};
	const auto setDevice = [&client]
	{ run(client, "audio.setDevice", {{"blockSize", 4096}, {"inputChannels", 0}, {"captureSeconds", 1}}); };
	run(client, "audio.render", {{"frames", 20480}});
	setup.inject({message(20500, {0x90, 60, 100}), message(20600, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 4096}});
	if (next == 0)
		setDevice();
	play();
	if (next == 1)
		setDevice();
	if (next == 2)
		run(client, "audio.render", {{"frames", 62 * g_beat}}); // 31 s
	const int64_t from = now();
	setup.inject({message(from + 1000, {0x90, 62, 100}), message(from + 1000 + g_beat, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 1000 + (2 * g_beat)}});
	run(client, "transport.locate", {{"position", 2 * g_beat}});
	run(client, "audio.render", {{"frames", 4096}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(parts[0].at("position") == 2 * g_beatTicks);
	if (next == 2)
		CHECK(notesOf(parts[0]) == std::vector<std::vector<int64_t>>{{0, g_beatTicks, 62}});
	else // the played note stays where it played
		CHECK(notesOf(parts[0]) ==
			std::vector<std::vector<int64_t>>{{0, g_beatTicks, 62}, {7 * g_beatTicks, g_beatTicks, 64}});
}

TEST_CASE("input in stop mode after a pause keeps what the buffer holds from playback alone", "[integration]")
{
	// The pause starts the buffer afresh only after input in stop mode (reference manual p. 354).
	Setup setup(4096);
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	run(client, "transport.locate", {{"position", 8 * g_beat}});
	run(client, "transport.play");
	setup.inject({message(g_beat, {0x90, 64, 100}), message(2 * g_beat, {0x80, 64, 0})});
	run(client, "audio.render", {{"frames", 3 * g_beat}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 62 * g_beat}}); // 31 s
	const int64_t from = run(client, "audio.get").at("position").get<int64_t>();
	setup.inject({message(from + 1000, {0x90, 62, 100}), message(from + 1000 + g_beat, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 1000 + (2 * g_beat)}});
	run(client, "transport.locate", {{"position", 2 * g_beat}});
	run(client, "audio.render", {{"frames", 4096}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(notesOf(parts[0]).size() == 2);
}

TEST_CASE("drum sounds auditioned with midi.inject drumSounds are neither recorded nor kept", "[integration]")
{
	// The drum editor auditions a sound (reference manual p. 1236), which is no MIDI input. With the I-notes of the
	// bass drum (36) and the low tom (45) swapped, an auditioned 36 recorded through the I-notes would become 45.
	const bool recording = GENERATE(false, true);
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", recording}});
	const Json gm = run(client, "project.get").at("drumMaps").at(0).at("id");
	const Json map = run(client, "drumMap.add", {{"copy", gm}, {"track", setup.track}}).at("map").at("id");
	run(client, "drumMap.set",
		{{"map", map}, {"sounds", {{{"pitch", 36}, {"iNote", 45}}, {{"pitch", 45}, {"iNote", 36}}}}});
	run(client, "audio.render", {{"frames", 64}}); // the new graph
	if (recording)
		run(client, "transport.record");
	run(client, "midi.inject",
		{{"channel", setup.channel}, {"drumSounds", true},
			{"messages", {message(1000, {0x90, 36, 100}), message(1000 + g_beat, {0x80, 36, 0})}}});
	// Played in, the I-note 45 is the bass drum.
	setup.inject({message(1000 + (2 * g_beat), {0x90, 45, 100}), message(1000 + (3 * g_beat), {0x80, 45, 0})});
	run(client, "audio.render", {{"frames", 1000 + (4 * g_beat)}});
	if (recording)
		REQUIRE(setup.stop().is_object());
	else
		run(client, "midi.insertRetrospective", {{"track", setup.track}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	const std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	REQUIRE(notes.size() == 1);
	CHECK(notes[0][1] == g_beatTicks);
	CHECK(notes[0][2] == 36);
}

TEST_CASE("the retrospective buffer keeps the last midi.retrospectiveEvents events, none with 0", "[integration]")
{
	const int64_t size = GENERATE(0, 2);
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "settings.set", {{"key", "midi.retrospectiveEvents"}, {"value", size}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	setup.inject({message(1000, {0x90, 60, 100}), message(1000 + g_beat, {0x80, 60, 0}),
		message(1000 + g_beat, {0x90, 62, 100}), message(1000 + (2 * g_beat), {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 1000 + (3 * g_beat)}});
	if (size == 0)
	{
		CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}}), ContainsSubstring("nothing"));
		return;
	}
	run(client, "midi.insertRetrospective", {{"track", setup.track}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(notesOf(parts[0]) == std::vector<std::vector<int64_t>>{{0, g_beatTicks, 62}}); // the second note only
}

TEST_CASE("MIDI and instrument tracks play all MIDI inputs while they monitor or are record-enabled", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Setup setup(64, std::move(midi));
	Client& client = setup.client;
	run(client, "midi.ports"); // opens the inputs
	const auto keys = backend.openOutput("Keys");
	constexpr gnubase::HostTime second = 1000000000;
	gnubase::audio::MidiMessage on;
	on.size = 3;
	on.bytes = {0x90, 60, 100};
	gnubase::audio::MidiMessage off = on;
	off.bytes = {0x80, 60, 0};
	const auto played = [&](const Json& changes)
	{
		Json parameters = changes;
		parameters["channel"] = setup.channel;
		run(client, "channel.set", parameters);
		run(client, "audio.render", {{"frames", 64}}); // the new graph
		run(client, "midi.capture", {{"start", true}});
		keys->send(on, gnubase::hostTime() - second); // the next block's first frame
		run(client, "audio.render", {{"frames", 64}});
		keys->send(off, gnubase::hostTime() - second);
		run(client, "audio.render", {{"frames", 64}});
		return notesPlayed(client).size();
	};
	CHECK(played({{"recordEnable", true}}) == 2);
	CHECK(played({{"recordEnable", false}}) == 0);
	CHECK(played({{"monitor", true}}) == 2);
	CHECK(played({{"midiInput", "none"}}) == 0);
	// Or a single input port (reference manual p. 348, #641), also one outside all MIDI inputs.
	CHECK(played({{"midiInput", "dummy/in/Keys"}}) == 2);
	CHECK(played({{"midiInput", "dummy/in/Other"}}) == 0);
	run(client, "midi.setPort", {{"id", "Keys"}, {"input", true}, {"inAllInputs", false}});
	CHECK(played({{"midiInput", "all"}}) == 0);
	CHECK(played({{"midiInput", "dummy/in/Keys"}}) == 2);
	run(client, "midi.setPort", {{"id", "Keys"}, {"input", true}, {"inAllInputs", true}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", setup.channel}, {"midiInput", "Keys"}}),
		ContainsSubstring("midiInput"));

	// What a record-enabled track receives there is recorded.
	played({{"midiInput", "all"}, {"monitor", false}, {"recordEnable", true}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 64}});
	keys->send(on, gnubase::hostTime() - second);
	run(client, "audio.render", {{"frames", 640}});
	keys->send(off, gnubase::hostTime() - second);
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(setup.stop().is_object());
	REQUIRE(setup.parts().size() == 1);
	CHECK(setup.parts()[0].at("notes").size() == 1);
}

TEST_CASE("MIDI thru leaves out what its filter and Record-Enable allows MIDI Thru say, and it still records",
	"[integration]")
{
	// Reference manual pp. 1613, 1615 (#3373).
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Setup setup(64, std::move(midi));
	Client& client = setup.client;
	run(client, "midi.ports"); // opens the inputs
	const auto keys = backend.openOutput("Keys");
	const auto send = [&](uint8_t status, uint8_t key, uint8_t value)
	{
		gnubase::audio::MidiMessage message;
		message.size = 3;
		message.bytes = {status, key, value};
		keys->send(message, gnubase::hostTime() - 1000000000); // the next block's first frame
		run(client, "audio.render", {{"frames", 64}});
	};
	const auto played = [&]
	{
		std::vector<std::vector<int>> messages;
		const Json capture = run(client, "midi.capture");
		for (const Json& captured : capture.at("captured"))
			messages.push_back(captured.at("bytes").get<std::vector<int>>());
		return messages;
	};
	const auto set = [&](const char* key, const Json& value)
	{
		run(client, "settings.set", {{"key", key}, {"value", value}});
		run(client, "audio.render", {{"frames", 64}}); // the new graph
		played();
	};
	const auto record = [&]
	{
		run(client, "transport.record");
		send(0x90, 60, 100);
		send(0xB0, 7, 100);
		send(0x91, 62, 100);
		send(0x80, 60, 0);
		send(0x81, 62, 0);
		std::vector<std::vector<int>> messages = played();
		REQUIRE(setup.stop().is_object());
		played();
		return messages;
	};
	const std::vector<int> on = {0x90, 60, 100};
	const std::vector<int> off = {0x80, 60, 0};

	SECTION("message types")
	{
		set("midi.thruFilter", {{"types", {"controllers"}}});
		CHECK(record() == std::vector<std::vector<int>>{on, {0x91, 62, 100}, off, {0x81, 62, 0}});
		CHECK(setup.parts().at(0).at("notes").size() == 2);
		CHECK(setup.parts().at(0).at("controllers").size() == 1);
	}
	SECTION("the channels and controllers of midi.recordFilter")
	{
		set("midi.recordFilter", {{"channels", {2}}, {"controllers", {7}}});
		CHECK(record() == std::vector<std::vector<int>>{on, off});
		CHECK(setup.parts().at(0).at("notes").size() == 1);
		CHECK(setup.parts().at(0).at("controllers").empty());
	}
	SECTION("Record-Enable allows MIDI Thru")
	{
		set("midi.recordEnableThru", false);
		CHECK(record().empty());
		CHECK(setup.parts().at(0).at("notes").size() == 2);
		// The note display's feedback, which is no MIDI thru, and the input of a track that monitors play.
		run(client, "midi.inject", {{"channel", setup.channel}, {"messages", {message(0, {0x90, 60, 100})}}});
		run(client, "audio.render", {{"frames", 64}});
		run(client, "midi.inject", {{"channel", setup.channel}, {"messages", {message(0, {0x80, 60, 0})}}});
		run(client, "audio.render", {{"frames", 64}});
		CHECK(played() == std::vector<std::vector<int>>{on, off});
		run(client, "channel.set", {{"channel", setup.channel}, {"monitor", true}});
		run(client, "audio.render", {{"frames", 64}});
		played();
		const std::vector<std::vector<int>> monitored = record();
		CHECK(std::count(monitored.begin(), monitored.end(), on) == 1);
	}
	SECTION("injected MIDI plays with its per-note expression while Record-Enable allows MIDI Thru is off")
	{
		set("midi.recordEnableThru", false);
		run(client, "midi.inject",
			{{"channel", setup.channel}, {"mpe", {{"mode", "lower"}}},
				{"messages", {message(0, {0x91, 60, 100}), message(0, {0xD1, 50})}}});
		run(client, "audio.render", {{"frames", 64}});
		const std::vector<std::vector<int>> messages = played();
		CHECK(std::count(messages.begin(), messages.end(), std::vector<int>{0x91, 60, 100}) == 1);
		CHECK(std::count(messages.begin(), messages.end(), std::vector<int>{0xD1, 50}) == 1);
	}
	SECTION("a track without MIDI thru plays injected MIDI through the inserts above the divider")
	{
		run(client, "channel.set",
			{{"channel", setup.channel}, {"recordEnable", false},
				{"midiInserts",
					{{"divider", 1},
						{"slots", {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}}}}}});
		const bool filtered = GENERATE(false, true);
		if (filtered)
			set("midi.thruFilter", {{"types", {"notes"}}});
		else
			set("midi.recordEnableThru", false);
		run(client, "midi.inject", {{"channel", setup.channel}, {"messages", {message(0, {0x90, 60, 100})}}});
		run(client, "audio.render", {{"frames", 64}});
		CHECK(played() == std::vector<std::vector<int>>{on, {0x90, 72, 100}});
	}
	SECTION("the chord pads play only while the track monitors")
	{
		run(client, "channel.set", {{"channel", setup.channel}, {"midiInput", "chordPads"}});
		const auto pad = [&]
		{
			for (const std::vector<int>& bytes : {on, off})
			{
				run(client, "midi.keyboard", {{"chordPads", true}, {"messages", {{{"bytes", bytes}}}}});
				run(client, "audio.render", {{"frames", 64}});
			}
			return played();
		};
		CHECK(pad() == std::vector<std::vector<int>>{on, off});
		set("midi.recordEnableThru", false);
		CHECK(pad().empty());
		run(client, "channel.set", {{"channel", setup.channel}, {"monitor", true}});
		run(client, "audio.render", {{"frames", 64}});
		CHECK(pad() == std::vector<std::vector<int>>{on, off});
	}
	SECTION("a key and a pedal held as the filter comes on end with their release")
	{
		send(0x90, 60, 100);
		send(0xB0, 64, 127);
		CHECK(played().size() == 2);
		set("midi.recordEnableThru", false);
		send(0x90, 64, 100);
		send(0x80, 64, 0);
		send(0x80, 60, 0);
		send(0xB0, 64, 0);
		send(0xB0, 64, 0);
		CHECK(played() == std::vector<std::vector<int>>{off, {0xB0, 64, 0}});
	}
}

namespace
{
	// An instrument track, its MIDI input the loopback Keys, whose output sends what the test plays.
	struct Keys
	{
		Keys() : setup(64, backends(&backend)), output(backend->openOutput("Keys"))
		{
			run(setup.client, "midi.ports"); // opens the inputs
			run(setup.client, "audio.render", {{"frames", 64}});
		}

		static std::vector<std::unique_ptr<gnubase::midi::Backend>> backends(gnubase::midi::DummyBackend** dummy)
		{
			auto made = std::make_unique<gnubase::midi::DummyBackend>();
			*dummy = made.get();
			made->addLoopback("Keys");
			std::vector<std::unique_ptr<gnubase::midi::Backend>> all;
			all.push_back(std::move(made));
			return all;
		}

		// Sends a SysEx as an input gives it, for the next block's first frame, which it plays.
		void send(const std::vector<uint8_t>& bytes)
		{
			gnubase::midi::SysexStream stream;
			stream.take(bytes.data(), bytes.size(), [this](const gnubase::audio::MidiMessage& message)
				{ output->send(message, gnubase::hostTime() - 1000000000); });
			run(setup.client, "audio.render", {{"frames", 64}});
		}

		gnubase::midi::DummyBackend* backend = nullptr;
		Setup setup;
		std::unique_ptr<gnubase::midi::Output> output;
	};

	std::vector<uint8_t> dump(size_t size)
	{
		std::vector<uint8_t> bytes(size);
		for (size_t i = 0; i < size; ++i)
			bytes[i] = static_cast<uint8_t>((i * 7) % 128);
		bytes.front() = 0xF0;
		bytes.back() = 0xF7;
		return bytes;
	}

	std::vector<std::vector<uint8_t>> sysexOf(const Json& part)
	{
		std::vector<std::vector<uint8_t>> messages;
		for (const Json& controller : part.at("controllers"))
			if (controller.at("type") == "sysEx")
				messages.push_back(controller.at("data").get<std::vector<uint8_t>>());
		return messages;
	}
}

TEST_CASE("SysEx from a MIDI input is recorded whole, unless the record filter leaves it out", "[integration]")
{
	// Reference manual pp. 351, 1256-1257, 1613 (#3373).
	Keys keys;
	Setup& setup = keys.setup;
	Client& client = setup.client;
	CHECK(run(client, "settings.get", {{"key", "midi.thruFilter"}}).at("value") == Json({{"types", {"sysEx"}}}));
	// A panel's parameter change, a patch's dump and the longest one, as an input hands them on; a second track gets
	// them too.
	const std::vector<std::vector<uint8_t>> sent = {{0xF0, 0x7D, 0x10, 0x20, 0xF7}, dump(300), dump(65536)};
	const Json second = run(client, "track.add", {{"type", "midi"}});
	run(client, "channel.set", {{"channel", second.at("channel").at("id")}, {"recordEnable", true}});
	const auto record = [&]
	{
		run(client, "audio.render", {{"frames", 64}});
		run(client, "transport.record");
		for (const std::vector<uint8_t>& bytes : sent)
			keys.send(bytes);
		return setup.stop();
	};

	SECTION("recorded")
	{
		run(client, "settings.set", {{"key", "midi.recordFilter"}, {"value", {{"channels", {1}}}}}); // it has none
		run(client, "settings.set", {{"key", "midi.insertResetEvents"}, {"value", true}});
		REQUIRE(record().at("parts").size() == 2);
		const Json project = run(client, "project.get");
		REQUIRE(project.at("midiParts").size() == 2);
		for (const Json& part : project.at("midiParts"))
		{
			CHECK(sysexOf(part) == sent);
			CHECK(part.at("controllers").size() == 3); // no reset on a channel of its own
			for (size_t i = 0; i < 3; ++i)
				CHECK(part.at("controllers").at(i).at("position") ==
					std::llround(static_cast<double>(i) * 64 * g_beatTicks / g_beat));
		}
	}
	SECTION("filtered")
	{
		run(client, "settings.set", {{"key", "midi.recordFilter"}, {"value", {{"types", {"sysEx"}}}}});
		CHECK(record().is_null()); // nothing was recorded
		CHECK(setup.parts().empty());
	}
	SECTION("recording.get leaves the bytes out")
	{
		run(client, "transport.record");
		keys.send(sent[1]);
		Json tracks;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			tracks = run(client, "recording.get").at("tracks");
			if (!tracks.empty() && !tracks.at(0).at("controllers").empty())
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		REQUIRE(!tracks.empty());
		REQUIRE(tracks.at(0).at("controllers").size() == 1);
		CHECK(tracks.at(0).at("controllers").at(0).at("type") == "sysEx");
		CHECK(!tracks.at(0).at("controllers").at(0).contains("data"));
		REQUIRE(setup.stop().is_object());
		CHECK(sysexOf(setup.parts().at(0)) == std::vector<std::vector<uint8_t>>{sent[1]});
	}
	SECTION("retrospectively and through the catch range")
	{
		run(client, "settings.set", {{"key", "midi.recordCatchRange"}, {"value", 1000}});
		run(client, "audio.render", {{"frames", 64}});
		for (const std::vector<uint8_t>& bytes : sent)
			keys.send(bytes);
		for (const Json& track : {Json(setup.track), second.at("track").at("id")})
		{
			run(client, "midi.insertRetrospective", {{"track", track}});
			REQUIRE(waitFor(client, "recording.added").is_object()); // not the recording's below
		}
		CHECK(sysexOf(setup.parts().at(0)) == sent);
		run(client, "history.undo");
		run(client, "history.undo");
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 64}});
		REQUIRE(setup.stop().is_object());
		CHECK(sysexOf(setup.parts().at(0)) == sent);
	}
}

TEST_CASE("a retrospective recording goes into the part that an editor edits", "[integration]")
{
	// Insert MIDI Retrospective Recording in Editor (reference manual p. 355, #3373).
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	const ObjectId part =
		run(client, "midiPart.add", {{"track", setup.track}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(client, "note.add", {{"part", part}, {"notes", {note(0, g_beatTicks, 50)}}});
	const auto play = [&](bool playing)
	{
		run(client, "transport.locate", {{"position", 2 * g_beat}});
		run(client, "audio.render", {{"frames", 64}});
		const auto now = run(client, "audio.get").at("position").get<int64_t>();
		if (playing)
			run(client, "transport.play");
		setup.inject({message(now + g_beat, {0x90, 60, 100}), message(now + (2 * g_beat), {0x80, 60, 0})});
		run(client, "audio.render", {{"frames", 3 * g_beat}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 64}});
	};
	const Json insert = {{"track", setup.track}, {"part", part}};

	SECTION("from playback where it played")
	{
		play(true);
		CHECK(run(client, "midi.insertRetrospective", insert).at("parts") == Json::array({part}));
		REQUIRE(setup.parts().size() == 1);
		CHECK(notesOf(setup.parts()[0]) ==
			std::vector<std::vector<int64_t>>{{0, g_beatTicks, 50}, {3 * g_beatTicks, g_beatTicks, 60}});
	}
	SECTION("from stop mode at the project cursor, and the part grows")
	{
		play(false);
		run(client, "transport.locate", {{"position", 5 * g_beat}});
		run(client, "audio.render", {{"frames", 64}});
		run(client, "midi.insertRetrospective", insert);
		REQUIRE(setup.parts().size() == 1);
		CHECK(notesOf(setup.parts()[0]).back() == std::vector<int64_t>{5 * g_beatTicks, g_beatTicks, 60});
		CHECK(setup.parts()[0].at("length") == 6 * g_beatTicks);
		run(client, "history.undo"); // one step
		CHECK(setup.parts()[0].at("length") == 4 * g_beatTicks);
		CHECK(notesOf(setup.parts()[0]).size() == 1);
	}
	SECTION("not into a locked part, one of another track or with cycle")
	{
		play(true);
		const Json other = run(client, "track.add", {{"type", "midi"}}).at("track").at("id");
		const Json elsewhere = run(client, "midiPart.add", {{"track", other}, {"position", 0}, {"length", g_beatTicks}})
								   .at("part")
								   .at("id");
		CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}, {"part", elsewhere}}),
			ContainsSubstring("unlocked"));
		CHECK_THAT(
			reject(client, "midi.insertRetrospective", {{"track", setup.track}, {"part", part}, {"cycle", true}}),
			ContainsSubstring("leave part out"));
		run(client, "event.set", {{"events", {part}}, {"lock", true}});
		CHECK_THAT(reject(client, "midi.insertRetrospective", insert), ContainsSubstring("unlocked"));
		// The buffer keeps what wasn't inserted.
		run(client, "event.set", {{"events", {part}}, {"lock", false}});
		run(client, "midi.insertRetrospective", insert);
		CHECK(notesOf(setup.parts()[0]).size() == 2);
	}
}

TEST_CASE("Record in Editor records into the editor's active part, which grows to hold the recording", "[integration]")
{
	// Reference manual pp. 349-350, 1191 (#3373).
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	const auto add = [&](int64_t beats)
	{
		return run(client, "midiPart.add",
			{{"track", setup.track}, {"position", beats * g_beatTicks}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	};
	const ObjectId first = add(0);
	const ObjectId edited = add(4);
	run(client, "note.add", {{"part", edited}, {"notes", {note(0, g_beatTicks, 50)}}});
	run(client, "editor.open", {{"editor", "window"}, {"parts", {first, edited}}});
	run(client, "editor.set", {{"editor", "window"}, {"activePart", edited}});
	const Json view = run(client, "editor.set", {{"editor", "window"}, {"recordInEditor", true}});
	CHECK(view.at("recordInEditor") == true);
	// Records two beats from the project's start, with a note on the second one.
	const auto record = [&]
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "audio.render", {{"frames", 64}});
		const auto now = run(client, "audio.get").at("position").get<int64_t>();
		run(client, "transport.record");
		setup.inject({message(now + g_beat, {0x90, 60, 100}), message(now + g_beat + 1200, {0x80, 60, 0})});
		run(client, "audio.render", {{"frames", 2 * g_beat}});
		return setup.stop().at("parts");
	};

	SECTION("merge")
	{
		run(client, "transport.set", {{"midiRecordMode", "merge"}});
		CHECK(record() == Json::array({edited}));
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 2);
		CHECK(parts[0].at("notes").empty());           // the part at the recording's position
		CHECK(parts[1].at("position") == g_beatTicks); // from the note on
		CHECK(parts[1].at("length") == 7 * g_beatTicks);
		CHECK(notesOf(parts[1]) ==
			std::vector<std::vector<int64_t>>{{0, g_beatTicks / 20, 60}, {3 * g_beatTicks, g_beatTicks, 50}});
	}
	SECTION("new parts, the button off and a closed editor record as without it")
	{
		CHECK(record() != Json::array({edited})); // newParts, the default
		run(client, "transport.set", {{"midiRecordMode", "merge"}});
		run(client, "editor.set", {{"editor", "window"}, {"recordInEditor", false}});
		CHECK(record() == Json::array({first}));
		run(client, "editor.set", {{"editor", "window"}, {"recordInEditor", true}});
		run(client, "editor.close", {{"editor", "window"}});
		CHECK(record() == Json::array({first}));
	}
	SECTION("suspended, the editors record nothing into their parts")
	{
		// 'Edit Solo'/'Record in MIDI Editors' Follow Focus (reference manual p. 1595).
		run(client, "transport.set", {{"midiRecordMode", "merge"}});
		run(client, "editor.suspend", {{"suspended", true}});
		CHECK(run(client, "editor.get", {{"editor", "window"}}).at("recordInEditor") == true);
		CHECK(record() == Json::array({first}));
		run(client, "editor.suspend", {{"suspended", false}});
		CHECK(record() == Json::array({edited}));
	}
	SECTION("the editor window's part counts before the lower zone's")
	{
		run(client, "transport.set", {{"midiRecordMode", "merge"}});
		const ObjectId lower = add(8);
		run(client, "editor.open", {{"editor", "lower"}, {"parts", {lower}}});
		run(client, "editor.set", {{"editor", "lower"}, {"recordInEditor", true}});
		CHECK(record() == Json::array({edited}));
		run(client, "editor.set", {{"editor", "window"}, {"recordInEditor", false}});
		CHECK(record() == Json::array({lower}));
	}
}

TEST_CASE("recording.add puts a recording into the edited part, whatever the record modes", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	const ObjectId part =
		run(client, "midiPart.add", {{"track", setup.track}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(client, "note.add", {{"part", part}, {"notes", {note(0, g_beatTicks, 48)}}});
	run(client, "controller.add",
		{{"part", part}, {"controllers", {{{"type", "controller"}, {"number", 1}, {"value", 0.5}, {"position", 0}}}}});
	const auto add = [&](const std::string& mode, const Json& changes = Json::object())
	{
		Json track = {{"track", setup.track}, {"part", part},
			{"takes", {{{"position", 0}, {"length", g_beat}}, {{"position", 0}, {"length", g_beat}}}},
			{"notes",
				{{{"position", 0}, {"length", 100}, {"pitch", 60}, {"velocity", 0.5}, {"take", 0}},
					{{"position", 200}, {"length", 100}, {"pitch", 62}, {"velocity", 0.5}, {"take", 1}}}}};
		track.update(changes);
		return run(client, "recording.add",
			{{"midiMode", mode}, {"cycle", true}, {"cycleMode", "stacked"}, {"tracks", Json::array({track})}})
			.at("parts");
	};

	SECTION("replacing replaces what midi.replaceInEditors says")
	{
		const std::string replaces = GENERATE("none", "controllers", "all");
		INFO(replaces);
		run(client, "settings.set", {{"key", "midi.replaceInEditors"}, {"value", replaces}});
		CHECK(add("replace") == Json::array({part}));
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(parts[0].at("notes").size() == (replaces == "all" ? 2 : 3)); // both laps mixed
		CHECK(parts[0].at("controllers").size() == (replaces == "none" ? 1 : 0));
	}
	SECTION("a locked part is left alone")
	{
		run(client, "event.set", {{"events", {part}}, {"lock", true}});
		const Json parts = add("merge");
		CHECK(parts.size() == 2); // stacked
		CHECK(std::find(parts.begin(), parts.end(), Json(part)) == parts.end());
	}
	SECTION("a part of another track is left alone")
	{
		const auto other = run(client, "track.add", {{"type", "midi"}}).at("track").at("id").get<ObjectId>();
		CHECK(add("merge", {{"track", other}}).size() == 2);
		CHECK(setup.parts().at(0).at("notes").size() == 1);
	}
}

TEST_CASE("recorded notes keep the gap of Length Adjustment, and recorded parts end with a reset", "[integration]")
{
	// Reference manual p. 1610 (#3373).
	Setup setup;
	Client& client = setup.client;
	const auto add = [&]
	{
		run(client, "recording.add",
			{{"snapToBars", true},
				{"tracks",
					{{{"track", setup.track}, {"takes", {{{"position", 0}, {"length", 4 * g_beat}}}},
						{"notes",
							{{{"position", 0}, {"length", g_beat}, {"pitch", 60}, {"velocity", 0.5}},
								{{"position", g_beat}, {"length", g_beat}, {"pitch", 60}, {"velocity", 0.5}},
								{{"position", g_beat}, {"length", g_beat}, {"pitch", 62}, {"velocity", 0.5}},
								{{"position", 2 * g_beat}, {"length", g_beat}, {"pitch", 60}, {"velocity", 0.5},
									{"channel", 3}},
								{{"position", (5 * g_beat) / 2}, {"length", g_beat}, {"pitch", 62},
									{"velocity", 0.5}}}},
						{"controllers",
							{{{"type", "controller"}, {"number", 64}, {"value", 1.0}, {"position", g_beat}}}}}}}});
		return setup.parts().back();
	};
	const Json plain = add();
	CHECK(notesOf(plain).at(0) == std::vector<int64_t>{0, g_beatTicks, 60});
	CHECK(plain.at("controllers").size() == 1);
	run(client, "history.undo");

	run(client, "settings.set", {{"key", "midi.lengthAdjustment"}, {"value", 12}}); // of 480 per beat
	run(client, "settings.set", {{"key", "midi.insertResetEvents"}, {"value", true}});
	const Json part = add();
	CHECK(notesOf(part) ==
		std::vector<std::vector<int64_t>>{{0, g_beatTicks - (g_beatTicks / 40), 60}, {g_beatTicks, g_beatTicks, 60},
			{g_beatTicks, g_beatTicks, 62}, {2 * g_beatTicks, g_beatTicks, 60},
			{(5 * g_beatTicks) / 2, g_beatTicks, 62}});
	std::vector<int> channels;
	for (const Json& controller : part.at("controllers"))
		if (controller.at("number") == 121)
		{
			// The last sample before the part's end.
			CHECK(controller.at("position") == part.at("length").get<int64_t>() - std::llround(g_beatTicks / 24000.0));
			CHECK(controller.at("value") == 0.0);
			channels.push_back(controller.at("channel").get<int>());
		}
	CHECK(channels == std::vector<int>{0, 3});
	run(client, "history.undo"); // one step
	CHECK(setup.parts().empty());
}

TEST_CASE(
	"a recorded part's reset plays before the controllers that an older part after it starts with", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.insertResetEvents"}, {"value", true}});
	const Json next =
		run(client, "midiPart.add", {{"track", setup.track}, {"position", 4 * g_beatTicks}, {"length", g_beatTicks}});
	run(client, "controller.add",
		{{"part", next.at("part").at("id")},
			{"controllers", {{{"type", "controller"}, {"number", 64}, {"value", 1.0}, {"position", 0}}}}});
	run(client, "recording.add",
		{{"snapToBars", true},
			{"tracks",
				{{{"track", setup.track}, {"takes", {{{"position", 0}, {"length", g_beat}}}},
					{"notes", {{{"position", 0}, {"length", g_beat}, {"pitch", 60}, {"velocity", 0.5}}}}}}}});
	REQUIRE(setup.parts().size() == 2);

	run(client, "transport.locate", {{"position", (4 * g_beat) - 640}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 1280}});
	std::vector<std::pair<std::vector<int>, int64_t>> played;
	const Json capture = run(client, "midi.capture");
	for (const Json& captured : capture.at("captured"))
		if (const auto bytes = captured.at("bytes").get<std::vector<int>>();
			bytes == std::vector<int>{0xB0, 121, 0} || bytes == std::vector<int>{0xB0, 64, 127})
			played.emplace_back(bytes, captured.at("position").get<int64_t>());
	REQUIRE(played.size() == 2);
	CHECK(played[0].first.at(1) == 121);
	CHECK(played[1].first.at(1) == 64);
	CHECK(played[1].second - played[0].second == 1);
}

TEST_CASE("record enable follows the track selection without an undo step (#2887)", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const auto midi = run(client, "track.add", {{"type", "midi"}}).at("track");
	const auto audio = run(client, "track.add", {{"type", "audio"}}).at("track");
	const auto armed = [&](const Json& channel)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each.at("recordEnable").get<bool>();
		FAIL("no such channel");
		return false;
	};
	const auto select = [&](const Json& tracks)
	{ return run(client, "recording.followSelection", {{"tracks", tracks}}).at("tracks"); };
	const Json instrument = setup.channel;
	run(client, "channel.set", {{"channel", instrument}, {"recordEnable", false}});
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "follow.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	const Json history = run(client, "history.get").at("position");

	// By default MIDI and instrument tracks follow, audio tracks don't.
	CHECK(select({setup.track}) == Json::array({setup.track}));
	CHECK(armed(instrument));
	CHECK(select({midi.at("id"), audio.at("id")}) == Json::array({midi.at("id")}));
	CHECK(!armed(instrument));
	CHECK(armed(midi.at("channel")));
	CHECK(!armed(audio.at("channel")));
	CHECK(run(client, "project.revision").at("modified") == false);
	CHECK(run(client, "history.get").at("position") == history);
	run(client, "project.save");

	// The saved project doesn't have it, and an undo step made meanwhile doesn't bring it back.
	{
		Engine other;
		Client reader(other);
		run(reader, "project.load", {{"path", file}});
		const Json loaded = run(reader, "project.get");
		for (const Json& channel : loaded.at("channels"))
			CHECK(channel.at("recordEnable") == false);
	}
	run(client, "channel.set", {{"channel", midi.at("channel")}, {"mute", true}});
	select(Json::array());
	CHECK(!armed(midi.at("channel")));
	run(client, "history.undo");
	CHECK(!armed(midi.at("channel")));

	// The button's word counts: on stays on without the selection, off stays off while the track is selected.
	run(client, "channel.set", {{"channel", instrument}, {"recordEnable", true}});
	select({setup.track});
	select(Json::array());
	CHECK(armed(instrument));
	select({setup.track, midi.at("id")});
	run(client, "channel.set", {{"channel", midi.at("channel")}, {"recordEnable", false}});
	CHECK(!armed(midi.at("channel")));
	select({setup.track, midi.at("id"), audio.at("id")});
	CHECK(!armed(midi.at("channel")));
	run(client, "channel.set", {{"channel", instrument}, {"recordEnable", false}});
	CHECK(!armed(instrument));

	// Also through what passes the button on: the VCA fader that controls the channel, and quickLink.
	const auto vca = run(client, "track.add", {{"type", "vca"}}).at("track");
	const Json group = run(client, "linkGroup.add",
		{{"channels", {midi.at("channel"), audio.at("channel")}}, {"vca", vca.at("channel")}, {"record", false}});
	select(Json::array());
	select(Json::array({midi.at("id")}));
	REQUIRE(armed(midi.at("channel")));
	run(client, "channel.set", {{"channel", vca.at("channel")}, {"recordEnable", false}});
	CHECK(!armed(midi.at("channel")));
	select({midi.at("id"), setup.track});
	CHECK(!armed(midi.at("channel")));
	REQUIRE(armed(instrument));
	run(client, "channel.set",
		{{"channel", audio.at("channel")}, {"recordEnable", false}, {"quickLink", {instrument}}, {"linked", false}});
	CHECK(!armed(instrument));
	select(Json::array());
	select({setup.track});
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", audio.at("channel")}, {"recordEnable", false}, {"quickLink", {instrument, 999999}}}),
		ContainsSubstring("no channel 999999"));
	CHECK(armed(instrument));
	run(client, "linkGroup.remove", {{"group", group.at("group").at("id")}});

	// A recording keeps the tracks it started with; the selection takes effect once it has ended.
	select(Json::array());
	select({setup.track});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	CHECK(run(client, "recording.followSelection", {{"tracks", {midi.at("id")}}}).at("waiting") == true);
	const auto now = run(client, "audio.get").at("position").get<int64_t>();
	setup.inject({message(now + 100, {0x90, 60, 100}), message(now + 300, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 640}});
	CHECK(armed(instrument));
	CHECK(!armed(midi.at("channel")));
	REQUIRE(setup.stop().is_object());
	CHECK(setup.parts().size() == 1);
	CHECK(!armed(instrument));
	CHECK(armed(midi.at("channel")));

	// A locked track that follows the selection refuses the recording like one enabled with its button (#2929).
	run(client, "track.set", {{"track", midi.at("id")}, {"lock", true}});
	CHECK_THAT(reject(client, "transport.record", Json::object()), ContainsSubstring("is locked"));
	run(client, "track.set", {{"track", midi.at("id")}, {"lock", false}});

	// The settings: off, nothing follows; the audio one takes audio tracks along.
	run(client, "settings.set",
		{{"values", {{"editing.recordSelectedMidi", false}, {"editing.recordSelectedAudio", true}}}});
	CHECK(select({midi.at("id"), audio.at("id")}) == Json::array({audio.at("id")}));
	CHECK(!armed(midi.at("channel")));
	CHECK(armed(audio.at("channel")));
	run(client, "settings.set", {{"key", "editing.recordSelectedAudio"}, {"value", false}});
	CHECK(select({midi.at("id"), audio.at("id")}).empty());
	CHECK(!armed(audio.at("channel")));
}

TEST_CASE("turning MIDI thru off releases the keys and pedals it holds", "[integration]")
{
	// Record enable, monitor or the MIDI input going off while a key and the sustain pedal are held, or the MIDI input
	// changing from all MIDI inputs or a port to another port, which leaves thru on (#641).
	const std::string off = GENERATE("recordEnable", "monitor", "midiInput", "allToPort", "portToPort");
	INFO(off);
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	backend.addLoopback("Other");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Setup setup(64, std::move(midi));
	Client& client = setup.client;
	run(client, "midi.ports"); // opens the inputs
	const auto keys = backend.openOutput("Keys");
	if (off == "monitor")
		run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	if (off == "portToPort")
		run(client, "channel.set", {{"channel", setup.channel}, {"midiInput", "dummy/in/Keys"}});
	run(client, "audio.render", {{"frames", 64}}); // the new graph
	constexpr gnubase::HostTime second = 1000000000;
	for (const std::array<uint8_t, gnubase::audio::MidiMessage::g_maxBytes>& bytes :
		{std::array<uint8_t, gnubase::audio::MidiMessage::g_maxBytes>{0x90, 60, 100}, {0xB0, 64, 127}})
	{
		gnubase::audio::MidiMessage held;
		held.size = 3;
		held.bytes = bytes;
		keys->send(held, gnubase::hostTime() - second); // the next block's first frame
	}
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.capture", {{"start", true}});
	if (off == "recordEnable" || off == "monitor")
		run(client, "channel.set", {{"channel", setup.channel}, {off, false}});
	else
		run(client, "channel.set",
			{{"channel", setup.channel}, {"midiInput", off == "midiInput" ? "none" : "dummy/in/Other"}});
	run(client, "audio.render", {{"frames", 128}});
	std::vector<std::vector<int>> played;
	const Json capture = run(client, "midi.capture");
	for (const Json& captured : capture.at("captured"))
		played.push_back(captured.at("bytes").get<std::vector<int>>());
	CHECK(std::find(played.begin(), played.end(), std::vector<int>{0x80, 60, 0}) != played.end());
	CHECK(std::find(played.begin(), played.end(), std::vector<int>{0xB0, 64, 0}) != played.end());
}

// Its releases can't come any more (#2938).
TEST_CASE("unplugging a MIDI input ends the note and the pedal held on it, also in the recording", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Setup setup(64, std::move(midi));
	Client& client = setup.client;
	run(client, "midi.ports"); // opens the inputs
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	const auto keys = backend.openOutput("Keys");
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 64}});
	constexpr gnubase::HostTime second = 1000000000;
	for (const std::array<uint8_t, gnubase::audio::MidiMessage::g_maxBytes>& bytes :
		{std::array<uint8_t, gnubase::audio::MidiMessage::g_maxBytes>{0x90, 60, 100}, {0xB0, 64, 127}})
	{
		gnubase::audio::MidiMessage held;
		held.size = 3;
		held.bytes = bytes;
		keys->send(held, gnubase::hostTime() - second); // the next block's first frame
	}
	run(client, "audio.render", {{"frames", 6400}});
	run(client, "midi.capture", {{"start", true}});

	backend.removeLoopback("Keys");
	run(client, "midi.refresh");
	run(client, "audio.render", {{"frames", 128}});
	std::vector<std::vector<int>> played;
	const Json capture = run(client, "midi.capture");
	for (const Json& captured : capture.at("captured"))
		played.push_back(captured.at("bytes").get<std::vector<int>>());
	CHECK(played == std::vector<std::vector<int>>{{0x80, 60, 64}, {0xB0, 64, 0}});

	run(client, "audio.render", {{"frames", 6400}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("notes").size() == 1);
	// About 6400 frames: until the input went, not until the recording stopped.
	CHECK(parts[0].at("notes")[0].at("length").get<int64_t>() < 7000 * g_beatTicks / g_beat);
	REQUIRE(parts[0].at("controllers").size() == 2);
	CHECK(parts[0].at("controllers")[1].at("value") == 0.0);
}

TEST_CASE("a jump puts the modulation and pitch bend that MIDI thru left behind back to rest", "[integration]")
{
	const bool port = GENERATE(false, true); // the MIDI input changes, else monitoring ends
	CAPTURE(port);
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	backend.addLoopback("Other");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Setup setup(64, std::move(midi));
	Client& client = setup.client;
	run(client, "midi.ports"); // opens the inputs
	const auto keys = backend.openOutput("Keys");
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	run(client, "audio.render", {{"frames", 64}}); // the new graph
	run(client, "midi.capture", {{"start", true}});
	const auto messages = [&client]
	{
		std::vector<std::vector<int>> played;
		const Json capture = run(client, "midi.capture");
		for (const Json& captured : capture.at("captured"))
			played.push_back(captured.at("bytes").get<std::vector<int>>());
		return played;
	};
	for (const std::array<uint8_t, gnubase::audio::MidiMessage::g_maxBytes>& bytes :
		{std::array<uint8_t, gnubase::audio::MidiMessage::g_maxBytes>{0xB0, 1, 100}, {0xE0, 0, 100}})
	{
		gnubase::audio::MidiMessage held;
		held.size = 3;
		held.bytes = bytes;
		keys->send(held, gnubase::hostTime() - 1000000000); // the next block's first frame
	}
	run(client, "audio.render", {{"frames", 64}});
	CHECK(messages().size() == 2);
	run(client, "transport.locate", {{"position", 1000}});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(messages().empty()); // still held
	if (port)
		run(client, "channel.set", {{"channel", setup.channel}, {"midiInput", "dummy/in/Other"}});
	else
		run(client, "channel.set", {{"channel", setup.channel}, {"monitor", false}});
	run(client, "audio.render", {{"frames", 128}});
	messages();
	run(client, "transport.locate", {{"position", 2000}});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(messages() == std::vector<std::vector<int>>{{0xB0, 1, 0}, {0xE0, 0, 64}});
}

TEST_CASE("MIDI and instrument tracks have record enable, monitor and a MIDI input", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	const Json changed = run(client, "channel.set",
		{{"channel", midi.at("channel").at("id")}, {"recordEnable", true}, {"monitor", true}, {"midiInput", "none"}})
							 .at("channel");
	CHECK(changed.at("recordEnable") == true);
	CHECK(changed.at("monitor") == true);
	CHECK(changed.at("midiInput") == "none");
	CHECK(midi.at("channel").at("midiInput") == "all");
	const Json group = run(client, "track.add", {{"type", "group"}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", group.at("channel").at("id")}, {"recordEnable", true}}),
		ContainsSubstring("only audio, MIDI and instrument tracks"));
	const Json audio = run(client, "track.add", {{"type", "audio"}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio.at("channel").at("id")}, {"midiInput", "all"}}),
		ContainsSubstring("only MIDI and instrument tracks"));
}

TEST_CASE("MIDI and instrument tracks have latency compensation, saved, undone and refused elsewhere", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	const ObjectId midiChannel = midi.at("channel").at("id").get<ObjectId>();
	const Json instrument = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId instrumentChannel = instrument.at("channel").at("id").get<ObjectId>();
	const Json audio = run(client, "track.add", {{"type", "audio"}});
	CHECK(midi.at("channel").at("latencyCompensation") == true); // the preference is on by default
	CHECK(instrument.at("channel").at("latencyCompensation") == true);
	CHECK(audio.at("channel").at("latencyCompensation") == false);

	const auto channelOf = [&client](ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return channel;
		return Json();
	};
	CHECK(run(client, "channel.set", {{"channel", midiChannel}, {"latencyCompensation", false}})
			  .at("channel")
			  .at("latencyCompensation") == false);
	CHECK(channelOf(midiChannel).at("latencyCompensation") == false);
	run(client, "history.undo");
	CHECK(channelOf(midiChannel).at("latencyCompensation") == true);
	run(client, "history.redo");
	CHECK(channelOf(midiChannel).at("latencyCompensation") == false);
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", audio.at("channel").at("id")}, {"latencyCompensation", true}}),
		ContainsSubstring("only MIDI and instrument tracks"));
	const Json group = run(client, "track.add", {{"type", "group"}});
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", group.at("channel").at("id")}, {"latencyCompensation", true}}),
		ContainsSubstring("only MIDI and instrument tracks"));

	// Saved with the project and loaded back.
	const std::string file = (dir.path() / "latency.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(channelOf(midiChannel).at("latencyCompensation") == false);
	CHECK(channelOf(instrumentChannel).at("latencyCompensation") == true);

	// The preference is the initial value of new tracks alone; existing tracks keep theirs.
	run(client, "settings.set", {{"key", "midi.latencyCompensationDefault"}, {"value", false}});
	const Json newer = run(client, "track.add", {{"type", "midi"}});
	CHECK(newer.at("channel").at("latencyCompensation") == false);
	CHECK(channelOf(instrumentChannel).at("latencyCompensation") == true);
}

TEST_CASE("latency compensation moves recorded notes and controllers later by the output latency", "[integration]")
{
	const bool on = GENERATE(true, false);
	INFO("latency compensation " << on);
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "audio.updateLatency", {{"outputLatency", 128}});
	CHECK(run(client, "audio.get").at("device").at("recordOffset") == 128);
	if (!on)
		run(client, "channel.set", {{"channel", setup.channel}, {"latencyCompensation", false}});
	CHECK(run(client, "transport.record").at("recording") == true);
	setup.inject({message(1000, {0x90, 60, 100}), message(2000, {0xB0, 1, 64}), message(3000, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 4000}});
	REQUIRE(setup.stop().is_object());

	const int64_t shift = on ? 128 : 0;
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 5000}});
	std::vector<std::vector<int64_t>> notes;
	std::vector<int64_t> controller;
	const Json capture = run(client, "midi.capture");
	for (const Json& captured : capture.at("captured"))
	{
		const auto status = captured.at("bytes").at(0).get<int64_t>() & 0xF0;
		const auto position = captured.at("position").get<int64_t>();
		if (status == 0x90 || status == 0x80)
			notes.push_back({status, captured.at("bytes").at(1).get<int64_t>(), position});
		else if (status == 0xB0 && captured.at("bytes").at(1) == 1)
			controller.push_back(position);
	}
	CHECK(
		notes == std::vector<std::vector<int64_t>>{{0x90, 60, start + 1000 + shift}, {0x80, 60, start + 3000 + shift}});
	REQUIRE(controller.size() == 1);
	CHECK(controller[0] == start + 2000 + shift);
}

TEST_CASE("cycle recording keeps latency-compensated notes across laps", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "audio.updateLatency", {{"outputLatency", 128}});
	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}});
	run(client, "transport.record");
	setup.inject({message(g_beat, {0x90, 60, 100}), message(2 * g_beat, {0x80, 60, 0}),
		message((4 * g_beat) + (2 * g_beat), {0x90, 62, 100}), message((4 * g_beat) + (3 * g_beat), {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 8 * g_beat}});
	REQUIRE(setup.stop().is_object());
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4 * g_beat}});
	std::vector<std::vector<int64_t>> notes;
	for (const std::vector<int64_t>& played : notesPlayed(client))
		if (played[0] == 0x90)
			notes.push_back(played);
	CHECK(notes ==
		std::vector<std::vector<int64_t>>{{0x90, 60, start + g_beat + 128}, {0x90, 62, start + (2 * g_beat) + 128}});
}

TEST_CASE("dummy loopback latency compensates MIDI by output latency through playback", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"captureSeconds", 1}, {"inputLatency", 100}, {"outputLatency", 128}, {"loopback", true}});
	CHECK(run(client, "audio.get").at("device").at("recordOffset") == 228);
	CHECK(run(client, "transport.record").at("recording") == true);
	setup.inject({message(1000, {0x90, 60, 100}), message(3000, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 4000}});
	REQUIRE(setup.stop().is_object());
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 5000}});
	CHECK(notesPlayed(client) == std::vector<std::vector<int64_t>>{{0x90, 60, start + 1128}, {0x80, 60, start + 3128}});
}

TEST_CASE("retrospective recording keeps latency-compensated MIDI positions", "[integration]")
{
	const bool on = GENERATE(true, false);
	INFO("latency compensation " << on);
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "audio.updateLatency", {{"outputLatency", 128}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"latencyCompensation", on}});
	const auto now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.locate", {{"position", 8 * g_beat}});
	run(client, "transport.play");
	setup.inject({message(now + g_beat, {0x90, 60, 100}), message(now + (2 * g_beat), {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 3 * g_beat}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}});
	const int64_t shift = on ? 128 : 0;
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", (10 * g_beat) + 512}});
	CHECK(notesPlayed(client) ==
		std::vector<std::vector<int64_t>>{
			{0x90, 60, start + (9 * g_beat) + shift}, {0x80, 60, start + (10 * g_beat) + shift}});
}

TEST_CASE("the MIDI record mode is a transport setting", "[unit]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "transport.get").at("midiRecordMode") == "newParts");
	run(client, "transport.set", {{"midiRecordMode", "merge"}});
	CHECK(run(client, "transport.get").at("midiRecordMode") == "merge");
	CHECK_THAT(reject(client, "transport.set", {{"midiRecordMode", "mix"}}), ContainsSubstring("midiRecordMode"));
}

TEST_CASE("the MIDI cycle record mode is a transport setting", "[unit]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "transport.get").at("midiCycleRecordMode") == "mix");
	CHECK(run(client, "transport.set", {{"midiCycleRecordMode", "keepLast"}}).at("midiCycleRecordMode") == "keepLast");
	CHECK_THAT(
		reject(client, "transport.set", {{"midiCycleRecordMode", "merge"}}), ContainsSubstring("midiCycleRecordMode"));
	CHECK(run(client, "transport.get").at("midiCycleRecordMode") == "keepLast");
}

TEST_CASE("a four-lap stacked cycle recording makes four parts on lanes of their own, all but the last muted",
	"[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const std::string mode = GENERATE("stacked", "mixStacked");
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}, {"midiCycleRecordMode", mode}});
	run(client, "transport.record");
	std::vector<Json> messages;
	for (int lap = 0; lap < 4; ++lap)
	{
		const int64_t start = static_cast<int64_t>(lap) * 4 * g_beat;
		messages.push_back(message(start + g_beat, {0x90, 60 + lap, 100}));
		messages.push_back(message(start + (2 * g_beat), {0x80, 60 + lap, 0}));
	}
	setup.inject(messages);
	run(client, "audio.render", {{"frames", (15 * g_beat) + (g_beat / 2)}}); // stops in the fourth lap
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(added.at("parts").size() == 4);

	std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 4);
	std::sort(parts.begin(), parts.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	for (int lap = 0; lap < 4; ++lap)
	{
		const Json& part = parts[static_cast<size_t>(lap)];
		INFO("lap " << lap);
		CHECK(part.at("lane") == lap);
		CHECK(part.at("position") == 0);
		CHECK(notesOf(part) == std::vector<std::vector<int64_t>>{{g_beatTicks, g_beatTicks, 60 + lap}});
		CHECK(part.at("mute") == (mode == "stacked" && lap < 3));
	}
	CHECK(parts[3].at("length") == (3 * g_beatTicks) + (g_beatTicks / 2)); // where recording stopped
	run(client, "history.undo");                                           // one undo step
	CHECK(setup.parts().empty());
}

TEST_CASE("Keep Last keeps the last complete lap that recorded anything", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "transport.set",
		{{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}, {"midiCycleRecordMode", "keepLast"}});
	run(client, "transport.record");
	// Laps 1 and 2 record a note, lap 3 nothing, and lap 4 one before recording stops in it.
	setup.inject({message(g_beat, {0x90, 60, 100}), message(2 * g_beat, {0x80, 60, 0}),
		message((4 + 1) * g_beat, {0x90, 62, 100}), message((4 + 2) * g_beat, {0x80, 62, 0}),
		message((12 + 1) * g_beat, {0x90, 64, 100}), message((12 + 2) * g_beat, {0x80, 64, 0})});
	run(client, "audio.render", {{"frames", (14 * g_beat) + (g_beat / 2)}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(parts[0].at("position") == 0);
	CHECK(parts[0].at("length") == 4 * g_beatTicks);
	CHECK(notesOf(parts[0]) == std::vector<std::vector<int64_t>>{{g_beatTicks, g_beatTicks, 62}});
}

TEST_CASE("a locate during a linear recording keeps every take, whatever the MIDI cycle record mode", "[integration]")
{
	// The MIDI cycle record modes apply only to recording in cycle mode (reference manual p. 352), not to the take
	// that a locate starts.
	Setup setup;
	Client& client = setup.client;
	const std::string mode = GENERATE("keepLast", "stacked");
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"midiCycleRecordMode", mode}});
	run(client, "transport.record");
	setup.inject({message(g_beat, {0x90, 60, 100}), message(2 * g_beat, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 4 * g_beat}});
	run(client, "transport.locate", {{"position", 8 * g_beat}});
	setup.inject({message(5 * g_beat, {0x90, 62, 100}), message(6 * g_beat, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 3 * g_beat}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(parts[0].at("lane") == 0);
	CHECK(notesOf(parts[0]) ==
		std::vector<std::vector<int64_t>>{{g_beatTicks, g_beatTicks, 60}, {9 * g_beatTicks, g_beatTicks, 62}});
}

TEST_CASE("recording.add applies the MIDI cycle record modes to the takes", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const auto taken = [](Json item, int take)
	{
		item["take"] = take;
		return item;
	};
	const Json lap = {{"position", 0}, {"length", 4 * g_beat}};
	const auto record = [&](const std::string& cycleMode, const Json& takes, const Json& notes)
	{
		return run(client, "recording.add",
			{{"cycle", true}, {"cycleMode", cycleMode},
				{"tracks", {{{"track", setup.track}, {"takes", takes}, {"notes", notes}}}}});
	};
	using Notes = std::vector<std::vector<int64_t>>;

	SECTION("overwrite replaces what earlier laps recorded from where a lap's input starts")
	{
		record("overwrite", {lap, lap, {{"position", 0}, {"length", g_beat}}},
			{taken(note(0, g_beat / 2, 48), 0), taken(note(g_beat, g_beat / 2, 50), 0),
				taken(note(3 * g_beat, g_beat / 2, 52), 0), taken(note(2 * g_beat, g_beat / 2, 60), 1),
				taken(note(g_beat / 2, g_beat / 4, 62), 2)});
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		// Lap 2 overwrote lap 1 from beat 3 on; the third take, which stopped after a beat, from its note to there.
		CHECK(notesOf(parts[0]) ==
			Notes{{0, g_beatTicks / 2, 48}, {g_beatTicks / 2, g_beatTicks / 4, 62}, {g_beatTicks, g_beatTicks / 2, 50},
				{2 * g_beatTicks, g_beatTicks / 2, 60}});
	}
	SECTION("keep last keeps the last lap with input, also when it is the last take and complete")
	{
		record("keepLast", {lap, lap, lap},
			{taken(note(0, g_beat, 48), 0), taken(note(g_beat, g_beat, 50), 1),
				taken(note(2 * g_beat, g_beat, 52), 2)});
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(notesOf(parts[0]) == Notes{{2 * g_beatTicks, g_beatTicks, 52}});
	}
	SECTION("keep last keeps the only take with input even if it is incomplete")
	{
		record(
			"keepLast", {lap, {{"position", 0}, {"length", 2 * g_beat}}}, Json::array({taken(note(0, g_beat, 50), 1)}));
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(notesOf(parts[0]) == Notes{{0, g_beatTicks, 50}});
		CHECK(parts[0].at("length") == 2 * g_beatTicks);
	}
	SECTION("stacked takes go onto lanes after those the parts they overlap are on")
	{
		const ObjectId existing =
			run(client, "midiPart.add", {{"track", setup.track}, {"position", 0}, {"length", 4 * g_beatTicks}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		run(client, "event.set", {{"events", {existing}}, {"lane", 1}});
		const Json result =
			record("stacked", {lap, lap, lap}, {taken(note(0, g_beat, 48), 0), taken(note(0, g_beat, 50), 2)});
		REQUIRE(result.at("parts").size() == 2); // the lap without input makes no part
		std::vector<int64_t> lanes;
		for (const Json& part : setup.parts())
			lanes.push_back(part.at("lane").get<int64_t>());
		std::sort(lanes.begin(), lanes.end());
		CHECK(lanes == std::vector<int64_t>{1, 2, 3});
	}
	SECTION("snapped stacked takes go onto lanes after those of the parts in their bars")
	{
		// The takes lie in beats 2 and 3; snapped to bars, their parts take the whole bar, where a part on lane 0
		// lies after them.
		run(client, "midiPart.add",
			{{"track", setup.track}, {"position", (3 * g_beatTicks) + (g_beatTicks / 2)}, {"length", g_beatTicks / 2}});
		const Json take = {{"position", g_beat}, {"length", 2 * g_beat}};
		run(client, "recording.add",
			{{"cycle", true}, {"cycleMode", "stacked"}, {"snapToBars", true},
				{"tracks",
					{{{"track", setup.track}, {"takes", {take, take}},
						{"notes",
							{taken(note(g_beat, g_beat / 2, 48), 0), taken(note(g_beat, g_beat / 2, 50), 1)}}}}}});
		std::vector<int64_t> lanes;
		for (const Json& part : setup.parts())
			lanes.push_back(part.at("lane").get<int64_t>());
		std::sort(lanes.begin(), lanes.end());
		CHECK(lanes == std::vector<int64_t>{0, 1, 2});
	}
	SECTION("a single take isn't stacked: it goes by the MIDI record mode, on lane 0")
	{
		const std::string cycleMode = GENERATE("stacked", "mixStacked");
		const ObjectId existing =
			run(client, "midiPart.add", {{"track", setup.track}, {"position", 0}, {"length", 4 * g_beatTicks}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		run(client, "recording.add",
			{{"cycle", true}, {"cycleMode", cycleMode}, {"midiMode", "merge"},
				{"tracks",
					{{{"track", setup.track}, {"takes", Json::array({lap})},
						{"notes", Json::array({note(g_beat, g_beat, 48)})}}}}});
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(parts[0].at("id") == existing);
		CHECK(parts[0].at("lane") == 0);
		CHECK(notesOf(parts[0]) == Notes{{g_beatTicks, g_beatTicks, 48}});
	}
	SECTION("without cycle, the takes of a linear recording go by the MIDI record mode alone")
	{
		const std::string cycleMode = GENERATE("keepLast", "overwrite", "stacked");
		run(client, "recording.add",
			{{"cycleMode", cycleMode},
				{"tracks",
					{{{"track", setup.track}, {"takes", {lap, {{"position", 8 * g_beat}, {"length", 4 * g_beat}}}},
						{"notes", {taken(note(0, g_beat, 48), 0), taken(note(8 * g_beat, g_beat, 50), 1)}}}}}});
		const std::vector<Json> parts = setup.parts();
		REQUIRE(parts.size() == 1);
		CHECK(parts[0].at("lane") == 0);
		CHECK(notesOf(parts[0]) == Notes{{0, g_beatTicks, 48}, {8 * g_beatTicks, g_beatTicks, 50}});
	}
	SECTION("a take that isn't there is refused")
	{
		CHECK_THAT(reject(client, "recording.add",
					   {{"cycleMode", "stacked"},
						   {"tracks",
							   {{{"track", setup.track}, {"takes", Json::array({lap})},
								   {"notes", Json::array({taken(note(0, 1, 48), 1)})}}}}}),
			ContainsSubstring("names a take"));
		CHECK(setup.parts().empty());
	}
}

TEST_CASE(
	"the MIDI inserts above the divider play into the recording, those below it only on playback", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "channel.set",
		{{"channel", setup.channel},
			{"midiInserts",
				{{"divider", 1},
					{"slots",
						{{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Major"}}}},
							{{"effect", "transformer"}, {"parameters", {{"value", 12}}}}}}}}});
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.record");
	setup.inject({message(1000, {0x90, 60, 100}), message(3000, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 4000}});
	// Live, the chord plays transposed by the insert below the divider.
	CHECK(notesPlayed(client) ==
		std::vector<std::vector<int64_t>>{{0x90, 72, 1000}, {0x90, 76, 1000}, {0x90, 79, 1000}, {0x80, 72, 3000},
			{0x80, 76, 3000}, {0x80, 79, 3000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	const auto length = parts[0].at("notes")[0].at("length").get<int64_t>();
	const int64_t at = parts[0].at("notes")[0].at("position").get<int64_t>();
	CHECK(notesOf(parts[0]) == std::vector<std::vector<int64_t>>{{at, length, 60}, {at, length, 64}, {at, length, 67}});

	// Played back, the recorded chord goes through the inserts below the divider only.
	const auto start = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 2000}});
	CHECK(notesPlayed(client) ==
		std::vector<std::vector<int64_t>>{
			{0x90, 72, start + 1000}, {0x90, 76, start + 1000}, {0x90, 79, start + 1000}});
}

TEST_CASE("a recording through the transport merges into the part it overlaps or replaces what it had", "[integration]")
{
	const std::string mode = GENERATE("merge", "replace");
	INFO(mode);
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "transport.set", {{"midiRecordMode", mode}});
	const ObjectId part =
		run(client, "midiPart.add", {{"track", setup.track}, {"position", 0}, {"length", 4 * g_beatTicks}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(client, "note.add",
		{{"part", part}, {"notes", {note(0, g_beatTicks, 48), note(2 * g_beatTicks, g_beatTicks, 50)}}});
	run(client, "transport.locate", {{"position", 2 * g_beat}});
	run(client, "audio.render", {{"frames", 64}});
	const auto now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.record");
	setup.inject({message(now + g_beat, {0x90, 60, 100}), message(now + (2 * g_beat), {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 4 * g_beat}});
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(added.at("parts") == Json::array({part}));
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(parts[0].at("length") == 6 * g_beatTicks); // grown to hold the recording
	const std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	REQUIRE(notes.size() == (mode == "merge" ? 3 : 2));
	CHECK(notes.front() == std::vector<int64_t>{0, g_beatTicks, 48}); // before the recording: kept
	CHECK(notes.back()[0] == 3 * g_beatTicks);
	CHECK(notes.back()[2] == 60);
}

TEST_CASE("a recording of an audio and a MIDI track together is one recording.add and one undo step", "[integration]")
{
	const gnubase::test::TempDir dir;
	Setup setup;
	Client& client = setup.client;
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 440.0}, {"Level", 0.5}}}}}});
	run(client, "settings.set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
	run(client, "project.save", {{"path", (dir.path() / "take.dawproject").u8string()}});
	const Json audio = run(client, "track.add", {{"type", "audio"}});
	run(client, "channel.set", {{"channel", audio.at("channel").at("id")}, {"recordEnable", true}});
	const size_t steps = run(client, "history.get").at("steps").size();
	run(client, "transport.record");
	setup.inject({message(1000, {0x90, 60, 100}), message(2000, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 4000}});
	const Json added = setup.stop();
	REQUIRE(added.is_object());
	CHECK(added.at("parts").size() == 1);
	CHECK(added.at("events").size() == 1);
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	REQUIRE(setup.parts().size() == 1);
	run(client, "history.undo");
	CHECK(setup.parts().empty());
	CHECK(run(client, "project.get").at("audioEvents").empty());
}

TEST_CASE("a block with more MIDI input than a chunk holds records all of it", "[integration]")
{
	// A MIDI chunk holds 256 events; what doesn't fit goes on in the next one (#641).
	Setup setup;
	Client& client = setup.client;
	run(client, "transport.record");
	std::vector<Json> messages;
	messages.reserve(600);
	for (int i = 0; i < 300; ++i)
		messages.push_back(message(1000 + (i % 64), {0x90 + (i / 128), i % 128, 100}));
	for (int i = 0; i < 300; ++i)
		messages.push_back(message(2000, {0x80 + (i / 128), i % 128, 0}));
	setup.inject(std::move(messages));
	run(client, "audio.render", {{"frames", 3000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	// Every note ends where its note-off came, at frame 2000: none was lost to end with the recording.
	const std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	REQUIRE(notes.size() == 300);
	for (const std::vector<int64_t>& each : notes)
		CHECK(each[0] + each[1] == notes[0][0] + notes[0][1]);
}

TEST_CASE("the catch range records with midi.retrospectiveEvents 0, which inserts nothing", "[integration]")
{
	Setup setup(100);
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "settings.set", {{"key", "midi.retrospectiveEvents"}, {"value", 0}});
	run(client, "settings.set", {{"key", "midi.recordCatchRange"}, {"value", 50}}); // 2400 frames
	setup.inject({message(500, {0x90, 60, 100})});
	run(client, "audio.render", {{"frames", 1000}});
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}}), ContainsSubstring("nothing"));
	run(client, "transport.record"); // from frame 1000, at position 0
	setup.inject({message(3000, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 4000}});
	REQUIRE(setup.stop().is_object());
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	const std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	REQUIRE(notes.size() == 1);
	CHECK(notes[0][0] == 0);
	CHECK(notes[0][2] == 60);
}

TEST_CASE("a retrospective insert that fails keeps the buffer for the next input", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}});
	run(client, "settings.set", {{"key", "midi.recordFilter"}, {"value", {{"types", {"notes"}}}}});
	setup.inject({message(1000, {0x90, 60, 100}), message(1000 + g_beat, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 1000 + (2 * g_beat)}});
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}}), ContainsSubstring("nothing"));
	setup.inject({message(1000 + (2 * g_beat), {0x90, 62, 100}), message(1000 + (3 * g_beat), {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 2 * g_beat}});
	run(client, "settings.set", {{"key", "midi.recordFilter"}, {"value", Json::object()}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	CHECK(notesOf(parts[0]) ==
		std::vector<std::vector<int64_t>>{{0, g_beatTicks, 60}, {2 * g_beatTicks, g_beatTicks, 62}});
}

TEST_CASE("retrospective input from cycle playback ends a note held across a lap at the right locator", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}});
	run(client, "audio.render", {{"frames", 64}});
	const auto now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.play");
	// Beat 2 to 3, then a note from beat 4 held into the next lap's beat 2, and one from that lap's beat 4 held into
	// the next lap's beat 4.5, with no input in between: it ends later in its lap than it began.
	setup.inject({message(now + g_beat, {0x90, 60, 100}), message(now + (2 * g_beat), {0x80, 60, 0}),
		message(now + (3 * g_beat), {0x90, 62, 100}), message(now + (5 * g_beat), {0x80, 62, 0}),
		message(now + (7 * g_beat), {0x90, 64, 100}), message(now + (11 * g_beat) + (g_beat / 2), {0x80, 64, 0})});
	run(client, "audio.render", {{"frames", 12 * g_beat}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}});
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	const auto start = parts[0].at("position").get<int64_t>();
	std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	for (std::vector<int64_t>& each : notes)
		each[0] += start;
	CHECK(notes ==
		std::vector<std::vector<int64_t>>{
			{g_beatTicks, g_beatTicks, 60}, {3 * g_beatTicks, g_beatTicks, 62}, {3 * g_beatTicks, g_beatTicks, 64}});
}

TEST_CASE("Insert as Cycle Recording stacks what each cycle lap played as a part of its own", "[integration]")
{
	// The inspector's Retrospective Recording menu (reference manual p. 355): input from cycle playback inserted as
	// stacked parts, one per lap.
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	// Without a lap there is nothing to stack.
	setup.inject({message(1000, {0x90, 59, 100}), message(1000 + g_beat, {0x80, 59, 0})});
	run(client, "audio.render", {{"frames", 1000 + (2 * g_beat)}});
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}, {"cycle", true}}),
		ContainsSubstring("lap"));

	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}});
	const auto now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.play");
	// A note in each of three laps, the second one held into the third lap.
	setup.inject({message(now + g_beat, {0x90, 60, 100}), message(now + (2 * g_beat), {0x80, 60, 0}),
		message(now + (7 * g_beat), {0x90, 62, 100}), message(now + (9 * g_beat), {0x80, 62, 0}),
		message(now + (10 * g_beat), {0x90, 64, 100}), message(now + (11 * g_beat), {0x80, 64, 0})});
	run(client, "audio.render", {{"frames", 12 * g_beat}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	// The laps keep the locators they played between, whatever the locators are by the insert (#2096).
	run(client, "transport.set", {{"left", g_beat}, {"right", 2 * g_beat}, {"cycle", false}});
	const Json added = run(client, "midi.insertRetrospective", {{"track", setup.track}, {"cycle", true}});
	CHECK(added.at("parts").size() == 3);
	std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 3);
	std::sort(parts.begin(), parts.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	const std::vector<std::vector<int64_t>> expected = {
		{g_beatTicks, g_beatTicks, 60}, {3 * g_beatTicks, g_beatTicks, 62}, {2 * g_beatTicks, g_beatTicks, 64}};
	for (size_t lap = 0; lap < 3; ++lap)
	{
		INFO("lap " << lap);
		const Json& part = parts[lap];
		CHECK(part.at("lane") == lap);
		CHECK(part.at("mute") == (lap < 2));
		const auto start = part.at("position").get<int64_t>();
		std::vector<std::vector<int64_t>> notes = notesOf(part);
		for (std::vector<int64_t>& each : notes)
			each[0] += start;
		CHECK(notes == std::vector<std::vector<int64_t>>{expected[lap]});
	}
	// A lap that playback left ends at the right locator.
	CHECK(parts[1].at("position").get<int64_t>() + parts[1].at("length").get<int64_t>() == 4 * g_beatTicks);
	run(client, "history.undo"); // one undo step
	CHECK(setup.parts().empty());
}

TEST_CASE("a locate back while playing without cycle mode starts no cycle lap (#2067)", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	run(client, "transport.play");
	const auto play = [&]
	{
		const auto now = run(client, "audio.get").at("position").get<int64_t>();
		setup.inject({message(now + 100, {0x90, 60, 100}), message(now + 1000, {0x80, 60, 0})});
		run(client, "audio.render", {{"frames", 2000}});
	};
	play();
	run(client, "transport.locate", {{"position", 0}});
	play();
	const Json kept = run(client, "midi.getRetrospective", {{"track", setup.track}});
	CHECK(kept.at("events") == 4);
	CHECK(kept.at("cycleLaps") == 1);
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}, {"cycle", true}}),
		ContainsSubstring("lap"));
}

TEST_CASE("each start of cycle playback after a stop begins a lap of its own (#2096)", "[integration]")
{
	// Input from the last lap of one pass and from the first lap of the next, within the buffer's 30 s, used to
	// share a lap: now they are two, and Insert as Cycle Recording stacks them.
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}});
	const auto pass = [&](int pitch)
	{
		run(client, "transport.locate", {{"position", 0}});
		const auto now = run(client, "audio.get").at("position").get<int64_t>();
		run(client, "transport.play");
		setup.inject({message(now + g_beat, {0x90, pitch, 100}), message(now + (2 * g_beat), {0x80, pitch, 0})});
		run(client, "audio.render", {{"frames", 3 * g_beat}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 64}});
	};
	pass(60);
	pass(62);
	CHECK(run(client, "midi.getRetrospective", {{"track", setup.track}}).at("cycleLaps") == 2);
	run(client, "midi.insertRetrospective", {{"track", setup.track}, {"cycle", true}});
	std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 2);
	std::sort(parts.begin(), parts.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	for (size_t lap = 0; lap < 2; ++lap)
	{
		INFO("lap " << lap);
		const auto start = parts[lap].at("position").get<int64_t>();
		std::vector<std::vector<int64_t>> notes = notesOf(parts[lap]);
		for (std::vector<int64_t>& each : notes)
			each[0] += start;
		CHECK(notes ==
			std::vector<std::vector<int64_t>>{{g_beatTicks, g_beatTicks, 60 + (2 * static_cast<int64_t>(lap))}});
	}
}

TEST_CASE("starts of playback after a stop without cycle mode start no cycle lap (#2096)", "[integration]")
{
	// Insert as Cycle Recording is for input captured with cycle mode on (reference manual p. 355): two linear
	// playback passes are one lap, as a locate back is (#2067).
	Setup setup;
	Client& client = setup.client;
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	const auto pass = [&]
	{
		run(client, "transport.locate", {{"position", 0}});
		const auto now = run(client, "audio.get").at("position").get<int64_t>();
		run(client, "transport.play");
		setup.inject({message(now + 100, {0x90, 60, 100}), message(now + 1000, {0x80, 60, 0})});
		run(client, "audio.render", {{"frames", 2000}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 64}});
	};
	pass();
	pass();
	const Json kept = run(client, "midi.getRetrospective", {{"track", setup.track}});
	CHECK(kept.at("events") == 4);
	CHECK(kept.at("cycleLaps") == 1);
	CHECK_THAT(reject(client, "midi.insertRetrospective", {{"track", setup.track}, {"cycle", true}}),
		ContainsSubstring("lap"));
}

TEST_CASE("a note held when cycle playback stops ends where it stopped, with its lap (#2096)", "[integration]")
{
	// The note-off comes in stop mode, which Insert as Cycle Recording leaves out: the note and the lap end where
	// playback stopped, not at the pass's last input. Also after a pass in between that cycles without input on the
	// track, played just to listen: where that one stopped doesn't count (#2157). After more passes in between than
	// the stops kept, where the pass before stopped is no longer known: the note and the lap end at its last input.
	const int listened = GENERATE(0, 1, 16);
	INFO("passes to listen: " << listened);
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}});
	run(client, "transport.locate", {{"position", 0}});
	auto now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.play");
	setup.inject({message(now + g_beat, {0x90, 60, 100})});
	run(client, "audio.render", {{"frames", 3 * g_beat}});
	run(client, "transport.stop");
	now = run(client, "audio.get").at("position").get<int64_t>();
	setup.inject({message(now + 10, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 64}});
	for (int i = 0; i < listened; ++i) // each cycles and stops at beat 1
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 5 * g_beat}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 64}});
	}
	run(client, "transport.locate", {{"position", 0}});
	now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.play");
	setup.inject({message(now + g_beat, {0x90, 62, 100}), message(now + (2 * g_beat), {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 3 * g_beat}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}, {"cycle", true}});
	std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 2);
	std::sort(parts.begin(), parts.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	const auto start = parts[0].at("position").get<int64_t>();
	std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	for (std::vector<int64_t>& each : notes)
		each[0] += start;
	// Past 16 passes: a sample after its input, the shortest note.
	const int64_t end = listened < 16 ? 3 * g_beatTicks : g_beatTicks + ((g_beatTicks + (g_beat / 2)) / g_beat);
	CHECK(notes == std::vector<std::vector<int64_t>>{{g_beatTicks, end - g_beatTicks, 60}});
	CHECK(start + parts[0].at("length").get<int64_t>() == end);
}

TEST_CASE(
	"a note held when cycle playback stops just after a cycle jump ends at the right locator (#2096)", "[integration]")
{
	// The pass cycles after its last input and stops in the next lap before any input there: the first lap's note and
	// part end at the right locator, not where playback stopped, which lies in the next lap.
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", false}, {"monitor", true}});
	run(client, "transport.set", {{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}});
	run(client, "transport.locate", {{"position", 0}});
	auto now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.play");
	setup.inject({message(now + g_beat, {0x90, 60, 100})});
	run(client, "audio.render", {{"frames", 6 * g_beat}});
	run(client, "transport.stop");
	now = run(client, "audio.get").at("position").get<int64_t>();
	setup.inject({message(now + 10, {0x80, 60, 0})});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "transport.locate", {{"position", 0}});
	now = run(client, "audio.get").at("position").get<int64_t>();
	run(client, "transport.play");
	setup.inject({message(now + g_beat, {0x90, 62, 100}), message(now + (2 * g_beat), {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 3 * g_beat}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	run(client, "midi.insertRetrospective", {{"track", setup.track}, {"cycle", true}});
	std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 2);
	std::sort(parts.begin(), parts.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	const auto start = parts[0].at("position").get<int64_t>();
	std::vector<std::vector<int64_t>> notes = notesOf(parts[0]);
	for (std::vector<int64_t>& each : notes)
		each[0] += start;
	CHECK(notes == std::vector<std::vector<int64_t>>{{g_beatTicks, 3 * g_beatTicks, 60}});
	CHECK(start + parts[0].at("length").get<int64_t>() == 4 * g_beatTicks);
}

TEST_CASE("unlocked punch points inside the cycle keep the MIDI cycle record mode", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "transport.set",
		{{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}, {"midiCycleRecordMode", "stacked"},
			{"lockPunchToLocators", false}, {"punchInPosition", g_beat}, {"punchOutPosition", 3 * g_beat},
			{"punchIn", true}, {"punchOut", true}});
	run(client, "transport.record");
	std::vector<Json> messages;
	for (int lap = 0; lap < 3; ++lap)
	{
		// The note is held over the punch out, where it ends.
		const int64_t start = static_cast<int64_t>(lap) * 4 * g_beat;
		messages.push_back(message(start + (2 * g_beat), {0x90, 60 + lap, 100}));
		messages.push_back(message(start + (3 * g_beat) + (g_beat / 2), {0x80, 60 + lap, 0}));
	}
	setup.inject(messages);
	run(client, "audio.render", {{"frames", 11 * g_beat}});
	const Json added = setup.stop();
	REQUIRE(added.is_object());

	std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 3);
	std::sort(parts.begin(), parts.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	for (int lap = 0; lap < 3; ++lap)
	{
		const Json& part = parts[static_cast<size_t>(lap)];
		INFO("lap " << lap);
		CHECK(part.at("lane") == lap);
		CHECK(part.at("mute") == (lap < 2));
		const std::vector<std::vector<int64_t>> notes = notesOf(part);
		REQUIRE(notes.size() == 1);
		CHECK(part.at("position").get<int64_t>() + notes[0][0] == 2 * g_beatTicks);
		CHECK(notes[0][1] == g_beatTicks);
	}
	run(client, "history.undo"); // one undo step
	CHECK(setup.parts().empty());
}

TEST_CASE("a punch in again takes the catch range as the first one did", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	run(client, "settings.set", {{"key", "midi.recordCatchRange"}, {"value", 50}}); // 2400 frames
	run(client, "transport.set",
		{{"left", 0}, {"right", 4 * g_beat}, {"cycle", true}, {"midiCycleRecordMode", "stacked"},
			{"lockPunchToLocators", false}, {"punchInPosition", g_beat}, {"punchOutPosition", 3 * g_beat},
			{"punchIn", true}, {"punchOut", true}});
	run(client, "transport.record");
	// A note in the first lap, and one from 500 frames before the second punch in.
	setup.inject({message(2 * g_beat, {0x90, 60, 100}), message((2 * g_beat) + 1000, {0x80, 60, 0}),
		message((5 * g_beat) - 500, {0x90, 62, 100}), message((5 * g_beat) + 1000, {0x80, 62, 0})});
	run(client, "audio.render", {{"frames", 6 * g_beat}});
	REQUIRE(setup.stop().is_object());

	std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 2);
	std::sort(parts.begin(), parts.end(), [](const Json& a, const Json& b) { return a.at("lane") < b.at("lane"); });
	const std::vector<std::vector<int64_t>> notes = notesOf(parts[1]);
	REQUIRE(notes.size() == 1);
	CHECK(parts[1].at("position").get<int64_t>() + notes[0][0] == g_beatTicks); // at the punch in position
	CHECK(notes[0][2] == 62);
}
