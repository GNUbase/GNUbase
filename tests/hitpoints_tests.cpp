// SPDX-License-Identifier: GPL-3.0-or-later
// Hitpoints and slices (#143, docs/features/hitpoints.md): transient detection on drum loops whose hits are known,
// the hitpoints of clips with their filters and edits, and what is made of them. tests/hitpoints_ui_tests.cpp drives
// the sample editor's Hitpoints section in the app.
#include "engine/analysis/onsets.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/singing.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

TEST_CASE("folder hitpoint division slices nested audio together and leaves outside tracks alone", "[integration]")
{
	engine::Engine engine;
	engine::Client client(engine, "folder division test");
	const auto call = [&](const std::string& command, const Json& parameters)
	{
		const auto result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto folder = call("track.add", {{"type", "folder"}}).at("track").at("id");
	const auto nested = call("track.add", {{"type", "folder"}, {"parent", folder}}).at("track").at("id");
	const auto inside =
		call("track.add", {{"type", "audio"}, {"parent", nested}, {"timeBase", "linear"}}).at("track").at("id");
	const auto outside = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto sibling =
		call("track.add", {{"type", "audio"}, {"parent", folder}, {"timeBase", "linear"}}).at("track").at("id");
	const auto media =
		call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media")
			.at("id");
	const auto clip = call("clip.add", {{"media", media}}).at("clip").at("id");
	call("clip.setHitpoints",
		{{"clip", clip}, {"hitpoints", Json::array({{{"position", 12000}, {"peak", -3}, {"intensity", 1}}})}});
	for (const auto& track : {inside, outside})
		call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}});
	const auto noHitpoints = call("clip.add", {{"media", media}}).at("clip").at("id");
	call("audioEvent.add", {{"track", sibling}, {"clip", noHitpoints}, {"position", 0}});
	CHECK(!client.call("track.divideAtHitpoints", {{"track", outside}}).ok());
	CHECK(!client.call("track.divideAtHitpoints", {{"track", folder}}).ok());
	call("track.set", {{"track", folder}, {"groupEditing", true}});
	const Json before = call("project.get", Json::object());
	const Json result = call("track.divideAtHitpoints", {{"track", folder}});
	CHECK(result.at("positions") == Json::array({12000}));
	CHECK(result.at("events").size() == 4);
	const Json after = call("project.get", Json::object());
	CHECK(after.at("audioEvents").size() == 5);
	for (const Json& event : after.at("audioEvents"))
		if (event.at("track") == outside)
			CHECK(event.at("length") == 48000);
		else
			CHECK((event.at("length") == 12000 || event.at("length") == 36000));
	call("history.undo", Json::object());
	CHECK(call("project.get", Json::object()).at("audioEvents") == before.at("audioEvents"));
	call("history.redo", Json::object());
	CHECK(call("project.get", Json::object()).at("audioEvents") == after.at("audioEvents"));
}

TEST_CASE("Alt+N and Alt+B locate to the hitpoints that count in a track's audio events", "[integration]")
{
	engine::Engine engine;
	engine::Client client(engine, "locate hitpoints test");
	const auto call = [&](const std::string& command, const Json& parameters)
	{
		const auto result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto other = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto media =
		call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media")
			.at("id");
	const auto clip = call("clip.add", {{"media", media}}).at("clip").at("id");
	// A disabled hitpoint doesn't count; the second event plays the clip from 24000, so only 30000 is in it.
	call("clip.setHitpoints",
		{{"clip", clip},
			{"hitpoints",
				Json::array({{{"position", 12000}, {"peak", -3}, {"intensity", 1}},
					{{"position", 20000}, {"peak", -3}, {"intensity", 1}, {"disabled", true}},
					{{"position", 30000}, {"peak", -3}, {"intensity", 1}}})}});
	const auto first = call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}}).at("event").at("id");
	const auto second = call(
		"audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 96000}, {"offset", 24000}, {"length", 24000}})
							.at("event")
							.at("id");
	call("audioEvent.add", {{"track", other}, {"clip", clip}, {"position", 50000}});
	const auto cursor = [&] { return call("transport.get", Json::object()).at("position"); };

	for (const auto& [event, position] :
		std::vector<std::pair<Json, int>>{{first, 12000}, {first, 30000}, {second, 102000}, {nullptr, 102000}})
	{
		const Json result = call("track.locateNextHitpoint", {{"track", track}});
		CHECK(result == Json{{"event", event}, {"position", position}});
		CHECK(cursor() == position);
	}
	CHECK(call("track.locatePreviousHitpoint", {{"track", track}}) == Json{{"event", first}, {"position", 30000}});
	call("transport.locate", {{"position", 12000}});
	CHECK(call("track.locatePreviousHitpoint", {{"track", track}}) == Json{{"event", nullptr}, {"position", 12000}});
	CHECK(cursor() == 12000);
	CHECK(!client.call("track.locateNextHitpoint", {{"track", 999}}).ok());
}

TEST_CASE("runEdit validates nested edits and synchronizes shared parts before the next edit", "[unit]")
{
	engine::Engine engine;
	engine::ProjectModel model;
	engine::Project project;
	engine::MidiPart first;
	first.id = 1;
	first.shared = 3;
	engine::Note note;
	note.id = 4;
	note.pitch = 60;
	first.notes.emplace(note.id, note);
	project.midiParts.emplace(first.id, first);
	first.id = 2;
	project.midiParts.emplace(first.id, first);
	const Json schema = {{"type", "object"}, {"additionalProperties", false},
		{"properties", {{"pitch", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}}}, {"required", {"pitch"}}};
	int calls = 0;
	model.addEdit(engine, {"testNested.pitch", 1, "Changes a test note.", schema, schema, false}, "Test pitch",
		[&calls](engine::Project& edited, engine::CommandContext& context)
		{
			++calls;
			edited.midiParts.at(1).notes.at(4).pitch = context.parameters().at("pitch").get<uint8_t>();
			return context.parameters();
		});
	const Json parameters = Json::object();
	engine::CommandContext context(parameters);
	CHECK_THROWS_AS(model.runEdit("testNested.missing", project, {}, context), engine::CommandError);
	CHECK_THROWS_AS(model.runEdit("testNested.pitch", project, {{"pitch", 128}}, context), engine::CommandError);
	CHECK(calls == 0);
	CHECK(model.runEdit("testNested.pitch", project, {{"pitch", 62}}, context) == Json{{"pitch", 62}});
	CHECK(project.midiParts.at(2).notes.at(4).pitch == 62);
	model.addEdit(engine, {"testNested.badResult", 1, "Returns a malformed test result.", schema, schema, false},
		"Bad result", [](engine::Project&, engine::CommandContext&) { return Json::object(); });
	CHECK_THROWS_AS(model.runEdit("testNested.badResult", project, {{"pitch", 60}}, context), engine::CommandError);
}

namespace
{
	constexpr double g_pi = 3.14159265358979323846;
	constexpr size_t g_ghost = 9; // the rock loop's ghost note among its hits

	enum class Drum : uint8_t
	{
		Kick,
		Snare,
		Hat,
		OpenHat,
	};

	// White noise in -1 to 1, the same on every platform.
	struct Noise
	{
		uint32_t state = 12345;

		double next()
		{
			state = (state * 1664525U) + 1013904223U;
			return (static_cast<double>(state >> 8U) / 8388608.0) - 1.0;
		}
	};

	// A drum loop and where its hits are, in seconds.
	struct Loop
	{
		test::Audio audio;
		std::vector<double> hits;
		Noise noise;

		Loop(int sampleRate, int channels, double seconds)
		{
			audio.sampleRate = sampleRate;
			audio.channels = channels;
			audio.samples.assign(static_cast<size_t>(std::llround(seconds * sampleRate)) * channels, 0.0F);
		}

		// A synthesized drum: a kick's falling sine, a snare's noise and tone, a hi-hat's high noise; attack seconds
		// to full level. Hi-hats are louder on the right.
		void hit(Drum drum, double at, double velocity, double attack = 0.0)
		{
			const double rate = audio.sampleRate;
			double length = 0.4;
			if (drum == Drum::Hat)
				length = 0.08;
			else if (drum == Drum::Snare)
				length = 0.3;
			const auto first = std::llround(at * rate);
			double phase = 0.0;
			double before = 0.0;
			for (int64_t i = 0; i < std::llround(length * rate); ++i)
			{
				const double t = static_cast<double>(i) / rate;
				double value = 0.0;
				if (drum == Drum::Kick)
				{
					phase += 2.0 * g_pi * (50.0 + (100.0 * std::exp(-t / 0.03))) / rate;
					value = std::sin(phase) * std::exp(-t / 0.15);
				}
				else if (drum == Drum::Snare)
				{
					value = (0.6 * noise.next() * std::exp(-t / 0.05)) +
						(0.5 * std::sin(2.0 * g_pi * 190.0 * t) * std::exp(-t / 0.04));
				}
				else
				{
					const double white = noise.next();
					value = (white - before) * 0.5 * std::exp(-t / (drum == Drum::Hat ? 0.015 : 0.12));
					before = white;
				}
				value *= velocity * (attack > 0.0 ? std::min(1.0, t / attack) : 1.0);
				const auto frame = static_cast<size_t>(first + i);
				if (frame >= audio.frames())
					break;
				for (int c = 0; c < audio.channels; ++c)
				{
					const bool hat = drum == Drum::Hat || drum == Drum::OpenHat;
					const double pan = hat && audio.channels == 2 && c == 0 ? 0.6 : 1.0;
					audio.samples[(frame * audio.channels) + c] += static_cast<float>(value * pan);
				}
			}
			if (std::find(hits.begin(), hits.end(), at) == hits.end())
				hits.push_back(at);
			std::sort(hits.begin(), hits.end());
		}
	};

	// Two bars at 120 bpm, 48 kHz mono: kicks, snares with a ghost note, eighth hi-hats and an open one.
	Loop rockLoop()
	{
		Loop loop(48000, 1, 4.0);
		const double step = 0.125; // a sixteenth
		for (int bar = 0; bar < 2; ++bar)
		{
			const double at = bar * 16 * step;
			for (const auto& [sixteenth, velocity] :
				std::vector<std::pair<int, double>>{{0, 1.0}, {6, 0.7}, {8, 0.9}, {11, 0.6}})
				loop.hit(Drum::Kick, at + (sixteenth * step), velocity);
			loop.hit(Drum::Snare, at + (4 * step), 0.8);
			loop.hit(Drum::Snare, at + (12 * step), 0.85);
			loop.hit(Drum::Snare, at + (15 * step), 0.15); // a ghost note
			for (int eighth = 0; eighth < 8; ++eighth)
				if (bar == 0 || eighth != 7)
					loop.hit(Drum::Hat, at + (eighth * 2 * step), eighth % 2 == 0 ? 0.35 : 0.25);
		}
		loop.hit(Drum::OpenHat, 30 * step, 0.3);
		return loop;
	}

	// Two bars of swung sixteenths at 96 bpm, 44.1 kHz stereo: every hit has a 1 ms attack, under a noise floor at
	// -70 dBFS.
	Loop swingLoop()
	{
		Loop loop(44100, 2, 5.2);
		const double beat = 60.0 / 96.0;
		for (int bar = 0; bar < 2; ++bar)
			for (int sixteenth = 0; sixteenth < 16; ++sixteenth)
			{
				// Every second sixteenth comes a third of a sixteenth late.
				const int quarter = (bar * 4) + (sixteenth / 4);
				const double at =
					0.1 + (quarter * beat) + ((sixteenth % 4) * beat / 4.0) + (sixteenth % 2 == 1 ? beat / 12.0 : 0.0);
				if (sixteenth == 0 || sixteenth == 3 || sixteenth == 8 || sixteenth == 10)
					loop.hit(Drum::Kick, at, 0.9, 0.001);
				if (sixteenth == 4 || sixteenth == 12)
					loop.hit(Drum::Snare, at, 0.7, 0.001);
				loop.hit(Drum::Hat, at, sixteenth % 4 == 0 ? 0.4 : 0.25, 0.001);
			}
		Noise floor{777};
		for (float& sample : loop.audio.samples)
			sample += static_cast<float>(0.0003 * floor.next());
		return loop;
	}

	std::vector<engine::analysis::Onset> detect(const test::Audio& audio)
	{
		engine::analysis::OnsetDetector detector(audio.sampleRate, audio.channels);
		const size_t block = 1000; // blocks don't line up with the hits
		for (size_t frame = 0; frame < audio.frames(); frame += block)
			detector.feed(audio.samples.data() + (frame * audio.channels), std::min(block, audio.frames() - frame));
		return detector.finish();
	}

	// Every hit is found within 5 ms, and nothing else.
	void checkAccuracy(const Loop& loop)
	{
		const std::vector<engine::analysis::Onset> onsets = detect(loop.audio);
		const double tolerance = 0.005 * loop.audio.sampleRate;
		std::string found;
		for (const engine::analysis::Onset& onset : onsets)
			found += std::to_string(static_cast<double>(onset.frame) / loop.audio.sampleRate) + " ";
		INFO("found " << found);
		size_t matched = 0;
		double error = 0.0;
		for (const double hit : loop.hits)
		{
			const double frame = hit * loop.audio.sampleRate;
			const auto near = std::find_if(onsets.begin(), onsets.end(), [&](const engine::analysis::Onset& onset)
				{ return std::abs(static_cast<double>(onset.frame) - frame) <= tolerance; });
			INFO("the hit at " << hit << " s");
			CHECK(near != onsets.end());
			if (near != onsets.end())
			{
				++matched;
				error = std::max(error, std::abs(static_cast<double>(near->frame) - frame));
			}
		}
		CHECK(matched == loop.hits.size());
		CHECK(onsets.size() == loop.hits.size());
		CHECK(error <= 0.002 * loop.audio.sampleRate); // and mostly far closer
	}

	struct Fixture
	{
		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = client.call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, const Json& parameters)
		{
			const engine::Result result = client.call(command, parameters);
			REQUIRE(!result.ok());
			return result.error;
		}

		// The rock loop on a linear audio track at bar 2 (two seconds at 120 bpm), the whole clip.
		Fixture()
		{
			const Loop loop = rockLoop();
			hits = loop.hits;
			file = (dir.path() / "loop.wav").u8string();
			test::writeWav(file, loop.audio);
			track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<int64_t>();
			const Json media = call("media.add",
				{{"path", file}, {"sampleRate", 48000}, {"channels", 1},
					{"length", static_cast<int64_t>(loop.audio.frames())}})
								   .at("media");
			clip = call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
			event = call("audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", 2 * 48000}, {"offset", 0},
					{"length", static_cast<int64_t>(loop.audio.frames())}})
						.at("event")
						.at("id")
						.get<int64_t>();
		}

		// Waits until the started job is done and returns it.
		Json waitForJob(const Json& started)
		{
			return test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		}

		Json stretch(const Json& events)
		{
			const Json started = call("event.closeGaps", {{"events", events}, {"mode", "timeStretch"}});
			REQUIRE(started.contains("job"));
			const Json finished = waitForJob(started);
			INFO(finished.dump());
			REQUIRE(finished.at("state") == "done");
			return finished.at("result");
		}

		// Detects the clip's hitpoints and returns the job's result: clip.setHitpoints' with them.
		Json detect(int64_t id = 0)
		{
			const Json finished = waitForJob(call("clip.detectHitpoints", {{"clip", id != 0 ? id : clip}}));
			INFO(finished.dump());
			REQUIRE(finished.at("state") == "done");
			CHECK(finished.at("progress") == 1.0);
			return finished.at("result");
		}

		Json clipJson()
		{
			const Json clips = call("project.get").at("clips");
			const auto found =
				std::find_if(clips.begin(), clips.end(), [this](const Json& item) { return item.at("id") == clip; });
			REQUIRE(found != clips.end());
			return *found;
		}

		std::vector<int64_t> active()
		{
			std::vector<int64_t> positions;
			const Json item = clipJson();
			for (const Json& hitpoint : item.at("hitpoints"))
				if (hitpoint.at("active").get<bool>())
					positions.push_back(hitpoint.at("position").get<int64_t>());
			return positions;
		}

		test::TempDir dir;
		std::string file;
		std::vector<double> hits;
		engine::Engine engine;
		engine::Client client{engine};
		int64_t track = 0;
		int64_t clip = 0;
		int64_t event = 0;
	};
}

TEST_CASE("transient detection finds the hits of drum loops", "[unit]")
{
	SECTION("straight eighths with a ghost note and an open hi-hat")
	{
		checkAccuracy(rockLoop());
	}
	SECTION("swung sixteenths with soft attacks over noise, in stereo")
	{
		checkAccuracy(swingLoop());
	}
	SECTION("silence and steady tones have none")
	{
		test::Audio audio;
		audio.samples.assign(48000, 0.0F);
		CHECK(detect(audio).empty());
		for (int frame = 0; frame < 48000; ++frame)
			audio.samples[frame] = static_cast<float>(0.0005 * std::sin(frame * 2.0 * g_pi * 1000.0 / 48000.0));
		CHECK(detect(audio).empty()); // below -60 dBFS
		for (int frame = 0; frame < 48000; ++frame)
			audio.samples[frame] = static_cast<float>(0.5 * std::sin(frame * 2.0 * g_pi * 60.0 / 48000.0));
		CHECK(detect(audio).size() == 1); // where it starts
	}
}

TEST_CASE("clips have hitpoints, detected, filtered and edited as undo steps and saved with the project", "[unit]")
{
	Fixture f;
	CHECK(f.clipJson().at("hitpoints").empty());
	Json result = f.detect();
	CHECK(result.at("clip") == f.clip);
	const Json detected = result.at("hitpoints");
	REQUIRE(detected.size() == f.hits.size());
	CHECK(f.call("history.get").at("steps").back().at("action") == "Detect hitpoints");
	double sharpest = 0.0;
	for (const Json& hitpoint : detected)
	{
		CHECK(hitpoint.at("active") == true); // the filters let every one through at first
		CHECK(hitpoint.at("locked") == false);
		sharpest = std::max(sharpest, hitpoint.at("intensity").get<double>());
	}
	CHECK(sharpest == 1.0);
	CHECK_THAT(f.fails("clip.detectHitpoints", {{"clip", 999}}), ContainsSubstring("no clip 999"));

	// The ghost note's peak is far below the others: the threshold leaves it out, and only it.
	const int64_t ghost = std::llround(f.hits.at(g_ghost) * 48000);
	REQUIRE(std::abs(detected.at(g_ghost).at("position").get<int64_t>() - ghost) < 240);
	const double ghostPeak = detected.at(g_ghost).at("peak").get<double>();
	result = f.call("clip.setHitpointFilter", {{"clip", f.clip}, {"threshold", ghostPeak + 1.0}});
	CHECK(f.active().size() == f.hits.size() - 1);
	CHECK(result.at("hitpoints").at(g_ghost).at("active") == false);
	CHECK(f.clipJson().at("hitpointFilter").at("threshold") == ghostPeak + 1.0);
	CHECK_THAT(
		f.fails("clip.setHitpointFilter", {{"clip", f.clip}, {"threshold", 1.0}}), ContainsSubstring("-60 to 0"));
	CHECK_THAT(f.fails("clip.setHitpointFilter", {{"clip", f.clip}, {"intensity", 2.0}}), ContainsSubstring("0 to 1"));

	// Locked hitpoints count whatever the filters; moving one locks it.
	const int64_t ghostAt = detected.at(g_ghost).at("position").get<int64_t>();
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", ghostAt}, {"locked", true}});
	CHECK(f.active().size() == f.hits.size());
	// A minimum length of a quarter note leaves the sixteenths and eighths after a counting one out.
	f.call("clip.setHitpointFilter", {{"clip", f.clip}, {"threshold", -60.0}, {"minimumLength", 24000}});
	std::vector<int64_t> active = f.active();
	for (size_t i = 1; i < active.size(); ++i)
		CHECK((active[i] - active[i - 1] >= 24000 || active[i] == ghostAt || active[i - 1] == ghostAt));
	f.call("clip.setHitpointFilter", {{"clip", f.clip}, {"minimumLength", 0}});

	// Disabled ones never count; both false reset a hitpoint.
	const int64_t first = detected.at(0).at("position").get<int64_t>();
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", first}, {"disabled", true}});
	CHECK(f.active().front() != first);
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", ghostAt}, {"locked", false}, {"disabled", false}});
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", first}, {"locked", false}, {"disabled", false}});
	CHECK(f.active().size() == f.hits.size());

	// Inserting and moving.
	result = f.call("clip.addHitpoint", {{"clip", f.clip}, {"position", 1000}});
	CHECK(result.at("hitpoints").at(1).at("position") == 1000); // by position
	CHECK(result.at("hitpoints").at(1).at("locked") == true);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Insert hitpoint");
	CHECK_THAT(f.fails("clip.addHitpoint", {{"clip", f.clip}, {"position", 1000}}), ContainsSubstring("already"));
	CHECK_THAT(
		f.fails("clip.addHitpoint", {{"clip", f.clip}, {"position", 192000}}), ContainsSubstring("within the clip"));
	result = f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", first}, {"moveTo", 2000}});
	CHECK(result.at("hitpoints").at(0).at("position") == 1000);
	CHECK(result.at("hitpoints").at(1).at("position") == 2000);
	CHECK(result.at("hitpoints").at(1).at("locked") == true);
	CHECK_THAT(f.fails("clip.setHitpoint", {{"clip", f.clip}, {"position", 5}}), ContainsSubstring("no hitpoint at 5"));
	CHECK_THAT(f.fails("clip.setHitpoint", {{"clip", f.clip}, {"position", 2000}, {"moveTo", 1000}}),
		ContainsSubstring("already"));
	f.call("history.undo");
	CHECK(f.clipJson().at("hitpoints").at(0).at("position") == first);

	// Saved in GNUbase's entry of the project file.
	const Json before = f.clipJson();
	const std::string file = (f.dir.path() / "hitpoints.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	const Json loaded = f.call("project.get").at("clips").at(0);
	CHECK(loaded.at("hitpoints") == before.at("hitpoints"));
	CHECK(loaded.at("hitpointFilter") == before.at("hitpointFilter"));

	// Remove All, and detecting them again.
	f.clip = loaded.at("id").get<int64_t>();
	CHECK(f.call("clip.removeHitpoints", {{"clip", f.clip}}).at("hitpoints").empty());
	CHECK(f.detect().at("hitpoints") == detected);
}

TEST_CASE("the beats filter keeps hitpoints near the grid's musical positions", "[unit]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const auto call = [&](const std::string& command, const Json& parameters = Json::object())
	{
		const engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto fails = [&](const std::string& command, const Json& parameters)
	{
		const engine::Result result = client.call(command, parameters);
		REQUIRE(!result.ok());
		return result.error;
	};
	const auto track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto media =
		call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 192000}})
			.at("media")
			.at("id");
	const auto clip = call("clip.add", {{"media", media}}).at("clip").at("id");
	call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 192000}});
	const auto setHitpoints = [&](const Json& hitpoints)
	{ return call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", hitpoints}}); };
	const auto active = [&]
	{
		const Json project = call("project.get");
		for (const Json& item : project.at("clips"))
			if (item.at("id") == clip)
			{
				Json positions = Json::array();
				for (const Json& hitpoint : item.at("hitpoints"))
					if (hitpoint.at("active").get<bool>())
						positions.push_back(hitpoint.at("position"));
				return positions;
			}
		return Json::array();
	};
	Json hitpoints = Json::array();
	for (const int64_t position : {int64_t{0}, int64_t{6000}, int64_t{13000}, int64_t{24000}, int64_t{48000}})
		hitpoints.push_back({{"position", position}, {"peak", -3.0}, {"intensity", 1.0}});
	Json result = setHitpoints(hitpoints);
	CHECK(result.at("hitpoints").at(0).at("active") == true);
	// Off by default.
	CHECK(call("project.get").at("clips").at(0).at("hitpointFilter").at("beats") == "off");
	CHECK(call("project.get").at("clips").at(0).at("hitpointFilter").at("beatsTolerance") == 25.0);
	CHECK(active() == Json::array({0, 6000, 13000, 24000, 48000}));

	// A half note is 48000 frames at 120 BPM; 25 % of it is 12000 frames.
	result = call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/2"}, {"beatsTolerance", 25.0}});
	CHECK(active() == Json::array({0, 6000, 48000}));
	CHECK(result.at("hitpoints").at(2).at("active") == false);
	const auto clipFilter = [&]
	{
		const Json project = call("project.get");
		for (const Json& item : project.at("clips"))
			if (item.at("id") == clip)
				return item.at("hitpointFilter");
		return Json::object();
	};
	CHECK(clipFilter().at("beats") == "1/2");
	CHECK(clipFilter().at("beatsTolerance") == 25.0);
	CHECK(call("history.get").at("steps").back().at("action") == "Filter hitpoints");
	CHECK_THAT(fails("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/2."}}), ContainsSubstring("beats"));
	CHECK_THAT(fails("clip.setHitpointFilter", {{"clip", clip}, {"beatsTolerance", 0.0}}),
		ContainsSubstring("beatsTolerance"));
	CHECK_THAT(fails("clip.setHitpointFilter", {{"clip", clip}, {"beatsTolerance", 51.0}}),
		ContainsSubstring("beatsTolerance"));
	CHECK_THAT(fails("clip.setHitpointFilter", {{"clip", clip}, {"beatsTolerance", -1.0}}),
		ContainsSubstring("beatsTolerance"));

	// At 30 % (14400 frames), 13000 is kept and 24000 still is not.
	call("clip.setHitpointFilter", {{"clip", clip}, {"beatsTolerance", 30.0}});
	CHECK(active() == Json::array({0, 6000, 13000, 48000}));
	// A locked hitpoint counts whatever the filter; a disabled one never does.
	call("clip.setHitpoint", {{"clip", clip}, {"position", 24000}, {"locked", true}});
	call("clip.setHitpoint", {{"clip", clip}, {"position", 48000}, {"disabled", true}});
	CHECK(active() == Json::array({0, 6000, 13000, 24000}));
	call("clip.setHitpoint", {{"clip", clip}, {"position", 24000}, {"locked", false}});
	call("clip.setHitpoint", {{"clip", clip}, {"position", 48000}, {"disabled", false}});
	CHECK(active() == Json::array({0, 6000, 13000, 48000}));
	// The filter changes what counts, not the hitpoints.
	const Json all = call("project.get").at("clips").at(0).at("hitpoints");
	CHECK(all.size() == 5);

	// A quarter note is 24000 frames: at 10 % (2400 frames) only its lines count, at 26 % (6240) 6000 does too.
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/4"}, {"beatsTolerance", 10.0}});
	CHECK(active() == Json::array({0, 24000, 48000}));
	call("clip.setHitpointFilter", {{"clip", clip}, {"beatsTolerance", 26.0}});
	CHECK(active() == Json::array({0, 6000, 24000, 48000}));

	// A triplet beat value: 1/8 triplet is a third of a quarter, 8000 frames.
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/8T"}, {"beatsTolerance", 10.0}});
	CHECK(active() == Json::array({0, 24000, 48000}));
	// Its grid lines at 8000, 16000 and 32000; a hitpoint at 8000 counts.
	setHitpoints(hitpoints = Json::array({{{"position", 8000}, {"peak", -3.0}, {"intensity", 1.0}},
					 {{"position", 16000}, {"peak", -3.0}, {"intensity", 1.0}}}));
	CHECK(active() == Json::array({8000, 16000}));

	// Undo and redo the filter; the hitpoints stay.
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/16"}});
	call("history.undo");
	CHECK(clipFilter().at("beats") == "1/8T");
	CHECK(active() == Json::array({8000, 16000}));
	call("history.redo");
	CHECK(clipFilter().at("beats") == "1/16");
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "off"}});
	CHECK(active() == Json::array({8000, 16000}));
	CHECK(clipFilter().at("beats") == "off");
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/16"}, {"beatsTolerance", 40.0}});
	const Json before = clipFilter();
	const std::string file = (dir.path() / "beats.dawproject").u8string();
	call("project.save", {{"path", file}, {"embedMedia", false}});
	call("project.new");
	call("project.load", {{"path", file}});
	const Json loaded = call("project.get").at("clips").at(0);
	CHECK(loaded.at("hitpointFilter") == before);
	CHECK(loaded.at("hitpointFilter").at("beats") == "1/16");
	CHECK(loaded.at("hitpointFilter").at("beatsTolerance") == 40.0);
	call("clip.removeHitpoints", {{"clip", clip}});
	CHECK(call("project.get").at("clips").at(0).at("hitpoints").empty());
}

TEST_CASE("the beats filter follows the project's tempo and signature or a clip's warp grid", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const auto call = [&](const std::string& command, const Json& parameters = Json::object())
	{
		const engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto media =
		call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 192000}})
			.at("media")
			.at("id");
	const auto clip = call("clip.add", {{"media", media}}).at("clip").at("id");
	// The clip starts half a quarter into the project at 120 BPM: clip frame 12000 is on the quarter grid.
	call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 12000}, {"offset", 0}, {"length", 192000}});
	call("clip.setHitpoints",
		{{"clip", clip},
			{"hitpoints",
				Json::array({{{"position", 0}, {"peak", -3.0}, {"intensity", 1.0}},
					{{"position", 12000}, {"peak", -3.0}, {"intensity", 1.0}},
					{{"position", 24000}, {"peak", -3.0}, {"intensity", 1.0}}})}});
	const auto active = [&]
	{
		const Json project = call("project.get");
		for (const Json& item : project.at("clips"))
			if (item.at("id") == clip)
			{
				Json positions = Json::array();
				for (const Json& hitpoint : item.at("hitpoints"))
					if (hitpoint.at("active").get<bool>())
						positions.push_back(hitpoint.at("position"));
				return positions;
			}
		return Json::array();
	};
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/4"}, {"beatsTolerance", 10.0}});
	// Project frames 12000, 24000, 36000: 24000 is the quarter line, 12000 is half a quarter off, 36000 is 12000
	// after 24000 and 12000 before 48000, half a quarter off.
	CHECK(active() == Json::array({12000}));

	// At 60 BPM a quarter is 48000 frames: the three hitpoints play at 12000, 24000 and 36000, none within 10 % of
	// 0 or 48000; at 30 % (14400 frames) the first and the last do.
	call("project.set", {{"tempo", 60.0}});
	CHECK(active().empty());
	call("clip.setHitpointFilter", {{"clip", clip}, {"beatsTolerance", 30.0}});
	CHECK(active() == Json::array({0, 24000}));

	// A whole note starts again at every bar: in 4/4 at 120 BPM clip frame 96000 is a whole-note line, at 96000
	// frames after the clip's start (the clip starts at 12000), while in 3/4 bars are 72000 frames long.
	call("project.set", {{"tempo", 120.0}});
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/1"}, {"beatsTolerance", 10.0}});
	call("clip.setHitpoints",
		{{"clip", clip},
			{"hitpoints",
				Json::array({{{"position", 84000}, {"peak", -3.0}, {"intensity", 1.0}},
					{{"position", 132000}, {"peak", -3.0}, {"intensity", 1.0}}})}});
	// Project frames 96000 (whole note from 0) and 144000 (4 quarters after 48000, the second bar's midpoint in
	// 4/4? 144000 is 2 quarters before 192000, so it is not a 1/1 line in 4/4 unless it is a bar start: it isn't).
	CHECK(active() == Json::array({84000}));
	call("signature.add", {{"bar", 0}, {"numerator", 3}, {"denominator", 4}});
	// 3/4 bars every 72000 project frames: 0 and 72000 and 144000. Clip frames 84000 and 132000 play at 96000 and
	// 144000: 144000 is a bar start and 96000 is a quarter past 72000 (25 %, over 10 %).
	CHECK(active() == Json::array({132000}));

	// A musical clip's grid follows its definition and warp markers: at 120 BPM clip frame 8000 maps to beat 1
	// through the marker at 8000 playing at 24000, where it is on the quarter grid.
	call("clip.setWarp", {{"clip", clip}, {"tempo", 120.0}, {"musical", true}});
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/4"}, {"beatsTolerance", 10.0}});
	call("clip.setHitpoints",
		{{"clip", clip},
			{"hitpoints",
				Json::array({{{"position", 8000}, {"peak", -3.0}, {"intensity", 1.0}},
					{{"position", 4000}, {"peak", -3.0}, {"intensity", 1.0}}})}});
	CHECK(active().empty());
	call("clip.addWarpMarker", {{"clip", clip}, {"position", 8000}, {"target", 24000}});
	CHECK(active() == Json::array({8000}));
}

TEST_CASE("the beats filter counts a clip's stretch, also when no event plays the clip", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const auto call = [&](const std::string& command, const Json& parameters = Json::object())
	{
		const engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const Json track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media =
		call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 192000}})
			.at("media")
			.at("id");
	const Json clip = call("clip.add", {{"media", media}}).at("clip").at("id");
	const Json event =
		call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 192000}})
			.at("event")
			.at("id");
	Json hitpoints = Json::array();
	for (const int64_t position : {0, 6000, 12000, 24000, 36000})
		hitpoints.push_back({{"position", position}, {"peak", -3.0}, {"intensity", 1.0}});
	call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", hitpoints}});
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/4"}, {"beatsTolerance", 10.0}});
	const auto active = [&]
	{
		Json positions = Json::array();
		const Json project = call("project.get");
		for (const Json& hitpoint : project.at("clips").at(0).at("hitpoints"))
			if (hitpoint.at("active").get<bool>())
				positions.push_back(hitpoint.at("position"));
		return positions;
	};
	CHECK(active() == Json::array({0, 24000}));
	// Twice as long, 12000 frames play for a quarter.
	call("event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 192000}, {"mode", "timeStretch"}});
	CHECK(active() == Json::array({0, 12000, 24000, 36000}));
	call("event.remove", {{"events", {event}}});
	CHECK(active() == Json::array({0, 12000, 24000, 36000}));
}

TEST_CASE("each beat value keeps the hitpoints up to its tolerance from a grid line and none past it", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const auto call = [&](const std::string& command, const Json& parameters = Json::object())
	{
		const engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto media =
		call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 192000}})
			.at("media")
			.at("id");
	const auto clip = call("clip.add", {{"media", media}}).at("clip").at("id");
	call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 192000}});
	const auto active = [&]
	{
		const Json project = call("project.get");
		for (const Json& item : project.at("clips"))
			if (item.at("id") == clip)
			{
				Json positions = Json::array();
				for (const Json& hitpoint : item.at("hitpoints"))
					if (hitpoint.at("active").get<bool>())
						positions.push_back(hitpoint.at("position"));
				return positions;
			}
		return Json::array();
	};
	const auto setHitpoints = [&](const std::vector<int64_t>& positions)
	{
		Json hitpoints = Json::array();
		for (const int64_t position : positions)
			hitpoints.push_back({{"position", position}, {"peak", -3.0}, {"intensity", 1.0}});
		call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", hitpoints}});
	};

	// At 120 BPM and 48 kHz a quarter is 24000 frames. Around the first grid line after the clip's start, at one beat
	// value's length, the default 25 % keeps a hitpoint exactly that far before or after the line, and none a frame
	// farther. The whole note's line at 96000 is the second bar's start.
	const std::vector<std::pair<std::string, int64_t>> values = {{"1/1", 96000}, {"1/2", 48000}, {"1/4", 24000},
		{"1/8", 12000}, {"1/16", 6000}, {"1/32", 3000}, {"1/4T", 16000}, {"1/8T", 8000}, {"1/16T", 4000}};
	for (const auto& [beats, step] : values)
	{
		INFO(beats);
		const int64_t tolerance = step / 4;
		setHitpoints({step - tolerance - 1, step - tolerance, step + tolerance, step + tolerance + 1});
		call("clip.setHitpointFilter", {{"clip", clip}, {"beats", beats}, {"beatsTolerance", 25.0}});
		CHECK(active() == Json::array({step - tolerance, step + tolerance}));
	}

	// The narrowest tolerance, 1 %, of a 1/32 note is 30 frames.
	setHitpoints({2969, 2970, 3000, 3030, 3031});
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/32"}, {"beatsTolerance", 1.0}});
	CHECK(active() == Json::array({2970, 3000, 3030}));
	// The widest, 50 %, is half the beat value: every position is that close to a line, the midpoints too.
	setHitpoints({1, 11999, 47999, 48000, 48001, 95999, 144000});
	call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/1"}, {"beatsTolerance", 50.0}});
	CHECK(active() == Json::array({1, 11999, 47999, 48000, 48001, 95999, 144000}));
	// Just under half of it leaves out the midpoint of each bar.
	call("clip.setHitpointFilter", {{"clip", clip}, {"beatsTolerance", 49.0}});
	CHECK(active() == Json::array({1, 11999, 95999}));
}

TEST_CASE("the beats filter of a clip that no event plays follows the project grid from its start", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const auto call = [&](const std::string& command, const Json& parameters = Json::object())
	{
		const engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	// At the clip's own sample rate: at 120 BPM a quarter is 22050 frames at 44.1 kHz.
	const auto media =
		call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 44100}, {"channels", 1}, {"length", 88200}})
			.at("media")
			.at("id");
	const auto clip = call("clip.add", {{"media", media}}).at("clip").at("id");
	Json hitpoints = Json::array();
	for (const int64_t position : {int64_t{11025}, int64_t{22050}, int64_t{24000}, int64_t{44100}})
		hitpoints.push_back({{"position", position}, {"peak", -3.0}, {"intensity", 1.0}});
	call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", hitpoints}});
	// 5 % of a quarter is 1102.5 frames: 24000, a quarter at 48 kHz, is 1950 frames off its line.
	const Json result = call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/4"}, {"beatsTolerance", 5.0}});
	Json positions = Json::array();
	for (const Json& hitpoint : result.at("hitpoints"))
		if (hitpoint.at("active").get<bool>())
			positions.push_back(hitpoint.at("position"));
	CHECK(positions == Json::array({22050, 44100}));
}

TEST_CASE("a beats filter announces clip.changed when tempo, signature or event moves change its grid", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const auto call = [&](const std::string& command, const Json& parameters = Json::object())
	{
		const engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	struct Follower
	{
		explicit Follower(engine::Client& source) : client(source) {}

		engine::Client& client;
		std::map<int64_t, Json> clips;
		std::vector<Json> clipChanges;

		void drain()
		{
			while (const auto message = client.poll())
			{
				const auto* event = message ? std::get_if<engine::Event>(&*message) : nullptr;
				if (event == nullptr)
					continue;
				if (event->name == "clip.added" || event->name == "clip.changed")
				{
					const Json& clip = event->data.at("clip");
					clips[clip.at("id").get<int64_t>()] = clip;
					if (event->name == "clip.changed")
						clipChanges.push_back(clip);
				}
			}
		}
	};
	const auto activePositions = [](const Json& clip)
	{
		Json positions = Json::array();
		for (const Json& hitpoint : clip.at("hitpoints"))
			if (hitpoint.at("active").get<bool>())
				positions.push_back(hitpoint.at("position"));
		return positions;
	};
	const auto projectClip = [&](int64_t id)
	{
		const Json project = call("project.get");
		for (const Json& clip : project.at("clips"))
		{
			if (clip.at("id") != id)
				continue;
			Json found = clip;
			// Derived by project.get; clip.changed doesn't carry it.
			found.erase("definitionTempo");
			return found;
		}
		return Json::object();
	};
	const auto makeClip = [&](int64_t eventPosition)
	{
		const int64_t track =
			call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<int64_t>();
		const int64_t media = call(
			"media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 192000}})
								  .at("media")
								  .at("id")
								  .get<int64_t>();
		const int64_t clip = call("clip.add", {{"media", media}}).at("clip").at("id").get<int64_t>();
		const int64_t event = call("audioEvent.add",
			{{"track", track}, {"clip", clip}, {"position", eventPosition}, {"offset", 0}, {"length", 192000}})
								  .at("event")
								  .at("id")
								  .get<int64_t>();
		return std::make_pair(clip, event);
	};
	SECTION("a tempo change")
	{
		const auto clip = makeClip(12000).first;
		call("clip.setHitpoints",
			{{"clip", clip},
				{"hitpoints",
					Json::array({{{"position", 0}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 12000}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 24000}, {"peak", -3.0}, {"intensity", 1.0}}})}});
		call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/4"}, {"beatsTolerance", 10.0}});
		Follower follower(client);
		follower.drain();
		follower.clipChanges.clear();
		REQUIRE(follower.clips.at(clip) == projectClip(clip));
		CHECK(activePositions(follower.clips.at(clip)) == Json::array({12000}));

		call("project.set", {{"tempo", 60.0}});
		follower.drain();
		REQUIRE(follower.clipChanges.size() == 1);
		CHECK(follower.clipChanges.back().at("id") == clip);
		CHECK(activePositions(follower.clipChanges.back()).empty());
		CHECK(follower.clips.at(clip) == projectClip(clip));
	}
	SECTION("a signature change")
	{
		const auto clip = makeClip(12000).first;
		call("clip.setHitpoints",
			{{"clip", clip},
				{"hitpoints",
					Json::array({{{"position", 84000}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 132000}, {"peak", -3.0}, {"intensity", 1.0}}})}});
		call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/1"}, {"beatsTolerance", 10.0}});
		Follower follower(client);
		follower.drain();
		follower.clipChanges.clear();
		REQUIRE(follower.clips.at(clip) == projectClip(clip));
		CHECK(activePositions(follower.clips.at(clip)) == Json::array({84000}));

		call("signature.add", {{"bar", 0}, {"numerator", 3}, {"denominator", 4}});
		follower.drain();
		REQUIRE(follower.clipChanges.size() == 1);
		CHECK(activePositions(follower.clipChanges.back()) == Json::array({132000}));
		CHECK(follower.clips.at(clip) == projectClip(clip));

		call("history.undo");
		follower.drain();
		REQUIRE(!follower.clipChanges.empty());
		CHECK(activePositions(follower.clips.at(clip)) == Json::array({84000}));
		CHECK(follower.clips.at(clip) == projectClip(clip));
	}
	SECTION("moving the clip's earliest playing event")
	{
		const auto [clip, event] = makeClip(12000);
		call("clip.setHitpoints",
			{{"clip", clip},
				{"hitpoints",
					Json::array({{{"position", 0}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 12000}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 24000}, {"peak", -3.0}, {"intensity", 1.0}}})}});
		call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/4"}, {"beatsTolerance", 10.0}});
		Follower follower(client);
		follower.drain();
		follower.clipChanges.clear();
		REQUIRE(follower.clips.at(clip) == projectClip(clip));
		CHECK(activePositions(follower.clips.at(clip)) == Json::array({12000}));

		call("event.move", {{"events", Json::array({event})}, {"delta", -12000}});
		follower.drain();
		REQUIRE(follower.clipChanges.size() == 1);
		CHECK(activePositions(follower.clipChanges.back()) == Json::array({0, 24000}));
		CHECK(follower.clips.at(clip) == projectClip(clip));

		call("history.undo");
		follower.drain();
		REQUIRE(!follower.clipChanges.empty());
		CHECK(activePositions(follower.clips.at(clip)) == Json::array({12000}));
		CHECK(follower.clips.at(clip) == projectClip(clip));
	}
	SECTION("edits of the filtered clip itself announce it once")
	{
		const auto clip = makeClip(12000).first;
		call("clip.setHitpoints",
			{{"clip", clip},
				{"hitpoints",
					Json::array({{{"position", 0}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 12000}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 24000}, {"peak", -3.0}, {"intensity", 1.0}}})}});
		call("clip.setHitpointFilter", {{"clip", clip}, {"beats", "1/4"}, {"beatsTolerance", 10.0}});
		Follower follower(client);
		follower.drain();
		follower.clipChanges.clear();
		REQUIRE(follower.clips.at(clip) == projectClip(clip));
		CHECK(activePositions(follower.clips.at(clip)) == Json::array({12000}));

		call("clip.setHitpoints",
			{{"clip", clip},
				{"hitpoints",
					Json::array({{{"position", 0}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 12000}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 24000}, {"peak", -3.0}, {"intensity", 1.0}},
						{{"position", 36000}, {"peak", -3.0}, {"intensity", 1.0}}})}});
		follower.drain();
		REQUIRE(follower.clipChanges.size() == 1);
		CHECK(follower.clipChanges.back().at("id") == clip);
		CHECK(activePositions(follower.clipChanges.back()) == Json::array({12000, 36000}));
		CHECK(follower.clips.at(clip) == projectClip(clip));

		follower.clipChanges.clear();
		call("history.undo");
		follower.drain();
		REQUIRE(follower.clipChanges.size() == 1);
		CHECK(follower.clipChanges.back().at("id") == clip);
		CHECK(activePositions(follower.clipChanges.back()) == Json::array({12000}));
		CHECK(follower.clips.at(clip) == projectClip(clip));

		follower.clipChanges.clear();
		call("clip.setHitpointFilter", {{"clip", clip}, {"beatsTolerance", 50.0}});
		follower.drain();
		REQUIRE(follower.clipChanges.size() == 1);
		CHECK(follower.clipChanges.back().at("id") == clip);
		CHECK(activePositions(follower.clipChanges.back()) == Json::array({0, 12000, 24000}));
		CHECK(follower.clips.at(clip) == projectClip(clip));

		follower.clipChanges.clear();
		call("history.undo");
		follower.drain();
		REQUIRE(follower.clipChanges.size() == 1);
		CHECK(follower.clipChanges.back().at("id") == clip);
		CHECK(activePositions(follower.clipChanges.back()) == Json::array({12000}));
		CHECK(follower.clips.at(clip) == projectClip(clip));
	}
}

TEST_CASE("slices, events, regions, markers, warp markers, a groove and MIDI notes are made of hitpoints", "[unit]")
{
	Fixture f;
	CHECK_THAT(f.fails("event.fromHitpoints", {{"event", f.event}, {"create", "events"}}),
		ContainsSubstring("detect them first"));
	const Json detected = f.detect().at("hitpoints");
	const size_t count = detected.size();
	std::vector<int64_t> frames;
	for (const Json& hitpoint : detected)
		frames.push_back(hitpoint.at("position").get<int64_t>());
	const int64_t start = int64_t{2} * 48000;
	const auto events = [&f]() { return f.call("project.get").at("audioEvents"); };

	SECTION("events: the event cut at its hitpoints")
	{
		const Json made = f.call("event.fromHitpoints", {{"event", f.event}, {"create", "events"}}).at("events");
		CHECK(made.size() == count); // the first hitpoint is at the event's start
		CHECK(made.at(0) == f.event);
		const Json all = events();
		REQUIRE(all.size() == count);
		for (const Json& event : all)
		{
			const auto offset = event.at("offset").get<int64_t>();
			CHECK(std::find(frames.begin(), frames.end(), offset) != frames.end());
			CHECK(event.at("position") == start + offset);
		}
		CHECK(f.call("history.get").at("steps").back().at("action") == "Create from hitpoints");
		f.call("history.undo");
		CHECK(events().size() == 1);
	}
	SECTION("slices: every event of the clip in a part of its slices")
	{
		const Json copy = f.call("event.copy", {{"events", {f.event}}, {"delta", 10 * 48000}}).at("events");
		const Json parts = f.call("event.fromHitpoints", {{"event", f.event}, {"create", "slices"}}).at("events");
		REQUIRE(parts.size() == 2);
		const Json project = f.call("project.get");
		CHECK(project.at("audioParts").size() == 2);
		CHECK(project.at("audioEvents").size() == 2 * count);
		for (const Json& event : project.at("audioEvents"))
			CHECK(event.at("part") != 0);
		f.call("history.undo");
		CHECK(f.call("project.get").at("audioParts").empty());
	}
	SECTION("regions: from the event's start to the first, from each to the next and the last to the end")
	{
		f.call("event.resize", {{"events", {f.event}}, {"edge", "start"}, {"delta", 100}});
		const Json made = f.call("event.fromHitpoints", {{"event", f.event}, {"create", "regions"}}).at("regions");
		CHECK(made.size() == count); // the first hitpoint is now before the event
		const Json regions = f.clipJson().at("regions");
		REQUIRE(regions.size() == count);
		CHECK(regions.at(0).at("start") == 100);
		CHECK(regions.at(0).at("end") == frames.at(1));
		CHECK(regions.back().at("end") == 192000);
	}
	SECTION("markers: one at each, on a marker track added for them")
	{
		const Json made = f.call("event.fromHitpoints", {{"event", f.event}, {"create", "markers"}}).at("markers");
		CHECK(made.size() == count);
		const Json markers = f.call("marker.list").at("markers");
		REQUIRE(markers.size() == count);
		for (size_t i = 0; i < count; ++i)
			CHECK(std::abs(markers.at(i).at("positionSamples").get<int64_t>() - (start + frames.at(i))) <= 1);
	}
	SECTION("warp markers: one at each, where it changes nothing yet (#753)")
	{
		Json expected = Json::array();
		for (const int64_t frame : frames)
			if (frame > 0) // none at the clip's start
				expected.push_back(frame);
		const Json made =
			f.call("event.fromHitpoints", {{"event", f.event}, {"create", "warpMarkers"}}).at("warpMarkers");
		CHECK(made == expected);
		const Json markers = f.clipJson().at("warp").at("markers");
		REQUIRE(markers.size() == expected.size());
		for (size_t i = 0; i < markers.size(); ++i)
		{
			CHECK(markers.at(i).at("position") == expected.at(i));
			CHECK(markers.at(i).at("target") == expected.at(i)); // so the audio plays where it did
		}
		CHECK_THAT(f.fails("event.fromHitpoints", {{"event", f.event}, {"create", "warpMarkers"}}),
			ContainsSubstring("has a warp marker at each"));
		f.call("history.undo");
		CHECK(f.clipJson().at("warp").at("markers").empty());
	}
	SECTION("groove: the project's quantize settings")
	{
		const Json settings =
			f.call("event.fromHitpoints", {{"event", f.event}, {"create", "groove"}}).at("quantize").at("settings");
		const Json& groove = settings.at("groove");
		const int64_t bar = int64_t{4} * 1720320;
		CHECK(groove.at("length") == 2 * bar); // the event's two bars
		CHECK(settings.at("origin") == bar);   // starting at bar 2
		REQUIRE(groove.at("points").size() == count);
		for (size_t i = 0; i < count; ++i)
		{
			// Within 5 ms (a 25th of a quarter at 120 bpm) of the hit.
			const double expected = f.hits.at(i) * 2.0 * 1720320;
			CHECK(std::abs(groove.at("points").at(i).at("position").get<double>() - expected) < 1720320 / 25.0);
		}
		CHECK(f.call("quantize.get").at("settings") == settings);
	}
	SECTION("MIDI notes: a part with a note at each, on a new MIDI track")
	{
		const Json made = f.call(
			"event.fromHitpoints", {{"event", f.event}, {"create", "midiNotes"}, {"pitch", 38}, {"length", 1000}});
		const Json project = f.call("project.get");
		Json part;
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == made.at("part"))
				part = each;
		REQUIRE(!part.is_null());
		CHECK(part.at("track") == made.at("track"));
		REQUIRE(part.at("notes").size() == count);
		double loudest = 0.0;
		for (const Json& note : part.at("notes"))
		{
			CHECK(note.at("pitch") == 38);
			CHECK(note.at("length") == 1000);
			loudest = std::max(loudest, note.at("velocity").get<double>());
		}
		CHECK(loudest == 1.0);
		CHECK(part.at("notes").at(g_ghost).at("velocity").get<double>() < 0.3); // the ghost note

		// To a track (First Selected Track, p. 647), the parts of earlier conversions on it go, others stay (#753).
		const Json own = f.call("midiPart.add", {{"track", made.at("track")}, {"position", 0}, {"length", 1920}})
							 .at("part")
							 .at("id");
		const Json fixed = f.call("event.fromHitpoints",
			{{"event", f.event}, {"create", "midiNotes"}, {"velocityMode", "fixed"}, {"velocity", 0.5},
				{"track", made.at("track")}});
		CHECK(fixed.at("track") == made.at("track"));
		Json ids = Json::array();
		const Json converted = f.call("project.get").at("midiParts");
		for (const Json& each : converted)
			ids.push_back(each.at("id"));
		CHECK(ids == Json::array({own, fixed.at("part")}));
		f.call("history.undo");
		CHECK(f.call("project.get").at("midiParts").size() == 2); // the first conversion's and the own one
		f.call("history.redo");
		const Json toTrack = {{"event", f.event}, {"create", "midiNotes"}, {"track", made.at("track")}};
		const auto fromHitpoints = [&f]
		{
			size_t count = 0;
			const Json project = f.call("project.get");
			for (const Json& each : project.at("midiParts"))
				count += each.value("fromHitpoints", false) ? 1 : 0;
			return count;
		};

		// A locked part of an earlier conversion stays.
		f.call("event.set", {{"events", Json::array({fixed.at("part")})}, {"lock", true}});
		f.call("event.fromHitpoints", toTrack);
		CHECK(f.call("project.get").at("midiParts").size() == 3);
		CHECK(fromHitpoints() == 2);
		f.call("history.undo");
		f.call("history.undo");

		// The pieces of a split converted part are from the conversion still, so the next one replaces them.
		f.call("event.split", {{"events", Json::array({fixed.at("part")})}, {"positions", Json::array({3 * 48000})}});
		CHECK(f.call("project.get").at("midiParts").size() == 3);
		CHECK(fromHitpoints() == 2);
		f.call("event.fromHitpoints", toTrack);
		CHECK(f.call("project.get").at("midiParts").size() == 2);
		CHECK(fromHitpoints() == 1);
		f.call("history.undo");
		f.call("history.undo");
		CHECK(f.call("project.get").at("midiParts").size() == 2);

		CHECK_THAT(f.fails("event.fromHitpoints", {{"event", f.event}, {"create", "midiNotes"}, {"track", f.track}}),
			ContainsSubstring("isn't a MIDI or instrument track"));

		// Which part a conversion made is saved with the project.
		const std::string file = (f.dir.path() / "converted.dawproject").u8string();
		f.call("project.save", {{"path", file}, {"embedMedia", false}});
		f.call("project.new");
		f.call("project.load", {{"path", file}});
		const Json loaded = f.call("project.get").at("midiParts");
		REQUIRE(loaded.size() == 2);
		CHECK(!loaded.at(0).contains("fromHitpoints"));
		CHECK(loaded.at(1).at("fromHitpoints") == true);
	}
	SECTION("MIDI notes to the Project Clipboard: the part goes to the range clipboard, the project stays (#753)")
	{
		const Json before = f.call("project.get");
		const Json history = f.call("history.get");
		CHECK_THAT(f.fails("event.fromHitpoints",
					   {{"event", f.event}, {"create", "midiNotes"}, {"clipboard", true}, {"track", f.track}}),
			ContainsSubstring("track or clipboard"));
		f.call(
			"event.fromHitpoints", {{"event", f.event}, {"create", "midiNotes"}, {"clipboard", true}, {"pitch", 38}});
		CHECK(f.call("project.get") == before);
		CHECK(f.call("history.get") == history);

		// Its track isn't in the project: it pastes onto a MIDI or instrument track only.
		const std::string noTrack = "the clipboard's part is on no track: paste onto a MIDI or instrument track";
		CHECK_THAT(f.fails("range.paste", Json::object()), ContainsSubstring(noTrack));
		CHECK_THAT(f.fails("range.paste", {{"origin", true}}), ContainsSubstring(noTrack));
		// Paste with the audio track selected: the part can't go there, and it has no track of its own.
		CHECK_THAT(f.fails("range.paste", {{"selectedTrack", f.track}}), ContainsSubstring(noTrack));
		CHECK_THAT(f.fails("range.paste", {{"track", f.track}}), ContainsSubstring("MIDI"));
		const Json track = f.call("track.add", {{"type", "midi"}}).at("track").at("id");
		f.call("range.paste", {{"track", track}, {"origin", true}});
		const Json parts = f.call("project.get").at("midiParts");
		REQUIRE(parts.size() == 1);
		const Json& part = parts.at(0);
		CHECK(part.at("track") == track);
		CHECK(part.at("fromHitpoints") == true);
		REQUIRE(part.at("notes").size() == count);
		// The part a New MIDI Track conversion makes, where the event plays.
		const Json made = f.call("event.fromHitpoints", {{"event", f.event}, {"create", "midiNotes"}, {"pitch", 38}});
		Json onTrack;
		const Json project = f.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == made.at("part"))
				onTrack = each;
		REQUIRE(!onTrack.is_null());
		CHECK(part.at("position") == onTrack.at("position"));
		CHECK(part.at("length") == onTrack.at("length"));
		CHECK(part.at("name") == onTrack.at("name"));
		REQUIRE(onTrack.at("notes").size() == count);
		for (size_t i = 0; i < count; ++i)
			for (const char* key : {"position", "length", "pitch", "velocity"})
				CHECK(part.at("notes").at(i).at(key) == onTrack.at("notes").at(i).at(key));
	}
}

TEST_CASE("Delete Overlaps trims selected slices in their part with one undo step", "[integration]")
{
	Fixture f;
	const auto second =
		f.call("audioEvent.add",
			 {{"track", f.track}, {"clip", f.clip}, {"position", 120000}, {"offset", 12000}, {"length", 48000}})
			.at("event")
			.at("id");
	const auto third =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 160000}, {"length", 48000}})
			.at("event")
			.at("id");
	f.call("event.toPart", {{"events", {f.event, second, third}}});
	const Json before = f.call("project.get");
	const Json history = f.call("history.get");
	const Json result = f.call("event.deleteOverlaps", {{"events", {third, f.event, second}}});
	CHECK(result.at("events").size() == 2);
	const Json after = f.call("project.get");
	for (const Json& event : after.at("audioEvents"))
	{
		if (event.at("id") == f.event)
		{
			CHECK(event.at("length") == 24000);
		}
		else if (event.at("id") == second)
		{
			CHECK(event.at("length") == 40000);
			CHECK(event.at("offset") == 12000);
		}
		else
		{
			CHECK(event.at("length") == 48000);
		}
	}
	CHECK(f.call("history.get").at("steps").size() == history.at("steps").size() + 1);
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
	f.call("history.redo");
	CHECK(f.call("project.get") == after);
}

TEST_CASE("Delete Overlaps respects part boundaries and rejects invalid or locked selections", "[integration]")
{
	Fixture f;
	const auto other =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 120000}, {"length", 48000}})
			.at("event")
			.at("id");
	f.call("event.toPart", {{"events", {other}}});
	const Json before = f.call("project.get");
	CHECK(f.call("event.deleteOverlaps", {{"events", {f.event, other}}}).at("events").empty());
	CHECK(f.call("project.get") == before);
	CHECK_THAT(f.fails("event.deleteOverlaps", {{"events", {f.event, f.event}}}), ContainsSubstring("duplicate"));
	CHECK_THAT(f.fails("event.deleteOverlaps", {{"events", {f.event, -1}}}), ContainsSubstring("no audio event"));
	CHECK_THAT(f.fails("event.deleteOverlaps", {{"events", Json::array()}}), ContainsSubstring("empty"));
	// Coincident slices keep the newer event, and undo restores the removed one with all its content.
	const auto same =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 96000}, {"length", 48000}})
			.at("event")
			.at("id");
	const Json coincident = f.call("project.get");
	CHECK(f.call("event.deleteOverlaps", {{"events", {same, f.event}}}).at("removed") == Json::array({f.event}));
	f.call("history.undo");
	CHECK(f.call("project.get") == coincident);
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	const Json locked = f.call("project.get");
	CHECK_THAT(f.fails("event.deleteOverlaps", {{"events", {other, f.event}}}), ContainsSubstring("locked"));
	CHECK(f.call("project.get") == locked);
}

TEST_CASE("Close Gaps time stretches only the selected slice audio and preserves pitch and undo", "[integration]")
{
	Fixture f;
	// A sustained note makes a pitch-preserving stretch distinguishable from slowing its playback rate.
	test::Audio tone;
	tone.samples.resize(192000);
	for (size_t i = 0; i < tone.samples.size(); ++i)
		tone.samples[i] =
			static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * static_cast<double>(i) / 48000.0));
	test::writeWav(f.file, tone);
	f.call("project.save", {{"path", (f.dir.path() / "stretch.dawproject").u8string()}});
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 48000}, {"length", 24000}});
	const auto second =
		f.call("audioEvent.add",
			 {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"offset", 168000}, {"length", 24000}})
			.at("event")
			.at("id");
	f.call("event.toPart", {{"events", {f.event, second}}});
	const Json before = f.call("project.get");
	const size_t steps = f.call("history.get").at("steps").size();
	const Json result = f.stretch(Json::array({second, f.event}));
	CHECK(result.at("events") == Json::array({f.event}));
	const Json after = f.call("project.get");
	CHECK(after.at("clips").back().at("name") == before.at("clips")[0].at("name").get<std::string>() + " Flattened");
	for (const auto& event : after.at("audioEvents"))
		if (event.at("id") == f.event)
		{
			CHECK(event.at("position") == 96000);
			CHECK(event.at("length") == 48000);
			CHECK(event.at("offset") == 0);
			CHECK(event.at("clip") != f.clip);
			const Json job = f.waitForJob(f.call("clip.estimatePitch", {{"clip", event.at("clip")}}));
			REQUIRE(job.at("state") == "done");
			CHECK(job.at("result").at("channels")[0].at("pitch").get<double>() == Catch::Approx(440).margin(2));
		}
		else
		{
			CHECK(event == before.at("audioEvents")[1]);
		}
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
	f.call("history.redo");
	CHECK(f.call("project.get") == after);
}

TEST_CASE("Close Gaps time stretches a slice with its pitch edits", "[integration]")
{
	Fixture f;
	test::Audio tone;
	tone.samples = test::sing({{69.0, 4.0}});
	test::writeWav(f.file, tone);
	f.call("project.save", {{"path", (f.dir.path() / "stretch.dawproject").u8string()}});
	f.call("clip.setPitchSegments",
		{{"clip", f.clip}, {"segments", {{{"start", 0}, {"end", 192000}, {"pitch", 69}, {"shift", 7}}}}});
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 48000}, {"length", 24000}});
	const auto second =
		f.call("audioEvent.add",
			 {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"offset", 168000}, {"length", 24000}})
			.at("event")
			.at("id");
	f.stretch(Json::array({f.event, second}));
	const Json events = f.call("project.get").at("audioEvents");
	const auto stretched =
		std::find_if(events.begin(), events.end(), [&](const Json& event) { return event.at("id") == f.event; });
	REQUIRE(stretched != events.end());
	CHECK(stretched->at("length") == 48000);
	const Json clip = stretched->at("clip");
	CHECK(clip != f.clip);
	const Json job = f.waitForJob(f.call("clip.estimatePitch", {{"clip", clip}}));
	REQUIRE(job.at("state") == "done");
	CHECK(job.at("result").at("channels")[0].at("pitch").get<double>() ==
		Catch::Approx(440.0 * std::exp2(7.0 / 12.0)).margin(3));
	// The new audio has the edits in it, so they don't play twice.
	CHECK(f.call("clip.getPitchSegments", {{"clip", clip}}).at("segments").empty());
}

TEST_CASE("Close Gaps time stretches a slice with its track's Single Voice follow", "[integration]")
{
	Fixture f;
	test::Audio tone;
	tone.samples = test::sing({{69.0, 4.0}});
	test::writeWav(f.file, tone);
	f.call("project.save", {{"path", (f.dir.path() / "stretch.dawproject").u8string()}});
	f.call("clip.setPitchSegments", {{"clip", f.clip}, {"segments", {{{"start", 0}, {"end", 192000}, {"pitch", 69}}}}});
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("chord.follow", {{"track", f.track}, {"mode", "singleVoice"}, {"voice", "soprano"}});
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 48000}, {"length", 24000}});
	const auto second =
		f.call("audioEvent.add",
			 {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"offset", 168000}, {"length", 24000}})
			.at("event")
			.at("id");
	f.stretch(Json::array({f.event, second}));
	const Json events = f.call("project.get").at("audioEvents");
	const auto stretched =
		std::find_if(events.begin(), events.end(), [&](const Json& event) { return event.at("id") == f.event; });
	REQUIRE(stretched != events.end());
	CHECK(stretched->at("length") == 48000);
	const Json clip = stretched->at("clip");
	CHECK(clip != f.clip);
	const Json job = f.waitForJob(f.call("clip.estimatePitch", {{"clip", clip}}));
	REQUIRE(job.at("state") == "done");
	// C's soprano is G4: the slice plays two semitones below the sung A4.
	CHECK(job.at("result").at("channels")[0].at("pitch").get<double>() ==
		Catch::Approx(440.0 * std::exp2(-2.0 / 12.0)).margin(3));
	CHECK(f.call("clip.getPitchSegments", {{"clip", clip}}).at("segments").empty());
}

TEST_CASE("Close Gaps time stretch follows musical warping and rolls back failed pairs", "[integration]")
{
	Fixture f;
	f.call("project.save", {{"path", (f.dir.path() / "stretch.dawproject").u8string()}});
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 60}, {"musical", true}});
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 168000}, {"length", 24000}});
	const auto second =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"length", 24000}})
			.at("event")
			.at("id");
	const auto third =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 960000}, {"length", 24000}})
			.at("event")
			.at("id");
	const Json before = f.call("project.get");
	const Json failed =
		f.waitForJob(f.call("event.closeGaps", {{"events", {f.event, second, third}}, {"mode", "timeStretch"}}));
	CHECK(failed.at("state") == "failed");
	CHECK_THAT(failed.at("error").get<std::string>(), ContainsSubstring("ratio"));
	CHECK(f.call("project.get") == before);
	CHECK(std::filesystem::directory_iterator(f.dir.path() / "Audio") == std::filesystem::directory_iterator{});
	f.stretch(Json::array({f.event, second}));
	const Json after = f.call("project.get");
	CHECK(after.at("audioEvents")[0].at("length") == 48000);
	CHECK(after.at("audioEvents")[0].at("offset") == 0);
	CHECK(after.at("audioEvents")[1] == before.at("audioEvents")[1]);
	CHECK(f.clipJson() == before.at("clips")[0]);
}

TEST_CASE("Close Gaps time stretch shifts a stretched clip's formants once", "[integration]")
{
	Fixture f;
	// Eight harmonics of 220 Hz at falling levels.
	test::Audio tone;
	for (int i = 0; i < 192000; ++i)
	{
		double value = 0.0;
		for (int harmonic = 1; harmonic <= 8; ++harmonic)
			value += std::sin(2.0 * 3.14159265358979 * 220.0 * harmonic * i / 48000.0) / harmonic;
		tone.samples.push_back(static_cast<float>(0.25 * value));
	}
	test::writeWav(f.file, tone);
	f.call("project.save", {{"path", (f.dir.path() / "stretch.dawproject").u8string()}});
	f.call("clip.setWarp", {{"clip", f.clip}, {"preset", "spectral"}, {"formantShift", 7}});
	f.call("audioEvent.set", {{"event", f.event}, {"length", 24000}});
	f.call("event.resize", {{"events", {f.event}}, {"edge", "end"}, {"delta", 24000}, {"mode", "timeStretch"}});
	const auto second =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 156000}, {"length", 24000}})
			.at("event")
			.at("id");
	// How steep the waveform the event plays is for its level: higher the more its high partials have.
	const auto brightness = [&f]
	{
		const Json project = f.call("project.get");
		const auto find = [&project](const char* list, const Json& id)
		{
			for (const Json& each : project.at(list))
				if (each.at("id") == id)
					return each;
			return Json();
		};
		const Json clip = find("clips", find("audioEvents", f.event).at("clip"));
		const test::Audio audio = test::readWav(find("media", clip.at("media")).at("path").get<std::string>());
		double steps = 0.0;
		double level = 0.0;
		for (size_t i = 9600; i < 38400; ++i)
		{
			steps += std::pow(static_cast<double>(audio.samples.at(i)) - audio.samples.at(i - 1), 2.0);
			level += std::pow(static_cast<double>(audio.samples.at(i)), 2.0);
		}
		return std::sqrt(steps / level);
	};
	f.call("event.flatten", {{"events", {f.event}}});
	const double played = brightness();
	f.call("history.undo");
	f.stretch(Json::array({f.event, second}));
	CHECK(brightness() == Catch::Approx(played).epsilon(0.03));
}

TEST_CASE("Close Gaps crossfades selected slices without moving their starts", "[integration]")
{
	Fixture f;
	f.call("audioEvent.set", {{"event", f.event}, {"length", 24000}});
	const Json second =
		f.call("audioEvent.add",
			 {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"offset", 48000}, {"length", 24000}})
			.at("event")
			.at("id");
	f.call("event.toPart", {{"events", {f.event, second}}});
	// The crossfade is the default crossfade (reference manual p. 391).
	f.call("settings.set",
		{{"key", "editing.defaultCrossfade"},
			{"value", {{"mode", "equalPower"}, {"shape", "equalPower"}, {"outShape", "equalPower"}}}});
	const Json before = f.call("project.get");
	const size_t steps = f.call("history.get").at("steps").size();
	const Json result = f.call("event.closeGaps", {{"events", {second, f.event}}});
	CHECK(result.at("events").size() == 2);
	const Json after = f.call("project.get");
	for (const Json& event : after.at("audioEvents"))
	{
		if (event.at("id") == f.event)
		{
			CHECK(event.at("position") == 96000);
			CHECK(event.at("offset") == 0);
			CHECK(event.at("length") == 48480);
		}
		else
		{
			CHECK(event.at("position") == 144000);
			CHECK(event.at("offset") == 48000);
			CHECK(event.at("length") == 24000);
			CHECK(event.at("crossfade").at("from") == f.event);
			CHECK(event.at("crossfade").at("mode") == "equalPower");
		}
	}
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
	f.call("history.redo");
	CHECK(f.call("project.get") == after);
}

TEST_CASE("Close Gaps uses the requested length capped at half the next slice's played length", "[integration]")
{
	struct Case
	{
		bool musical;
		int64_t nextLength;
		int64_t overlap;
		int64_t firstLength;
	};
	for (const Case& each : {Case{false, 24000, 1200, 49200}, Case{false, 480, 240, 48240},
			 Case{true, 24000, 1200, 98400}, Case{true, 480, 120, 96240}})
	{
		CAPTURE(each.musical, each.nextLength);
		Fixture f;
		if (each.musical)
			f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 60}, {"musical", true}});
		f.call("audioEvent.set", {{"event", f.event}, {"length", 24000}});
		const Json second = f.call("audioEvent.add",
								 {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"offset", 48000},
									 {"length", each.nextLength}})
								.at("event")
								.at("id");
		f.call("event.closeGaps", {{"events", {second, f.event}}, {"length", 25}});
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
		{
			if (event.at("id") == f.event)
			{
				CHECK(event.at("length") == each.firstLength);
				if (each.musical)
					CHECK(event.at("playedLength") == 48000 + each.overlap);
			}
			else
			{
				CHECK(event.at("position") == 144000);
				CHECK(event.at("length") == each.nextLength);
				CHECK(event.at("crossfade").at("from") == f.event);
			}
		}
	}
}

TEST_CASE("Close Gaps respects selection boundaries and fails atomically without source audio", "[integration]")
{
	Fixture f;
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 168000}, {"length", 24000}});
	const Json second =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"length", 24000}})
			.at("event")
			.at("id");
	const Json before = f.call("project.get");
	CHECK_THAT(f.fails("event.closeGaps", {{"events", {f.event, second}}}), ContainsSubstring("audio"));
	CHECK(f.call("project.get") == before);
	f.call("event.toPart", {{"events", {second}}});
	const Json separate = f.call("project.get");
	CHECK(f.call("event.closeGaps", {{"events", {f.event, second}}}).at("events").empty());
	CHECK(f.call("project.get") == separate);
	CHECK_THAT(f.fails("event.closeGaps", {{"events", {f.event, f.event}}}), ContainsSubstring("duplicate"));
	CHECK_THAT(f.fails("event.closeGaps", {{"events", Json::array()}}), ContainsSubstring("empty"));
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	CHECK_THAT(f.fails("event.closeGaps", {{"events", {f.event, second}}}), ContainsSubstring("locked"));
}

TEST_CASE("Close Gaps follows musical warping and rolls back earlier pairs on failure", "[integration]")
{
	Fixture f;
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 60}, {"musical", true}});
	f.call("audioEvent.set", {{"event", f.event}, {"length", 24000}});
	const Json second =
		f.call("audioEvent.add",
			 {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"offset", 168000}, {"length", 24000}})
			.at("event")
			.at("id");
	const Json third =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 180000}, {"length", 24000}})
			.at("event")
			.at("id");
	const Json before = f.call("project.get");
	CHECK_THAT(f.fails("event.closeGaps", {{"events", {f.event, second, third}}}), ContainsSubstring("audio"));
	CHECK(f.call("project.get") == before);
	f.call("event.closeGaps", {{"events", {f.event, second}}});
	const Json after = f.call("project.get");
	for (const Json& event : after.at("audioEvents"))
		if (event.at("id") == f.event)
		{
			CHECK(event.at("length") == 96960);
			CHECK(event.at("playedLength") == 48480);
		}
	f.call("history.undo");
	f.call("event.set", {{"events", {second}}, {"lane", 1}});
	CHECK(f.call("event.closeGaps", {{"events", {f.event, second}}}).at("events").empty());
}

TEST_CASE("a sound is measured where it starts as the detection measures the onsets it finds", "[unit]")
{
	for (const Loop& loop : {rockLoop(), swingLoop()})
	{
		const test::Audio& audio = loop.audio;
		const auto width = static_cast<size_t>(audio.channels);
		const int64_t lead = engine::analysis::OnsetDetector::lead(audio.sampleRate);
		for (const engine::analysis::Onset& onset : detect(audio))
		{
			const auto from = static_cast<size_t>(std::max<int64_t>(0, onset.frame - lead));
			const engine::analysis::Onset measured = engine::analysis::OnsetDetector::measure(audio.sampleRate,
				audio.channels, audio.samples.data() + (from * width), audio.frames() - from,
				static_cast<size_t>(onset.frame) - from);
			INFO("the onset at frame " << onset.frame);
			CHECK(measured.frame == onset.frame - static_cast<int64_t>(from));
			CHECK(std::abs(measured.rise - onset.rise) < 1e-9);
			CHECK(measured.peak >= onset.peak - 1e-9); // over the whole 20 ms, which the detection starts later
			CHECK(measured.peak < onset.peak + 0.5);
		}
	}
	// Nothing to measure: no rise, and silence far below -60 dBFS.
	const std::vector<float> silence(1000, 0.0F);
	const engine::analysis::Onset quiet = engine::analysis::OnsetDetector::measure(48000, 1, silence.data(), 1000, 500);
	CHECK(quiet.rise == 0.0);
	CHECK(quiet.peak < -100.0);
	CHECK(engine::analysis::OnsetDetector::measure(48000, 1, silence.data(), 1000, 1000).rise == 0.0);
}

TEST_CASE("hitpoints inserted or moved by hand get the peak and intensity of the sound where they are", "[unit]")
{
	Fixture f;
	const Json detected = f.detect().at("hitpoints");
	REQUIRE(detected.size() == f.hits.size());
	const Json& ghost = detected.at(g_ghost);
	const auto at = ghost.at("position").get<int64_t>();
	const auto ghostPeak = ghost.at("peak").get<double>();
	const auto ghostIntensity = ghost.at("intensity").get<double>();
	const auto find = [&f](int64_t position)
	{
		const Json hitpoints = f.clipJson().at("hitpoints");
		const auto found = std::find_if(hitpoints.begin(), hitpoints.end(),
			[position](const Json& hitpoint) { return hitpoint.at("position") == position; });
		REQUIRE(found != hitpoints.end());
		return *found;
	};

	// The sharpest one moved by a frame: locked, at most 1, so that the next ones are measured against a detected one.
	size_t sharpest = 0;
	for (size_t i = 0; i < detected.size(); ++i)
		if (detected.at(i).at("intensity") == 1.0)
			sharpest = i;
	REQUIRE(sharpest != g_ghost);
	const auto top = detected.at(sharpest).at("position").get<int64_t>();
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", top}, {"moveTo", top + 1}});
	CHECK(find(top + 1).at("intensity").get<double>() <= 1.0);

	// Moved into the decay 50 ms later, it is quieter and its level doesn't rise there.
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", at}, {"moveTo", at + 2400}});
	const Json moved = find(at + 2400);
	CHECK(moved.at("peak").get<double>() < ghostPeak - 3.0);
	CHECK(moved.at("intensity") == 0.0);
	CHECK(moved.at("locked") == true);

	// Inserted where the ghost note starts, it has what the detection found there: so a threshold below its peak
	// keeps it once it is unlocked, and the MIDI note it makes is as soft as the detected one's.
	f.call("clip.addHitpoint", {{"clip", f.clip}, {"position", at}});
	const Json inserted = find(at);
	CHECK(std::abs(inserted.at("peak").get<double>() - ghostPeak) < 0.5);
	CHECK(std::abs(inserted.at("intensity").get<double>() - ghostIntensity) < 1e-6);
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", at}, {"locked", false}});
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", at + 2400}, {"disabled", true}});
	f.call("clip.setHitpointFilter", {{"clip", f.clip}, {"threshold", ghostPeak - 6.0}});
	CHECK(f.active().size() == f.hits.size());
	const Json made = f.call("event.fromHitpoints", {{"event", f.event}, {"create", "midiNotes"}});
	Json notes;
	const Json project = f.call("project.get");
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") == made.at("part"))
			notes = part.at("notes");
	REQUIRE(notes.size() == f.hits.size());
	const auto velocity = notes.at(g_ghost).at("velocity").get<double>();
	CHECK(velocity > 2.0 / 127.0);
	CHECK(velocity < 0.3);

	// Moved back, the sharpest one is measured against the next sharpest detected one: it is the sharpest again.
	f.call("clip.setHitpoint", {{"clip", f.clip}, {"position", top + 1}, {"moveTo", top}});
	CHECK(find(top).at("intensity") == 1.0);
	CHECK(std::abs(find(top).at("peak").get<double>() - detected.at(sharpest).at("peak").get<double>()) < 0.5);
}

TEST_CASE("a hitpoint's intensity is relative to the detected hitpoints, not to a sharper locked one", "[unit]")
{
	Fixture f;
	const Json detected = f.detect().at("hitpoints");
	REQUIRE(detected.size() == f.hits.size());
	// As if the detection had missed its sharpest one and the ghost note, and the sharpest was then inserted: locked,
	// its intensity capped at 1 though it rises more than the sharpest detected one, which isn't there anymore.
	double second = 0.0;
	for (const Json& hitpoint : detected)
		if (const auto intensity = hitpoint.at("intensity").get<double>(); intensity < 1.0)
			second = std::max(second, intensity);
	const auto ghostIntensity = detected.at(g_ghost).at("intensity").get<double>();
	REQUIRE(ghostIntensity < second * 0.9);
	REQUIRE(second < 0.999);
	Json given = Json::array();
	for (size_t i = 0; i < detected.size(); ++i)
	{
		Json hitpoint = detected.at(i);
		const auto intensity = hitpoint.at("intensity").get<double>();
		if (i == g_ghost || intensity == second)
			continue;
		if (intensity == 1.0)
			hitpoint["locked"] = true;
		else
			hitpoint["intensity"] = intensity / second;
		given.push_back(std::move(hitpoint));
	}
	f.call("clip.setHitpoints", {{"clip", f.clip}, {"hitpoints", given}});
	const auto at = detected.at(g_ghost).at("position").get<int64_t>();
	const Json hitpoints = f.call("clip.addHitpoint", {{"clip", f.clip}, {"position", at}}).at("hitpoints");
	const auto inserted = std::find_if(
		hitpoints.begin(), hitpoints.end(), [at](const Json& hitpoint) { return hitpoint.at("position") == at; });
	REQUIRE(inserted != hitpoints.end());
	CHECK(std::abs(inserted->at("intensity").get<double>() - (ghostIntensity / second)) < 1e-6);
}

TEST_CASE("hitpoints inserted where the detection found them get its intensities", "[unit]")
{
	Fixture f;
	SECTION("a drum loop")
	{
	}
	SECTION("a sound that rises most in the last frame measured, 20 ms after it starts")
	{
		test::Audio audio;
		audio.samples.assign(96000, 0.0F);
		const auto burst = [&audio](size_t at, double level)
		{
			for (size_t i = 0; i < 4800; ++i)
				audio.samples[at + i] += static_cast<float>(level * std::exp(-static_cast<double>(i) / 960.0));
		};
		burst(9600, 0.004);
		burst(9600 + 960, 0.8);
		burst(48000, 1.0); // the sharpest
		const std::string file = (f.dir.path() / "late.wav").u8string();
		test::writeWav(file, audio);
		const Json media = f.call("media.add", {{"path", file}}).at("media");
		f.clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	}
	Json detected = f.detect().at("hitpoints");
	f.call("clip.removeHitpoints", {{"clip", f.clip}});
	// The sharpest one first, which the others' intensities are relative to.
	std::stable_sort(detected.begin(), detected.end(),
		[](const Json& a, const Json& b) { return a.at("intensity").get<double>() > b.at("intensity").get<double>(); });
	REQUIRE(detected.size() > 1);
	REQUIRE(detected.at(0).at("intensity") == 1.0);
	for (const Json& hitpoint : detected)
	{
		INFO("the hitpoint at " << hitpoint.at("position"));
		const Json hitpoints =
			f.call("clip.addHitpoint", {{"clip", f.clip}, {"position", hitpoint.at("position")}}).at("hitpoints");
		const auto inserted = std::find_if(hitpoints.begin(), hitpoints.end(),
			[&hitpoint](const Json& each) { return each.at("position") == hitpoint.at("position"); });
		REQUIRE(inserted != hitpoints.end());
		CHECK(std::abs(inserted->at("intensity").get<double>() - hitpoint.at("intensity").get<double>()) < 1e-6);
		CHECK(std::abs(inserted->at("peak").get<double>() - hitpoint.at("peak").get<double>()) < 0.5);
	}
}

TEST_CASE("clip.setHitpoints sets a clip's hitpoints as given and checks them", "[unit]")
{
	Fixture f;
	const Json given = {{{"position", 3000}, {"peak", -12.0}, {"intensity", 0.5}, {"locked", true}},
		{{"position", 1000}, {"peak", -6.0}, {"intensity", 1.0}, {"disabled", true}, {"active", true}}};
	const Json result = f.call("clip.setHitpoints", {{"clip", f.clip}, {"hitpoints", given}});
	REQUIRE(result.at("hitpoints").size() == 2);
	// By position, active as the filters have it.
	CHECK(result.at("hitpoints").at(0) ==
		Json{{"position", 1000}, {"peak", -6.0}, {"intensity", 1.0}, {"locked", false}, {"disabled", true},
			{"active", false}});
	CHECK(result.at("hitpoints").at(1).at("locked") == true);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Set hitpoints");
	// They can be given back as they come.
	const auto opened = f.call("project.revision").at("project").get<uint64_t>();
	CHECK(f.call("clip.setHitpoints",
			  {{"clip", f.clip}, {"hitpoints", result.at("hitpoints")}, {"project", opened}, {"path", f.file}}) ==
		result);

	const auto set = [&f](const Json& hitpoint)
	{ return f.fails("clip.setHitpoints", {{"clip", f.clip}, {"hitpoints", Json::array({hitpoint})}}); };
	CHECK_THAT(set({{"position", -1}, {"peak", 0.0}, {"intensity", 0.0}}), ContainsSubstring("within the clip"));
	CHECK_THAT(set({{"position", 192000}, {"peak", 0.0}, {"intensity", 0.0}}), ContainsSubstring("within the clip"));
	CHECK_THAT(set({{"position", 0}, {"peak", 0.0}, {"intensity", 1.5}}), ContainsSubstring("0 to 1"));
	CHECK_THAT(set({{"position", 0}, {"peak", 0.0}}), ContainsSubstring("intensity"));
	const Json twice = {
		{{"position", 5}, {"peak", 0.0}, {"intensity", 0.0}}, {{"position", 5}, {"peak", -1.0}, {"intensity", 0.0}}};
	CHECK_THAT(f.fails("clip.setHitpoints", {{"clip", f.clip}, {"hitpoints", twice}}),
		ContainsSubstring("two hitpoints at 5"));
	CHECK_THAT(
		f.fails("clip.setHitpoints", {{"clip", 999}, {"hitpoints", Json::array()}}), ContainsSubstring("no clip 999"));
	// A job's hitpoints go only to the clip and file it detected them in.
	CHECK_THAT(f.fails("clip.setHitpoints", {{"clip", f.clip}, {"hitpoints", Json::array()}, {"project", opened + 1}}),
		ContainsSubstring("another project was opened"));
	CHECK_THAT(f.fails("clip.setHitpoints", {{"clip", f.clip}, {"hitpoints", Json::array()}, {"path", "other.wav"}}),
		ContainsSubstring("relinked"));
	// Nor in place of hitpoints edited since: replaces are those the clip had, whatever their active says.
	Json replaces = result.at("hitpoints");
	replaces.at(0).erase("active");
	replaces.at(1).at("active") = false;
	CHECK(f.call("clip.setHitpoints",
			  {{"clip", f.clip}, {"hitpoints", result.at("hitpoints")}, {"replaces", replaces}}) == result);
	for (const auto& [key, value] : std::vector<std::pair<std::string, Json>>{
			 {"position", 1001}, {"peak", -6.5}, {"intensity", 0.9}, {"locked", true}, {"disabled", false}})
	{
		Json other = replaces;
		other.at(0)[key] = value;
		INFO("another " << key);
		CHECK_THAT(f.fails("clip.setHitpoints", {{"clip", f.clip}, {"hitpoints", Json::array()}, {"replaces", other}}),
			ContainsSubstring("edited meanwhile"));
	}
	CHECK(f.clipJson().at("hitpoints") == result.at("hitpoints")); // nothing changed
}

TEST_CASE("detecting hitpoints runs as a job, which can be cancelled and fails without the clip or its file", "[unit]")
{
	Fixture f;
	// The job is held at its first job.progress, which it sends after its first read of the file, until the test
	// cancelled it, opened another project or removed the clip (#1079, #1154). It checks for job.cancel before each
	// read, so the file takes more than one: the loop's four seconds do. A clip of its own, which no event uses, so
	// that it can be removed.
	const Json media = f.call("media.add",
							{{"path", f.file}, {"sampleRate", 48000}, {"channels", 1},
								{"length", static_cast<int64_t>(rockLoop().audio.frames())}})
						   .at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const size_t steps = f.call("history.get").at("steps").size();
	const auto whileHeld = [&f, clip](const std::function<void(uint64_t job)>& during)
	{ return test::whileHeld(f.engine, f.client, "clip.detectHitpoints", {{"clip", clip}}, during); };

	SECTION("cancelled, it leaves the hitpoints as they were")
	{
		const Json finished = whileHeld(
			[&f](uint64_t job) { CHECK(f.call("job.cancel", {{"job", job}}).at("job").at("state") == "running"); });
		CHECK(finished.at("state") == "cancelled");
		CHECK(f.call("history.get").at("steps").size() == steps);
	}
	SECTION("another project opened meanwhile fails the job")
	{
		const Json finished = whileHeld([&f](uint64_t /*job*/) { f.call("project.new"); });
		CHECK(finished.at("state") == "failed");
		CHECK_THAT(finished.at("error").get<std::string>(), ContainsSubstring("another project was opened"));
		CHECK(f.call("project.get").at("clips").empty());
	}
	SECTION("cancelled after its last read, it leaves the hitpoints as they were")
	{
		// A file of one read: the job is held after it, with nothing left to do but to set the hitpoints.
		test::Audio loop = rockLoop().audio;
		loop.samples.resize(48000);
		const std::string file = (f.dir.path() / "short.wav").u8string();
		test::writeWav(file, loop);
		const Json source = f.call("media.add", {{"path", file}}).at("media");
		const auto shortClip = f.call("clip.add", {{"media", source.at("id")}}).at("clip").at("id").get<int64_t>();
		const size_t before = f.call("history.get").at("steps").size();
		const Json finished = test::whileHeld(f.engine, f.client, "clip.detectHitpoints", {{"clip", shortClip}},
			[&f](uint64_t job) { f.call("job.cancel", {{"job", job}}); });
		CHECK(finished.at("state") == "cancelled");
		CHECK(f.call("history.get").at("steps").size() == before);
	}
	SECTION("media relinked meanwhile fails the job")
	{
		// Silence, so that a detection of it finds no hitpoints.
		test::Audio silence = rockLoop().audio;
		std::fill(silence.samples.begin(), silence.samples.end(), 0.0F);
		const std::string other = (f.dir.path() / "other.wav").u8string();
		test::writeWav(other, silence);
		const Json finished = whileHeld(
			[&](uint64_t job)
			{
				f.call("media.relink", {{"files", Json::array({{{"media", media.at("id")}, {"path", other}}})}});
				// The job can't set what it finds anymore: a second one detects in the new file.
				const auto second = f.call("clip.detectHitpoints", {{"clip", clip}}).at("job").at("id").get<uint64_t>();
				REQUIRE(second != job);
				const Json detected = test::waitForJob(f.client, second);
				INFO(detected.dump());
				REQUIRE(detected.at("state") == "done");
				CHECK(detected.at("result").at("hitpoints").empty());
			});
		CHECK(finished.at("state") == "failed");
		CHECK_THAT(finished.at("error").get<std::string>(), ContainsSubstring("relinked meanwhile"));
		f.clip = clip;
		CHECK(f.clipJson().at("hitpoints").empty());
	}
	SECTION("hitpoints edited by hand meanwhile stay, and fail the job")
	{
		f.clip = clip;
		const Json given = {{{"position", 1000}, {"peak", -6.0}, {"intensity", 1.0}},
			{{"position", 5000}, {"peak", -6.0}, {"intensity", 0.5}}};
		std::string command;
		Json parameters = {{"clip", clip}};
		SECTION("inserted")
		{
			command = "clip.addHitpoint";
			parameters["position"] = 3000;
		}
		SECTION("moved")
		{
			f.call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", given}});
			command = "clip.setHitpoint";
			parameters.update({{"position", 1000}, {"moveTo", 2000}});
		}
		SECTION("locked")
		{
			f.call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", given}});
			command = "clip.setHitpoint";
			parameters.update({{"position", 1000}, {"locked", true}});
		}
		SECTION("disabled")
		{
			f.call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", given}});
			command = "clip.setHitpoint";
			parameters.update({{"position", 1000}, {"disabled", true}});
		}
		SECTION("removed")
		{
			f.call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", given}});
			command = "clip.removeHitpoints";
		}
		Json edited;
		const Json finished =
			whileHeld([&](uint64_t /*job*/) { edited = f.call(command, parameters).at("hitpoints"); });
		CHECK(finished.at("state") == "failed");
		CHECK_THAT(finished.at("error").get<std::string>(), ContainsSubstring("hitpoints were edited meanwhile"));
		CHECK(f.clipJson().at("hitpoints") == edited);
		CHECK(f.detect().at("hitpoints").size() == f.hits.size()); // another detection starts from them
	}
	SECTION("an edit undone meanwhile and the filter, which isn't part of the hitpoints, don't fail the job")
	{
		f.clip = clip;
		f.call("clip.setHitpoints",
			{{"clip", clip}, {"hitpoints", Json::array({{{"position", 1000}, {"peak", -6.0}, {"intensity", 0.5}}})}});
		const Json finished = whileHeld(
			[&](uint64_t /*job*/)
			{
				f.call("clip.removeHitpoints", {{"clip", clip}});
				f.call("history.undo");
				f.call("clip.setHitpointFilter", {{"clip", clip}, {"intensity", 0.9}});
			});
		INFO(finished.dump());
		CHECK(finished.at("state") == "done");
		CHECK(f.clipJson().at("hitpoints").size() == f.hits.size());
	}
	SECTION("a second detection of the clip meanwhile is the same job")
	{
		const auto start = [&f](int64_t id)
		{ return f.call("clip.detectHitpoints", {{"clip", id}}).at("job").at("id").get<uint64_t>(); };
		uint64_t edited = 0;
		const Json finished = whileHeld(
			[&](uint64_t job)
			{
				CHECK(start(clip) == job);
				f.call("clip.setHitpointFilter", {{"clip", clip}, {"intensity", 0.9}});
				CHECK(start(clip) == job);
				const uint64_t other = start(f.clip); // another clip, of the same file
				CHECK(other != job);
				test::waitForJob(f.client, other);
				// The job can't set its hitpoints anymore: a second one can.
				f.call("clip.addHitpoint", {{"clip", clip}, {"position", 3000}});
				edited = start(clip);
				CHECK(edited != job);
				CHECK(test::waitForJob(f.client, edited).at("state") == "done");
			});
		CHECK(finished.at("state") == "failed");
		f.clip = clip;
		CHECK(f.clipJson().at("hitpoints").size() == f.hits.size());
		CHECK(start(clip) > edited); // once it ended, another one starts
	}
	SECTION("a second detection doesn't join one that is being cancelled")
	{
		uint64_t second = 0;
		const Json finished = whileHeld(
			[&](uint64_t job)
			{
				f.call("job.cancel", {{"job", job}});
				second = f.call("clip.detectHitpoints", {{"clip", clip}}).at("job").at("id").get<uint64_t>();
				CHECK(second != job);
				CHECK(test::waitForJob(f.client, second).at("state") == "done");
			});
		CHECK(finished.at("state") == "cancelled");
		CHECK(f.call("history.get").at("steps").size() == steps + 1);
	}
	SECTION("a clip removed meanwhile fails the job")
	{
		const Json finished = whileHeld([&f, clip](uint64_t /*job*/) { f.call("clip.remove", {{"clip", clip}}); });
		CHECK(finished.at("state") == "failed");
		CHECK_THAT(finished.at("error").get<std::string>(), ContainsSubstring("no clip " + std::to_string(clip)));
	}
	SECTION("a file it can't read fails the job, and inserting or moving hitpoints")
	{
		const Json missing = f.call("media.add",
								  {{"path", (f.dir.path() / "missing.wav").u8string()}, {"sampleRate", 48000},
									  {"channels", 1}, {"length", 48000}})
								 .at("media");
		const auto gone = f.call("clip.add", {{"media", missing.at("id")}}).at("clip").at("id").get<int64_t>();
		const Json one = {{{"position", 100}, {"peak", -6.0}, {"intensity", 1.0}}};
		f.call("clip.setHitpoints", {{"clip", gone}, {"hitpoints", one}});
		const Json before = f.call("project.get").at("clips");
		const Json finished = f.waitForJob(f.call("clip.detectHitpoints", {{"clip", gone}}));
		CHECK(finished.at("state") == "failed");
		CHECK_THAT(finished.at("error").get<std::string>(), ContainsSubstring("can't read"));
		CHECK_THAT(f.fails("clip.addHitpoint", {{"clip", gone}, {"position", 50}}), ContainsSubstring("can't read"));
		CHECK_THAT(f.fails("clip.setHitpoint", {{"clip", gone}, {"position", 100}, {"moveTo", 50}}),
			ContainsSubstring("can't read"));
		CHECK(f.call("project.get").at("clips") == before);
	}
}

TEST_CASE("Reset Slices cannot restore old clip bounds after Close Gaps time stretch", "[integration]")
{
	Fixture f;
	f.call("project.save", {{"path", (f.dir.path() / "stretch.dawproject").u8string()}});
	f.call("audioEvent.set", {{"event", f.event}, {"position", 97000}, {"offset", 12000}, {"length", 168000}});
	Json points = Json::array();
	for (const int64_t frame : {48000, 96000, 144000})
		points.push_back({{"position", frame}, {"peak", 0.0}, {"intensity", 1.0}});
	f.call("clip.setHitpoints", {{"clip", f.clip}, {"hitpoints", points}});
	const Json slices = f.call("quantize.slice", {{"events", {f.event}}, {"offset", 0.0}}).at("events");
	REQUIRE(slices.size() == 4);
	f.call("quantize.set", {{"preset", "1/8"}});
	f.call("quantize.apply", {{"events", slices}});
	const Json sliced = f.call("project.get").at("audioEvents");
	REQUIRE(sliced[0].contains("sliceOrigin"));
	REQUIRE(sliced[1].contains("slicedFrom"));
	REQUIRE(sliced[0].contains("quantizeOrigin"));
	for (size_t i = 0; i < 3; ++i)
		f.call(
			"audioEvent.set", {{"event", sliced[i].at("id")}, {"length", sliced[i].at("length").get<int64_t>() / 2}});
	const Json before = f.call("project.get");
	const Json changed = f.stretch(slices).at("events");
	REQUIRE(changed.size() == 3);
	const Json stretched = f.call("project.get");
	for (const auto& event : stretched.at("audioEvents"))
		if (std::find(changed.begin(), changed.end(), event.at("id")) != changed.end())
		{
			CHECK(!event.contains("quantizeOrigin"));
			CHECK(!event.contains("sliceOrigin"));
			CHECK(!event.contains("slicedFrom"));
		}
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
	f.call("history.redo");
	CHECK(f.call("project.get") == stretched);
	f.call("quantize.resetSlices", {{"events", slices}});
	const Json reset = f.call("project.get");
	std::map<int64_t, int64_t> mediaLengths;
	for (const auto& media : reset.at("media"))
		mediaLengths[media.at("id").get<int64_t>()] = media.at("length").get<int64_t>();
	std::map<int64_t, int64_t> clipLengths;
	for (const auto& clip : reset.at("clips"))
		clipLengths[clip.at("id").get<int64_t>()] = mediaLengths.at(clip.at("media").get<int64_t>());
	for (const auto& event : reset.at("audioEvents"))
	{
		CHECK(event.at("offset").get<int64_t>() >= 0);
		CHECK(event.at("offset").get<int64_t>() + event.at("length").get<int64_t>() <=
			clipLengths.at(event.at("clip").get<int64_t>()));
	}
}

TEST_CASE("Close Gaps time stretch is a cancellable job that rejects stale results", "[integration]")
{
	Fixture f;
	f.call("project.save", {{"path", (f.dir.path() / "stretch.dawproject").u8string()}});
	f.call("audioEvent.set", {{"event", f.event}, {"length", 24000}});
	const Json second =
		f.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 144000}, {"length", 24000}})
			.at("event")
			.at("id");
	const Json before = f.call("project.get");
	Json expected = before;
	std::string state = "done";
	CHECK_THAT(f.fails("history.transaction",
				   {{"description", "no async edits"},
					   {"commands",
						   {{{"command", "event.closeGaps"},
							   {"parameters", {{"events", {f.event, second}}, {"mode", "timeStretch"}}}}}}}),
		ContainsSubstring("transaction"));
	const Json finished =
		test::whileHeld(f.engine, f.client, "event.closeGaps", {{"events", {f.event, second}}, {"mode", "timeStretch"}},
			[&](uint64_t job)
			{
				CHECK(f.call("project.get") == before);
				f.call("transport.locate", {{"position", 1234}});
				SECTION("cancel")
				{
					f.call("job.cancel", {{"job", job}});
					state = "cancelled";
				}
				SECTION("edit")
				{
					f.call("audioEvent.set", {{"event", f.event}, {"volume", -6.0}});
					expected = f.call("project.get");
					state = "failed";
				}
				SECTION("undo")
				{
					f.call("history.undo");
					expected = f.call("project.get");
					state = "failed";
				}
				SECTION("replace project")
				{
					f.call("project.new");
					expected = f.call("project.get");
					state = "failed";
				}
				SECTION("success")
				{
				}
			});
	CHECK(finished.at("state") == state);
	if (state != "done")
	{
		CHECK(f.call("project.get") == expected);
		if (std::filesystem::exists(f.dir.path() / "Audio"))
			for (const auto& entry : std::filesystem::directory_iterator(f.dir.path() / "Audio"))
				CHECK(entry.path().extension() != ".wav");
	}
	else
	{
		CHECK(finished.at("result").at("events") == Json::array({f.event}));
	}
}

TEST_CASE("Flatten discards slice origins and removes files after an outer rollback", "[integration]")
{
	Fixture f;
	f.call("project.save", {{"path", (f.dir.path() / "flatten.dawproject").u8string()}});
	f.call("audioEvent.set", {{"event", f.event}, {"position", 97000}, {"offset", 12000}, {"length", 168000}});
	f.call("clip.setHitpoints",
		{{"clip", f.clip}, {"hitpoints", {{{"position", 48000}, {"peak", 0.0}, {"intensity", 1.0}}}}});
	const Json slices = f.call("quantize.slice", {{"events", {f.event}}, {"offset", 0.0}}).at("events");
	f.call("quantize.apply", {{"events", slices}});
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120}, {"musical", true}});
	f.call("audioEvent.set", {{"event", f.event}, {"length", 18000}});
	const Json before = f.call("project.get");
	SECTION("render lock rollback")
	{
		f.call("audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}});
		const Json finished =
			test::whileHeld(f.engine, f.client, "track.renderInPlace", {{"tracks", {f.track}}, {"tail", 0}},
				[&](uint64_t job)
				{
					CHECK_THAT(f.fails("event.flatten", {{"events", slices}}), ContainsSubstring("being rendered"));
					const Json closed =
						f.waitForJob(f.call("event.closeGaps", {{"events", slices}, {"mode", "timeStretch"}}));
					CHECK(closed.at("state") == "failed");
					CHECK_THAT(closed.at("error").get<std::string>(), ContainsSubstring("being rendered"));
					CHECK(f.call("project.get") == before);
					for (const auto& entry : std::filesystem::directory_iterator(f.dir.path() / "Audio"))
					{
						CHECK(entry.path().filename().u8string().find("Flattened") == std::string::npos);
						CHECK(entry.path().filename().u8string().find("Closed Gap") == std::string::npos);
					}
					f.call("job.cancel", {{"job", job}});
				});
		CHECK(finished.at("state") == "cancelled");
	}
	SECTION("outer rollback")
	{
		f.fails("history.transaction",
			{{"description", "rollback flatten"},
				{"commands",
					{{{"command", "event.flatten"}, {"parameters", {{"events", slices}}}},
						{{"command", "audioEvent.set"}, {"parameters", {{"event", -1}, {"volume", -6}}}}}}});
		CHECK(f.call("project.get") == before);
		for (const auto& entry : std::filesystem::directory_iterator(f.dir.path() / "Audio"))
			CHECK(entry.path().extension() != ".wav");
	}
	SECTION("origins and undo")
	{
		REQUIRE(before.at("audioEvents")[0].contains("quantizeOrigin"));
		REQUIRE(before.at("audioEvents")[0].contains("sliceOrigin"));
		REQUIRE(before.at("audioEvents")[1].contains("slicedFrom"));
		f.call("event.flatten", {{"events", slices}});
		const Json flattened = f.call("project.get");
		for (const auto& event : flattened.at("audioEvents"))
		{
			CHECK(!event.contains("quantizeOrigin"));
			CHECK(!event.contains("sliceOrigin"));
			CHECK(!event.contains("slicedFrom"));
		}
		f.call("quantize.resetSlices", {{"events", slices}});
		CHECK(f.call("project.get") == flattened);
		f.call("history.undo");
		CHECK(f.call("project.get") == before);
		f.call("history.redo");
		CHECK(f.call("project.get") == flattened);
	}
}

TEST_CASE("imported and recorded audio gets its hitpoints detected automatically", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine, "automatic hitpoint detection test");
	const auto call = [&](const std::string& command, const Json& parameters = Json::object())
	{
		const engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto importAudio = [&](const Json& parameters)
	{
		const Json started = call("audioFile.import", parameters);
		const Json job = test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result");
	};
	const Loop loop = rockLoop();
	const std::string file = (dir.path() / "loop.wav").u8string();
	test::writeWav(file, loop.audio);

	// The clip.detectHitpoints jobs since the engine started.
	const auto detectJobs = [&]
	{
		const Json list = call("job.list");
		Json found = Json::array();
		for (const Json& job : list.at("jobs"))
			if (job.at("kind") == "clip.detectHitpoints")
				found.push_back(job);
		return found;
	};
	// Waits for the detection job the last command started and checks that it set the clip's hitpoints to the loop's
	// hits, within 5 ms, which the project then has.
	const auto waitForDetection = [&](int64_t clip)
	{
		const Json jobs = detectJobs();
		REQUIRE(jobs.size() == 1);
		const Json finished = test::waitForJob(client, jobs.at(0).at("id").get<uint64_t>());
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("clip") == clip);
		CHECK(finished.at("object") == clip); // which clip a failed one was for, as the sample editor shows it
		const Json hitpoints = finished.at("result").at("hitpoints");
		REQUIRE(hitpoints.size() == loop.hits.size());
		for (size_t i = 0; i < hitpoints.size(); ++i)
			CHECK(std::abs(hitpoints.at(i).at("position").get<int64_t>() -
					  std::llround(loop.hits.at(i) * loop.audio.sampleRate)) <= 0.005 * loop.audio.sampleRate);
		const Json clips = call("project.get").at("clips");
		const auto found =
			std::find_if(clips.begin(), clips.end(), [clip](const Json& item) { return item.at("id") == clip; });
		REQUIRE(found != clips.end());
		CHECK(found->at("hitpoints").size() == loop.hits.size());
	};

	SECTION("audioFile.import detects the hitpoints of the imported file's clip")
	{
		const Json result = importAudio({{"files", Json::array({file})}});
		REQUIRE(result.at("job").is_null()); // no copy job
		REQUIRE(result.at("events").size() == 1);
		CHECK(detectJobs().size() == 1);
		waitForDetection(call("project.get").at("clips").at(0).at("id").get<int64_t>());
	}

	SECTION("audioFile.import into the pool only (clipsOnly) detects them too")
	{
		const Json result = importAudio({{"files", Json::array({file})}, {"clipsOnly", true}});
		CHECK(result.at("events").empty());
		CHECK(detectJobs().size() == 1);
		waitForDetection(call("project.get").at("clips").at(0).at("id").get<int64_t>());
	}

	SECTION("recording.add detects the hitpoints of the recorded clip")
	{
		const auto track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
		const Json result = call("recording.add",
			{{"tracks",
				Json::array({{{"track", track}, {"path", file},
					{"takes",
						Json::array({{{"position", 0}, {"offset", 0},
							{"length", static_cast<int64_t>(loop.audio.frames())}}})}}})}});
		const int64_t clip = result.at("clips").at(0).get<int64_t>();
		CHECK(detectJobs().size() == 1);
		waitForDetection(clip);
	}

	// With the setting on, the detection's result is analysis of the clip that history doesn't record: the import (or
	// recording) is one undo step, and one Undo after the job ended removes it, hitpoints with it; the job's result
	// doesn't add a step or drop the redo history meanwhile.
	SECTION("the detection adds no undo step: one Undo after its job ended removes the import")
	{
		importAudio({{"files", Json::array({file})}});
		const int64_t clip = call("project.get").at("clips").at(0).at("id").get<int64_t>();
		call("track.add", {{"type", "midi"}}); // another step, then undone, so that a redo history is there to keep
		call("history.undo");
		waitForDetection(clip); // the job ends meanwhile
		Json history = call("history.get");
		CHECK(history.at("steps").size() == 2); // Import audio files, Add track — no step for the hitpoints
		CHECK(history.at("position") == 1);
		CHECK(history.at("steps").at(1).at("action") == "Add track");
		call("history.undo"); // one Undo removes the import
		history = call("history.get");
		CHECK(history.at("position") == 0);
		CHECK(history.at("steps").size() == 2); // still no step of the detection's own
		const Json undone = call("project.get");
		CHECK(undone.at("audioEvents").empty());
		CHECK(undone.at("clips").empty()); // the clip went with the import, hitpoints with the clip
		call("history.redo");
		CHECK(call("project.get").at("clips").at(0).at("id") == clip);
	}

	SECTION("the detection adds no undo step: one Undo after its job ended removes the recording")
	{
		const auto track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
		const Json result = call("recording.add",
			{{"tracks",
				Json::array({{{"track", track}, {"path", file},
					{"takes", Json::array({{{"position", 0}, {"offset", 0}, {"length", 48000}}})}}})}});
		const int64_t clip = result.at("clips").at(0).get<int64_t>();
		call("track.add", {{"type", "midi"}});
		call("history.undo");
		waitForDetection(clip);
		Json history = call("history.get");
		CHECK(history.at("steps").size() == 3); // Add track, Record, Add track — no step for the hitpoints
		CHECK(history.at("position") == 2);
		CHECK(history.at("steps").at(1).at("action") == "Record");
		call("history.undo"); // one Undo removes the recording
		history = call("history.get");
		CHECK(history.at("position") == 1);
		CHECK(history.at("steps").size() == 3);
		const Json undone = call("project.get");
		CHECK(undone.at("audioEvents").empty());
		CHECK(undone.at("clips").empty());
	}

	SECTION("clip.detectHitpoints while the detection runs is that job, with no undo step")
	{
		test::HeldJob held(engine, "clip.detectHitpoints");
		importAudio({{"files", Json::array({file})}});
		const int64_t clip = call("project.get").at("clips").at(0).at("id").get<int64_t>();
		REQUIRE(held.waitUntilHeld());
		CHECK(call("clip.detectHitpoints", {{"clip", clip}}).at("job").at("id") == held.job());
		CHECK(held.release());
		waitForDetection(clip);
		CHECK(call("history.get").at("steps").size() == 1);
	}

	SECTION("hitpoints inserted by hand while the detection runs stay")
	{
		test::HeldJob held(engine, "clip.detectHitpoints");
		importAudio({{"files", Json::array({file})}});
		const int64_t clip = call("project.get").at("clips").at(0).at("id").get<int64_t>();
		REQUIRE(held.waitUntilHeld());
		const Json inserted = call("clip.addHitpoint", {{"clip", clip}, {"position", 3000}}).at("hitpoints");
		CHECK(held.release());
		CHECK(test::waitForJob(client, held.job()).at("state") == "failed");
		CHECK(call("project.get").at("clips").at(0).at("hitpoints") == inserted);
	}

	SECTION("with Enable Automatic Hitpoint Detection off, no job starts")
	{
		call("settings.set", {{"key", "editing.automaticHitpointDetection"}, {"value", false}});
		importAudio({{"files", Json::array({file})}});
		CHECK(detectJobs().empty());
		CHECK(call("project.get").at("clips").at(0).at("hitpoints").empty());
		const auto track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
		call("recording.add",
			{{"tracks",
				Json::array({{{"track", track}, {"path", file},
					{"takes", Json::array({{{"position", 0}, {"offset", 0}, {"length", 48000}}})}}})}});
		CHECK(detectJobs().empty());
	}
}
