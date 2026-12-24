// SPDX-License-Identifier: GPL-3.0-or-later
// Slip Event Content (#2905, reference manual pp. 273-274): event.slip moves what events play under their borders, and
// event.previewSlip tells what it would do. tests/eventediting_tests.cpp drags it.
#include "engine/engine.h"
#include "engine/time/tempomap.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::Json;

namespace
{
	constexpr int64_t g_quarter = gnubase::time::g_ticksPerQuarter;
	constexpr int64_t g_second = 48000; // a quarter is half a second at 120 BPM

	struct Fixture
	{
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

		int64_t track(const char* type, const char* timeBase)
		{
			return call("track.add", {{"type", type}, {"timeBase", timeBase}}).at("track").at("id").get<int64_t>();
		}

		// An event at second 1 that plays seconds 2 to 4 of a clip 10 seconds long.
		int64_t audioEvent(int64_t onTrack, int64_t sampleRate = g_second)
		{
			const Json media = call("media.add",
				{{"path", "take.wav"}, {"sampleRate", sampleRate}, {"channels", 1}, {"length", 10 * sampleRate}})
								   .at("media");
			const Json clip = call("clip.add", {{"media", media.at("id")}}).at("clip");
			return call("audioEvent.add",
				{{"track", onTrack}, {"clip", clip.at("id")}, {"position", g_second}, {"offset", 2 * sampleRate},
					{"length", 2 * sampleRate}})
				.at("event")
				.at("id")
				.get<int64_t>();
		}

		Json object(const char* kind, int64_t id)
		{
			const Json project = call("project.get");
			for (const Json& item : project.at(kind))
				if (item.at("id") == id)
					return item;
			FAIL("no " << kind << " " << id);
		}

		Json audio(int64_t id) { return object("audioEvents", id); }
		Json midi(int64_t id) { return object("midiParts", id); }

		void slip(int64_t id, const char* unit, int64_t by) { call("event.slip", {{"events", {id}}, {unit, by}}); }

		// Where the event starts and ends, in project samples.
		std::vector<int64_t> span(int64_t id)
		{
			const Json at = call("event.get", {{"events", {id}}}).at("events").at(0);
			return {at.at("start").get<int64_t>(), at.at("end").get<int64_t>()};
		}

		size_t steps() { return call("history.get").at("steps").size(); }

		gnubase::engine::Engine engine;
		gnubase::engine::Client client{engine};
	};

	// A part's shown or hidden notes' positions.
	std::vector<int64_t> positions(const Json& part, const char* kind)
	{
		std::vector<int64_t> found;
		for (const Json& each : part.value(kind, Json::array()))
			found.push_back(each.at("position").get<int64_t>());
		return found;
	}
}

TEST_CASE("event.slip moves the section of its clip that an audio event plays, within the clip", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio", "linear");
	const int64_t event = f.audioEvent(track);
	const Json before = f.audio(event);
	const size_t steps = f.steps();

	// Half a second later: what played there half a second earlier in the clip.
	f.slip(event, "delta", g_second / 2);
	CHECK(f.steps() == steps + 1);
	Json slipped = f.audio(event);
	CHECK(slipped.at("offset") == 3 * g_second / 2);
	slipped["offset"] = before.at("offset");
	CHECK(slipped == before); // nothing else changed
	f.call("history.undo");
	CHECK(f.audio(event) == before);

	// A quarter earlier, on a linear track as well.
	f.slip(event, "ticks", -g_quarter);
	CHECK(f.audio(event).at("offset") == 5 * g_second / 2);

	// It stops at the clip's start and end.
	f.slip(event, "delta", 100 * g_second);
	CHECK(f.audio(event).at("offset") == 0);
	f.slip(event, "delta", -100 * g_second);
	CHECK(f.audio(event).at("offset") == 8 * g_second);
	CHECK(f.span(event) == std::vector<int64_t>{g_second, 3 * g_second});

	// A clip at another sample rate moves by the same time.
	const int64_t low = f.audioEvent(f.track("audio", "musical"), 24000);
	const std::vector<int64_t> at = f.span(low);
	f.slip(low, "delta", g_second / 2);
	CHECK(f.audio(low).at("offset") == 36000);
	CHECK(f.span(low) == at);

	// A locked event stays as it is, and so does one that plays its whole clip.
	f.call("event.set", {{"events", {event}}, {"lock", true}});
	CHECK_THAT(f.fails("event.slip", {{"events", {event}}, {"delta", 100}}), ContainsSubstring("is locked"));
	const Json clip = f.audio(low).at("clip");
	const auto whole =
		f.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 240000}})
			.at("event")
			.at("id")
			.get<int64_t>();
	const Json unmoved = f.audio(whole);
	f.slip(whole, "delta", 4800);
	f.slip(whole, "delta", -4800);
	CHECK(f.audio(whole) == unmoved);
}

TEST_CASE("event.slip keeps where a warped event ends", "[unit]")
{
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	// Twice as long, 1 to 5 seconds: a second of the timeline is half a second of the clip.
	f.call("event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 2 * g_second}, {"mode", "timeStretch"}});
	REQUIRE(f.span(event) == std::vector<int64_t>{g_second, 5 * g_second});
	f.slip(event, "delta", g_second);
	CHECK(f.audio(event).at("offset") == 3 * g_second / 2);
	CHECK(f.audio(event).at("length") == 2 * g_second);
	CHECK(f.span(event) == std::vector<int64_t>{g_second, 5 * g_second});

	// The clip's third second plays in half the time, what follows slower: other sections are longer or shorter.
	f.call("clip.addWarpMarker",
		{{"clip", f.audio(event).at("clip")}, {"position", 3 * g_second}, {"target", 5 * g_second / 2}});
	const std::vector<int64_t> warped = f.span(event);
	const auto near = [](int64_t a, int64_t b) { return std::abs(a - b) <= 2; }; // a clip frame lasts that long
	for (const int64_t by : {-3 * g_second, g_second, 100 * g_second, -100 * g_second})
	{
		CAPTURE(by);
		f.slip(event, "delta", by);
		CHECK(f.span(event)[0] == warped[0]);
		CHECK(near(f.span(event)[1], warped[1]));
		const Json slipped = f.audio(event);
		CHECK(slipped.at("offset").get<int64_t>() + slipped.at("length").get<int64_t>() <= 10 * g_second);
	}
	const Json last = f.audio(event);
	CHECK(last.at("offset").get<int64_t>() + last.at("length").get<int64_t>() == 10 * g_second);
}

TEST_CASE("event.slip moves a MIDI part's notes, controllers and expression, hidden ones too", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("midi", "musical");
	const auto part = f.call("midiPart.add", {{"track", track}, {"position", 4 * g_quarter}, {"length", 4 * g_quarter}})
						  .at("part")
						  .at("id")
						  .get<int64_t>();
	Json notes = Json::array();
	for (int64_t i = 0; i < 4; ++i)
		notes.push_back({{"position", i * g_quarter}, {"length", g_quarter}, {"pitch", 60 + i}, {"velocity", 1.0}});
	notes[1]["expressions"] = Json::array({{{"type", "volume"}, {"position", 100}, {"value", 0.5}}});
	f.call("note.add", {{"part", part}, {"notes", notes}});
	f.call("controller.add",
		{{"part", part},
			{"controllers", {{{"position", g_quarter}, {"type", "controller"}, {"number", 1}, {"value", 0.5}}}}});
	const Json before = f.midi(part);

	// A quarter later: the last note moves out of the part, which doesn't cut it.
	f.slip(part, "ticks", g_quarter);
	Json slipped = f.midi(part);
	CHECK(positions(slipped, "notes") == std::vector<int64_t>{g_quarter, 2 * g_quarter, 3 * g_quarter, 4 * g_quarter});
	CHECK(positions(slipped, "controllers") == std::vector<int64_t>{2 * g_quarter});
	CHECK(slipped.at("position") == before.at("position"));
	CHECK(slipped.at("length") == before.at("length"));

	// Three quarters earlier, in samples: the first two are hidden before the part, and come back with it.
	f.slip(part, "delta", -3 * g_second / 2);
	slipped = f.midi(part);
	CHECK(positions(slipped, "notes") == std::vector<int64_t>{0, g_quarter});
	CHECK(positions(slipped, "hiddenNotes") == std::vector<int64_t>{-2 * g_quarter, -g_quarter});
	CHECK(positions(slipped, "hiddenControllers") == std::vector<int64_t>{-g_quarter});
	f.slip(part, "ticks", 2 * g_quarter);
	CHECK(f.midi(part) == before);

	// The content of a shared copy moves alone.
	const auto copy = f.call("event.copy", {{"events", {part}}, {"ticks", 8 * g_quarter}, {"shared", true}})
						  .at("events")
						  .at(0)
						  .get<int64_t>();
	f.slip(copy, "ticks", g_quarter);
	CHECK(positions(f.midi(part), "notes") == positions(before, "notes"));
	CHECK(f.midi(copy).at("shared") == 0);

	// The preview is what the command leaves, and changes nothing.
	const Json parameters = {{"events", {part}}, {"ticks", -g_quarter}};
	const Json project = f.call("project.get");
	const Json preview = f.call("event.previewSlip", parameters);
	CHECK(f.call("project.get") == project);
	f.call("event.slip", parameters);
	CHECK(preview.at("midiParts").at(0).at("notes") == f.midi(part).at("notes"));
	CHECK(preview.at("audioEvents").empty());
}

TEST_CASE("event.slip moves an audio part's events, but not before the project start", "[unit]")
{
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	const auto part = f.call("event.toPart", {{"events", {event}}}).at("events").at(0).get<int64_t>();
	f.slip(part, "delta", g_second / 2);
	CHECK(f.audio(event).at("position") == 3 * g_second / 2);
	CHECK(f.span(part) == std::vector<int64_t>{g_second, 3 * g_second});
	f.slip(part, "delta", -10 * g_second);
	CHECK(f.audio(event).at("position") == 0);
	CHECK(f.span(part) == std::vector<int64_t>{g_second, 3 * g_second});
}

TEST_CASE("a quantized audio event keeps its slipped content when quantizing is reset or applied again", "[unit]")
{
	Fixture f;
	const int64_t event = f.audioEvent(f.track("audio", "linear"));
	f.call("audioEvent.set", {{"event", event}, {"position", g_second + 1000}});
	f.call("quantize.set", {{"preset", "1/4"}});
	f.call("quantize.apply", {{"events", {event}}});
	REQUIRE(f.audio(event).at("position") == g_second);
	f.slip(event, "delta", 4800);
	f.call("quantize.apply", {{"events", {event}}});
	CHECK(f.audio(event).at("position") == g_second);
	f.call("quantize.reset", {{"events", {event}}});
	CHECK(f.audio(event).at("position") == g_second + 1000);
	CHECK(f.audio(event).at("offset") == (2 * g_second) - 4800);
}
