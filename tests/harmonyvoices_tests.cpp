// SPDX-License-Identifier: GPL-3.0-or-later
// Harmony voices from monophonic audio (#184, docs/features/harmony-voices.md): the notes found in audio, the pitch
// segments that make the voices, and event.generateHarmonyVoices with and without a chord track.
#include "engine/analysis/pitch.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/singing.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;
using test::sing;
using test::Tone;

namespace
{
	constexpr double g_rate = 48000.0;

	// The middle pitch around a time of audio, 0 without one.
	double pitchAt(const std::vector<float>& audio, double seconds, double rate = g_rate)
	{
		const auto first = audio.begin() + static_cast<std::ptrdiff_t>((seconds - 0.1) * rate);
		const std::vector<float> around(first, first + static_cast<std::ptrdiff_t>(0.2 * rate));
		const auto notes = engine::analysis::pitchSegments(
			engine::analysis::pitchCurve(around, rate), static_cast<int64_t>(around.size()));
		return notes.size() == 1 ? notes.front().pitch : 0.0;
	}

	// How far the pitch between two times is from the pitch given, at most.
	double deviation(const std::vector<float>& audio, double from, double to, double pitch)
	{
		const engine::analysis::PitchCurve curve = engine::analysis::pitchCurve(audio, g_rate);
		double most = 0.0;
		const auto last = static_cast<size_t>(to * g_rate / curve.hop);
		for (auto i = static_cast<size_t>(from * g_rate / curve.hop); i < last; ++i)
			most = std::max(most, std::abs(curve.notes.at(i) - pitch));
		return most;
	}

	struct Fixture
	{
		explicit Fixture(const std::vector<float>& audio, int rate = 48000, int channels = 1)
		{
			test::Audio file;
			file.sampleRate = rate;
			file.channels = channels;
			for (const float sample : audio)
				for (int c = 0; c < channels; ++c)
					file.samples.push_back(sample);
			path = dir.path() / "lead.wav";
			test::writeWav(path, file);
			call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
			call("project.set", {{"sampleRate", 48000}});
			track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"name", "Lead"}})
						.at("track")
						.at("id")
						.get<int64_t>();
			const Json media = call("media.add", {{"path", path.u8string()}}).at("media");
			clip = call("clip.add", {{"media", media.at("id")}, {"name", "Lead"}}).at("clip").at("id").get<int64_t>();
			event = addEvent(48000, static_cast<int64_t>(audio.size()));
		}

		int64_t addEvent(int64_t position, int64_t length)
		{
			return call("audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", position}, {"offset", 0}, {"length", length}})
				.at("event")
				.at("id")
				.get<int64_t>();
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = client.call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const Json& parameters)
		{
			const engine::Result result = client.call("event.generateHarmonyVoices", parameters);
			REQUIRE(!result.ok());
			return result.error;
		}

		Json finish(const Json& parameters)
		{
			const Json started = call("event.generateHarmonyVoices", parameters);
			return test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		}

		Json generate(const Json& more = Json::object())
		{
			Json parameters = {{"event", event}};
			parameters.update(more);
			const Json job = finish(parameters);
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}

		Json item(const std::string& list, const Json& id)
		{
			const Json project = call("project.get");
			for (const Json& each : project.at(list))
				if (each.at("id") == id)
					return each;
			FAIL("no item " << id << " in " << list);
		}

		// The first channel of the media file that an event's clip plays.
		std::vector<float> played(const Json& id)
		{
			const Json media = item("clips", item("audioEvents", id).at("clip")).at("media");
			const test::Audio audio = test::readWav(item("media", media).at("path").get<std::string>());
			std::vector<float> first;
			for (size_t i = 0; i < audio.samples.size(); i += static_cast<size_t>(audio.channels))
				first.push_back(audio.samples[i]);
			return first;
		}

		// What the project plays from a position for frames, on the first channel.
		std::vector<float> render(int64_t position, int64_t frames)
		{
			call("audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 8}});
			call("transport.stop");
			call("transport.locate", {{"position", position}});
			call("transport.play");
			call("audio.render", {{"frames", frames}});
			call("transport.stop");
			return call("audio.capture", {{"start", 0}, {"frames", frames}, {"channel", 0}})
				.at("samples")
				.get<std::vector<float>>();
		}

		// The pitch each segment of a clip's plays at.
		std::vector<double> playedPitches(int64_t id)
		{
			std::vector<double> pitches;
			const Json result = call("clip.getPitchSegments", {{"clip", id}});
			for (const Json& segment : result.at("segments"))
				pitches.push_back(segment.at("pitch").get<double>() + segment.at("shift").get<double>());
			return pitches;
		}

		size_t renderedFiles() const
		{
			size_t count = 0;
			std::error_code error;
			for (std::filesystem::directory_iterator it(dir.path() / "Audio", error);
				!error && it != std::filesystem::directory_iterator(); it.increment(error))
				count += it->path().extension() == ".wav" ? 1 : 0;
			return count;
		}

		test::TempDir dir;
		std::filesystem::path path;
		engine::Engine engine;
		engine::Client client{engine};
		int64_t track = 0;
		int64_t clip = 0;
		int64_t event = 0;
	};

	// The semitones of the first nonzero pitch point in the render snapshot of an audio event.
	double snapshotShift(engine::Engine& engine, int64_t event)
	{
		for (const engine::RenderMedia& media : engine.renderSnapshots().acquire().media)
			if (media.id == static_cast<engine::ObjectId>(event))
				for (const engine::dsp::PitchPoint& point : media.pitch)
					if (point.semitones != 0.0)
						return point.semitones;
		return 0.0;
	}
}

TEST_CASE("the pitch curve follows tones over the voice's range", "[unit]")
{
	for (const double pitch : {34.0, 45.0, 57.3, 69.0, 80.6})
	{
		INFO(pitch);
		CHECK(pitchAt(sing({{pitch, 0.4}}), 0.2) == Approx(pitch).margin(0.1));
	}
	CHECK(pitchAt(sing({{57.0, 0.4}}, 44100.0), 0.2, 44100.0) == Approx(57.0).margin(0.1));
}

TEST_CASE("silence and noise have no notes", "[unit]")
{
	const auto notesOf = [](const std::vector<float>& audio)
	{
		return engine::analysis::pitchSegments(
			engine::analysis::pitchCurve(audio, g_rate), static_cast<int64_t>(audio.size()));
	};
	CHECK(notesOf({}).empty());
	CHECK(notesOf(std::vector<float>(24000)).empty());
	std::vector<float> noise(24000);
	uint32_t random = 1; // a linear congruential generator, so that every run hears the same noise
	for (float& sample : noise)
	{
		random = (random * 1664525U) + 1013904223U;
		sample = (static_cast<float>(random >> 16U) / 65536.0F) - 0.5F;
	}
	CHECK(notesOf(noise).empty());
}

TEST_CASE("a sung line splits into its notes, vibrato and all", "[unit]")
{
	const std::vector<float> audio =
		sing({{0.0, 0.1}, {60.0, 0.5}, {62.0, 0.3}, {0.0, 0.2}, {67.0, 0.8, 0.8}, {0.0, 0.1}});
	const std::vector<engine::analysis::PitchSegment> notes = engine::analysis::pitchSegments(
		engine::analysis::pitchCurve(audio, g_rate), static_cast<int64_t>(audio.size()));
	REQUIRE(notes.size() == 3);
	const std::vector<Tone> expected = {{60.0, 0.1}, {62.0, 0.6}, {67.0, 1.1}}; // pitch and start
	const std::vector<double> ends = {0.6, 0.9, 1.9};
	for (size_t i = 0; i < notes.size(); ++i)
	{
		INFO(i);
		CHECK(notes[i].pitch == Approx(expected[i].pitch).margin(0.2));
		CHECK(static_cast<double>(notes[i].start) / g_rate == Approx(expected[i].seconds).margin(0.03));
		CHECK(static_cast<double>(notes[i].end) / g_rate == Approx(ends[i]).margin(0.03));
	}
	CHECK(notes[0].end == notes[1].start); // legato: no gap
}

TEST_CASE("notes with a slide between them meet in it", "[unit]")
{
	for (const Tone& slide : {Tone{64.0, 0.12, 0.0, 60.0}, Tone{67.0, 0.15, 0.0, 60.0}, Tone{60.0, 0.2, 0.0, 72.0}})
	{
		INFO(slide.from << " to " << slide.pitch);
		const std::vector<float> audio = sing({{slide.from, 0.5}, slide, {slide.pitch, 0.5}});
		const auto notes = engine::analysis::pitchSegments(
			engine::analysis::pitchCurve(audio, g_rate), static_cast<int64_t>(audio.size()));
		REQUIRE(notes.size() == 2);
		CHECK(notes[0].pitch == Approx(slide.from).margin(0.1));
		CHECK(notes[1].pitch == Approx(slide.pitch).margin(0.1));
		CHECK(notes[0].end == notes[1].start);
		CHECK(static_cast<double>(notes[0].end) / g_rate == Approx(0.5 + (slide.seconds / 2.0)).margin(0.03));
		CHECK(notes[0].steadyEnd < notes[0].end);
		CHECK(notes[1].steadyStart > notes[1].start);
	}
}

TEST_CASE("a sound that slides all the way is one note", "[unit]")
{
	const std::vector<float> audio = sing({{0.0, 0.1}, {67.0, 0.12, 0.0, 60.0}, {0.0, 0.1}});
	const auto notes = engine::analysis::pitchSegments(
		engine::analysis::pitchCurve(audio, g_rate), static_cast<int64_t>(audio.size()));
	REQUIRE(!notes.empty());
	CHECK(static_cast<double>(notes.front().start) / g_rate == Approx(0.1).margin(0.03));
	CHECK(static_cast<double>(notes.back().end) / g_rate == Approx(0.22).margin(0.03));
	for (size_t i = 1; i < notes.size(); ++i)
		CHECK(notes[i].start == notes[i - 1].end);
}

TEST_CASE("without a chord track the four voices are 3 semitones above and 3, 6 and 9 below", "[integration]")
{
	const std::vector<float> audio = sing({{0.0, 0.2}, {60.0, 0.5}, {64.0, 0.5}, {0.0, 0.2}});
	Fixture f(audio);
	f.addEvent(480000, 4800); // stays on the original track alone
	f.call("channel.set", {{"channel", f.item("tracks", f.track).at("channel").get<int64_t>()}, {"volume", 0.5}});
	const Json before = f.call("project.get");
	const Json made = f.generate();

	const std::vector<std::string> names = {"Soprano", "Alto", "Tenor", "Bass"};
	const std::vector<double> semitones = {3.0, -3.0, -6.0, -9.0};
	REQUIRE(made.at("tracks").size() == 4);
	REQUIRE(made.at("events").size() == 4);
	const Json project = f.call("project.get");
	REQUIRE(project.at("tracks").size() == 5); // in the track list's order
	CHECK(project.at("tracks").at(0).at("id") == f.track);
	for (size_t i = 0; i < 4; ++i)
		CHECK(project.at("tracks").at(i + 1).at("id") == made.at("tracks").at(i));
	CHECK(project.at("audioEvents").size() == before.at("audioEvents").size() + 4);
	CHECK(project.at("media") == before.at("media")); // the voices share the original file
	CHECK(f.renderedFiles() == 0);
	const Json sourceClip = f.item("clips", f.clip);
	CHECK(f.call("clip.getPitchSegments", {{"clip", f.clip}}).at("segments").empty());
	for (size_t i = 0; i < names.size(); ++i)
	{
		INFO(names[i]);
		const Json track = f.item("tracks", made.at("tracks").at(i));
		const Json event = f.item("audioEvents", made.at("events").at(i));
		CHECK(track.at("name") == names[i]);
		CHECK(f.item("channels", track.at("channel")).at("volume") == 0.5);
		CHECK(event.at("track") == track.at("id"));
		CHECK(event.at("position") == 48000);
		CHECK(event.at("length") == audio.size());
		CHECK(event.at("clip") == made.at("clips").at(i));
		const Json clip = f.item("clips", event.at("clip"));
		CHECK(clip.at("name") == "Lead " + names[i]);
		CHECK(clip.at("media") == sourceClip.at("media"));
		const Json segments = f.call("clip.getPitchSegments", {{"clip", clip.at("id").get<int64_t>()}}).at("segments");
		REQUIRE(segments.size() == 2);
		CHECK(segments.at(0).at("pitch") == Approx(60.0).margin(0.2));
		CHECK(segments.at(1).at("pitch") == Approx(64.0).margin(0.2));
		for (const Json& segment : segments)
		{
			INFO(segment.dump());
			CHECK(segment.at("shift") == Approx(semitones[i]).margin(0.05));
			CHECK(segment.at("straighten") == 0.0);
			CHECK(!segment.at("curve").get<std::string>().empty());
		}
	}
	CHECK(f.played(f.event) == audio);

	f.call("history.undo"); // one step
	const Json undone = f.call("project.get");
	CHECK(undone.at("tracks") == before.at("tracks"));
	CHECK(undone.at("audioEvents") == before.at("audioEvents"));
	CHECK(undone.at("clips") == before.at("clips"));
	CHECK(undone.at("media") == before.at("media"));
}

TEST_CASE("harmony voices play through the source audio with their segments", "[integration]")
{
	const std::vector<float> audio = sing({{60.0, 0.5}, {64.0, 1.0, 0.7}});
	Fixture f(audio);
	const Json made = f.generate({{"voices", 1}, {"reduceVibrato", 100}});
	const Json voice = f.item("audioEvents", made.at("events").at(0));
	const Json clip = f.item("clips", voice.at("clip"));
	const Json segments = f.call("clip.getPitchSegments", {{"clip", clip.at("id").get<int64_t>()}}).at("segments");
	REQUIRE(segments.size() == 2);
	CHECK(segments.at(0).at("pitch") == Approx(60.0).margin(0.2));
	CHECK(segments.at(1).at("pitch") == Approx(64.0).margin(0.2));
	for (const Json& segment : segments)
	{
		INFO(segment.dump());
		CHECK(segment.at("shift") == Approx(3.0).margin(0.05));
		CHECK(segment.at("straighten") == Approx(1.0));
	}
	const Json project = f.call("project.get");
	for (const Json& track : project.at("tracks"))
		f.call("channel.set", {{"channel", track.at("channel")}, {"mute", track.at("id") != voice.at("track")}});
	const std::vector<float> played = f.render(48000, static_cast<int64_t>(audio.size()));
	REQUIRE(played.size() == audio.size());
	CHECK(pitchAt(played, 0.25) == Approx(63.0).margin(0.15));
	CHECK(deviation(played, 0.7, 1.3, 67.0) < 0.3);
	CHECK(f.played(f.event) == audio); // the source file stays as it is
}

TEST_CASE("harmony voices' pitch segments are edited on their own", "[integration]")
{
	const std::vector<float> audio = sing({{60.0, 0.5}});
	Fixture f(audio);
	const Json made = f.generate({{"voices", 2}});
	const Json soprano = f.item("audioEvents", made.at("events").at(0));
	const Json alto = f.item("audioEvents", made.at("events").at(1));
	const int64_t sopranoClip = soprano.at("clip").get<int64_t>();
	const int64_t altoClip = alto.at("clip").get<int64_t>();
	f.call("clip.movePitchSegments", {{"clip", sopranoClip}, {"semitones", 5}});
	CHECK(f.playedPitches(sopranoClip).at(0) == Approx(68.0).margin(0.3));
	CHECK(f.playedPitches(altoClip).at(0) == Approx(57.0).margin(0.3));
	CHECK(f.call("clip.getPitchSegments", {{"clip", f.clip}}).at("segments").empty());
}

TEST_CASE("harmony voices follow the voices of the chord track's voicings", "[integration]")
{
	// At 120 BPM: the event starts at 1 s, so its notes play from 1, 2 and 3 s, beats 2, 4 and 6. The file has another
	// sample rate than the project.
	Fixture f(sing({{62.0, 1.0}, {64.0, 1.0}, {65.0, 1.0}}, 44100.0), 44100, 2);
	f.call("chord.add", {{"position", 4 * time::g_ticksPerQuarter}, {"chord", "C"}});
	f.call("chord.add", {{"position", 6 * time::g_ticksPerQuarter}, {"chord", "F"}});
	const Json chords = f.call("chord.get").at("events");
	REQUIRE(chords.size() == 2);
	REQUIRE(chords.at(0).at("start") == 96000);

	const Json made = f.generate();
	REQUIRE(made.at("events").size() == 4);
	const std::vector<double> semitones = {3.0, -3.0, -6.0, -9.0};
	for (size_t voice = 0; voice < 4; ++voice)
	{
		INFO(voice);
		const Json event = f.item("audioEvents", made.at("events").at(voice));
		const std::vector<double> pitches = f.playedPitches(event.at("clip").get<int64_t>());
		REQUIRE(pitches.size() == 3);
		CHECK(pitches.at(0) == Approx(62.0 + semitones[voice]).margin(0.25)); // before the first chord
		for (size_t chord = 0; chord < 2; ++chord)
		{
			INFO(chord);
			const auto chordPitches = chords.at(chord).at("pitches").get<std::vector<int>>(); // from the lowest up
			const int expected = voice == 3
				? chordPitches.front()
				: chordPitches.at(chordPitches.size() - 1 - std::min(voice, chordPitches.size() - 1));
			CHECK(pitches.at(chord + 1) == Approx(expected).margin(0.25));
		}
	}

	// A muted chord track leads nothing.
	f.call("chord.setTrack", {{"mute", true}});
	const Json plain = f.generate({{"voices", 1}});
	const Json plainEvent = f.item("audioEvents", plain.at("events").at(0));
	const std::vector<double> plainPitches = f.playedPitches(plainEvent.at("clip").get<int64_t>());
	REQUIRE(plainPitches.size() == 3);
	CHECK(plainPitches.at(1) == Approx(67.0).margin(0.25));
}

TEST_CASE("the harmony voices follow the chord track in Single Voice mode", "[integration]")
{
	const std::vector<float> audio = sing({{62.0, 1.0}});
	Fixture f(audio);
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("chord.add", {{"position", 4 * time::g_ticksPerQuarter}, {"chord", "F"}});
	const Json made = f.generate({{"voices", 2}});
	const std::vector<std::string> voices = {"soprano", "alto"};
	const Json follow = f.call("chord.get").at("follow");
	REQUIRE(follow.size() == 2);
	for (size_t i = 0; i < voices.size(); ++i)
	{
		INFO(voices[i]);
		Json entry;
		for (const Json& each : follow)
			if (each.at("track") == made.at("tracks").at(i))
				entry = each;
		REQUIRE(!entry.is_null());
		CHECK(entry.at("mode") == "singleVoice");
		CHECK(entry.at("voice") == voices[i]);
		CHECK(entry.at("voicings") == "chordTrack");
		CHECK(entry.at("master") == 0);
		CHECK(entry.at("liveInput") == "off");
		REQUIRE(entry.at("source").size() == 2);
		CHECK(entry.at("source").at(0).at("chord") == "C");
	}
	const Json soprano = f.item("audioEvents", made.at("events").at(0));
	const Json alto = f.item("audioEvents", made.at("events").at(1));
	const auto playedShift = [&](const Json& event)
	{
		const auto snapshot = f.engine.renderSnapshots().acquire();
		for (const engine::RenderMedia& media : snapshot.media)
			if (media.id == static_cast<engine::ObjectId>(event.at("id").get<int64_t>()))
				for (const engine::dsp::PitchPoint& point : media.pitch)
					if (point.semitones != 0.0)
						return point.semitones;
		return 0.0;
	};
	const Json chords = f.call("chord.get").at("events");
	const auto voicePitch = [](const Json& chord, size_t voice)
	{
		const std::vector<int> pitches = chord.at("pitches").get<std::vector<int>>();
		return pitches.at(pitches.size() - 1 - voice);
	};
	// The stored segments keep the pitches as generated.
	for (const auto& [event, voice] : {std::pair{soprano, size_t{0}}, std::pair{alto, size_t{1}}})
	{
		INFO(voice);
		const Json segments = f.call("clip.getPitchSegments", {{"clip", event.at("clip")}}).at("segments");
		REQUIRE(segments.size() == 1);
		CHECK(segments.at(0).at("pitch").get<double>() + segments.at(0).at("shift").get<double>() ==
			Approx(voicePitch(chords.at(0), voice)).margin(0.25));
		CHECK(playedShift(event) == Approx(voicePitch(chords.at(0), voice) - 62.0).margin(0.25));
	}
	// Changing a chord changes what the voices play.
	f.call("chord.set", {{"events", {{{"event", chords.at(0).at("id")}, {"chord", "Am"}}}}});
	const Json changed = f.call("chord.get").at("events");
	CHECK(playedShift(soprano) == Approx(voicePitch(changed.at(0), 0) - 62.0).margin(0.25));
	CHECK(playedShift(alto) == Approx(voicePitch(changed.at(0), 1) - 62.0).margin(0.25));
}

TEST_CASE("an audio track follows the chord track in Single Voice mode", "[integration]")
{
	// The event starts at 1 s, with a C note and then a D note a quarter note later.
	Fixture f(sing({{60.0, 0.5}, {64.0, 0.5}}));
	f.call("clip.setPitchSegments",
		{{"clip", f.clip},
			{"segments",
				{{{"start", 0}, {"end", 24000}, {"pitch", 60.0}},
					{{"start", 24000}, {"end", 48000}, {"pitch", 64.0}}}}});
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("chord.add", {{"position", 3 * time::g_ticksPerQuarter}, {"chord", "F"}}); // 1.5 s: the second note
	const Json chords = f.call("chord.get").at("events");
	const auto top = [](const Json& chord) { return chord.at("pitches").back().get<int>(); };
	const auto pitched = [&]
	{
		const auto snapshot = f.engine.renderSnapshots().acquire();
		for (const engine::RenderMedia& media : snapshot.media)
			if (media.id == static_cast<engine::ObjectId>(f.event))
				return media.pitch;
		return std::vector<engine::dsp::PitchPoint>();
	};
	CHECK(pitched().empty()); // nothing follows yet
	f.call("chord.follow", {{"track", f.track}, {"mode", "singleVoice"}, {"voice", "soprano"}});
	const std::vector<engine::dsp::PitchPoint> points = pitched();
	REQUIRE(points.size() == 3);
	CHECK(points.at(0).target == Approx(0.0));
	CHECK(points.at(0).semitones == Approx(top(chords.at(0)) - 60.0).margin(0.05));
	CHECK(points.at(1).target == Approx(24000.0));
	CHECK(points.at(1).semitones == Approx(top(chords.at(1)) - 64.0).margin(0.05));
	CHECK(points.at(2).target == Approx(48000.0));
	CHECK(points.at(2).semitones == 0.0);
	// The stored segments stay as they are.
	const Json segments = f.call("clip.getPitchSegments", {{"clip", f.clip}}).at("segments");
	REQUIRE(segments.size() == 2);
	CHECK(segments.at(0).at("shift") == 0.0);
	CHECK(segments.at(1).at("shift") == 0.0);
	// A muted chord track leaves the notes as they are.
	f.call("chord.setTrack", {{"mute", true}});
	CHECK(pitched().empty());
	f.call("chord.setTrack", {{"mute", false}});
	// Changing a chord changes the note that plays; the bass stays within the stretcher's range by octaves.
	f.call("chord.set", {{"events", {{{"event", chords.at(0).at("id")}, {"chord", "D"}}}}});
	const Json changed = f.call("chord.get").at("events");
	CHECK(pitched().at(0).semitones == Approx(top(changed.at(0)) - 60.0).margin(0.05));
	f.call("chord.follow", {{"track", f.track}, {"voice", "bass"}});
	const int bass = changed.at(0).at("pitches").front().get<int>();
	double expected = bass - 60.0;
	while (expected > 24.0)
		expected -= 12.0;
	while (expected < -24.0)
		expected += 12.0;
	CHECK(pitched().at(0).semitones == Approx(expected).margin(0.05));
	// Under an undefined chord the note keeps its own pitch, while the note under the next chord follows.
	f.call("chord.set", {{"events", {{{"event", changed.at(0).at("id")}, {"chord", "X"}}}}});
	const Json undefined = f.call("chord.get").at("events");
	const std::vector<engine::dsp::PitchPoint> left = pitched();
	REQUIRE(left.size() == 2);
	CHECK(left.at(0).target == Approx(24000.0));
	CHECK(left.at(0).semitones == Approx(undefined.at(1).at("pitches").front().get<int>() - 64.0).margin(0.05));
}

TEST_CASE("a voice moves a note by octaves when its pitch of the chord is beyond 24 semitones", "[integration]")
{
	{
		Fixture f(sing({{74.0, 1.0}})); // D5 over C: the bass's C3 is -26 semitones
		f.call("chord.add", {{"position", 0}, {"chord", "C"}});
		const Json made = f.generate();
		const Json bass = f.item("audioEvents", made.at("events").at(3));
		const Json segments = f.call("clip.getPitchSegments", {{"clip", bass.at("clip")}}).at("segments");
		REQUIRE(segments.size() == 1);
		CHECK(segments.at(0).at("shift") == Approx(-14.0).margin(0.05)); // C4, not D3: a C
		CHECK(segments.at(0).at("pitch").get<double>() + segments.at(0).at("shift").get<double>() ==
			Approx(60.0).margin(0.25));
	}
	{
		Fixture f(sing({{45.0, 1.0}})); // A2 over F: the soprano's C5 is +27 semitones
		f.call("chord.add", {{"position", 0}, {"chord", "F"}});
		const Json made = f.generate({{"voices", 1}});
		const Json soprano = f.item("audioEvents", made.at("events").at(0));
		const Json segments = f.call("clip.getPitchSegments", {{"clip", soprano.at("clip")}}).at("segments");
		REQUIRE(segments.size() == 1);
		CHECK(segments.at(0).at("shift") == Approx(15.0).margin(0.05)); // C4, not A4: a C
		CHECK(segments.at(0).at("pitch").get<double>() + segments.at(0).at("shift").get<double>() ==
			Approx(60.0).margin(0.25));
	}
}

TEST_CASE("harmony voices take the fixed intervals under an undefined chord", "[integration]")
{
	Fixture f(sing({{62.0, 1.0}, {64.0, 1.0}})); // from 1 s and 2 s, beats 2 and 4
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("chord.add", {{"position", 4 * time::g_ticksPerQuarter}, {"chord", "X"}});
	const Json lowest = f.call("chord.get").at("events").at(0).at("pitches").front();
	const Json made = f.generate();
	const std::vector<double> semitones = {3.0, -3.0, -6.0, -9.0};
	for (size_t voice = 0; voice < 4; ++voice)
	{
		INFO(voice);
		const Json event = f.item("audioEvents", made.at("events").at(voice));
		const std::vector<double> pitches = f.playedPitches(event.at("clip").get<int64_t>());
		REQUIRE(pitches.size() == 2);
		CHECK(pitches.at(1) == Approx(64.0 + semitones[voice]).margin(0.25));
		if (voice == 3)
			CHECK(pitches.at(0) == Approx(lowest.get<int>()).margin(0.25));
	}
}

TEST_CASE("harmony voices follow Shift Chords", "[integration]")
{
	Fixture f(sing({{62.0, 1.0}, {64.0, 1.0}})); // the second note from 2 s, beat 4
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("chord.add", {{"position", (4 * time::g_ticksPerQuarter) + (time::g_ticksPerQuarter / 2)}, {"chord", "F"}});
	const Json chords = f.call("chord.get").at("events");
	REQUIRE(chords.at(0).at("pitches").back() != chords.at(1).at("pitches").back());
	for (const size_t chord : {size_t{0}, size_t{1}})
	{
		INFO(chord);
		if (chord == 1)
			f.call("chord.setTrack", {{"shiftChords", -time::g_ticksPerQuarter / 2}});
		const Json made = f.generate({{"voices", 1}});
		const Json event = f.item("audioEvents", made.at("events").at(0));
		const std::vector<double> pitches = f.playedPitches(event.at("clip").get<int64_t>());
		REQUIRE(pitches.size() == 2);
		CHECK(pitches.at(1) == Approx(chords.at(chord).at("pitches").back().get<int>()).margin(0.25));
	}
}

TEST_CASE("a note that the singer slides to takes the chord where its pitch is reached", "[integration]")
{
	Fixture f(sing({{62.0, 0.8}, {72.0, 0.2, 0.0, 62.0}, {72.0, 1.0}})); // the slide ends at 2 s, beat 4
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("chord.add", {{"position", 4 * time::g_ticksPerQuarter}, {"chord", "F"}});
	const Json chords = f.call("chord.get").at("events");
	REQUIRE(chords.at(0).at("pitches").back() != chords.at(1).at("pitches").back());
	const Json made = f.generate({{"voices", 1}});
	const Json event = f.item("audioEvents", made.at("events").at(0));
	const std::vector<double> pitches = f.playedPitches(event.at("clip").get<int64_t>());
	REQUIRE(pitches.size() == 2);
	CHECK(pitches.at(0) == Approx(chords.at(0).at("pitches").back().get<int>()).margin(0.25));
	CHECK(pitches.at(1) == Approx(chords.at(1).at("pitches").back().get<int>()).margin(0.25));
	// The follow plays the chords the generator chose: the snapshot's pitch points are the stored shifts.
	const Json segments = f.call("clip.getPitchSegments", {{"clip", event.at("clip")}}).at("segments");
	REQUIRE(segments.size() == 2);
	std::vector<double> followed;
	for (const engine::RenderMedia& media : f.engine.renderSnapshots().acquire().media)
		if (media.id == static_cast<engine::ObjectId>(event.at("id").get<int64_t>()))
			for (const engine::dsp::PitchPoint& point : media.pitch)
				if (point.semitones != 0.0)
					followed.push_back(point.semitones);
	REQUIRE(followed.size() == segments.size());
	for (size_t i = 0; i < segments.size(); ++i)
	{
		INFO(i);
		CHECK(followed.at(i) == Approx(segments.at(i).at("shift").get<double>()).margin(0.05));
	}
}

TEST_CASE("a note after a pause that starts exactly on a chord takes that chord", "[integration]")
{
	// A note, a pause, then a note starting at project 2 s, exactly on the F chord.
	Fixture f(sing({{62.0, 0.8}, {0.0, 0.2}, {72.0, 0.6}}));
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("chord.add", {{"position", 4 * time::g_ticksPerQuarter}, {"chord", "F"}});
	const Json chords = f.call("chord.get").at("events");
	const Json made = f.generate({{"voices", 1}});
	const Json event = f.item("audioEvents", made.at("events").at(0));
	const Json segments = f.call("clip.getPitchSegments", {{"clip", event.at("clip")}}).at("segments");
	REQUIRE(segments.size() == 2);
	const double fSoprano = chords.at(1).at("pitches").back().get<int>();
	CHECK(segments.at(1).at("pitch").get<double>() + segments.at(1).at("shift").get<double>() ==
		Approx(fSoprano).margin(0.25));
	const auto eventId = event.at("id").get<int64_t>();
	std::vector<double> followed;
	for (const engine::RenderMedia& media : f.engine.renderSnapshots().acquire().media)
		if (media.id == static_cast<engine::ObjectId>(eventId))
			for (const engine::dsp::PitchPoint& point : media.pitch)
				if (point.semitones != 0.0)
					followed.push_back(point.semitones);
	REQUIRE(followed.size() == 2);
	CHECK(followed.at(1) == Approx(segments.at(1).at("shift").get<double>()).margin(0.05));
}

TEST_CASE("Single Voice follows a chord track that has no source chords", "[integration]")
{
	SECTION("voices generated before the first chord is added")
	{
		Fixture f(sing({{62.0, 1.0}}));
		f.call("track.add", {{"type", "chord"}});
		const Json made = f.generate({{"voices", 2}});
		CHECK(f.call("chord.get").at("follow").size() == 2);
		const Json soprano = f.item("audioEvents", made.at("events").at(0));
		const Json alto = f.item("audioEvents", made.at("events").at(1));
		f.call("chord.add", {{"position", 0}, {"chord", "C"}});
		const std::vector<int> pitches = f.call("chord.get").at("events").at(0).at("pitches").get<std::vector<int>>();
		CHECK(snapshotShift(f.engine, soprano.at("id").get<int64_t>()) ==
			Approx(pitches.at(pitches.size() - 1) - 62.0).margin(0.05));
		CHECK(snapshotShift(f.engine, alto.at("id").get<int64_t>()) ==
			Approx(pitches.at(pitches.size() - 2) - 62.0).margin(0.05));
	}
	SECTION("voices generated under an undefined chord that becomes a chord")
	{
		Fixture f(sing({{62.0, 1.0}}));
		f.call("chord.add", {{"position", 0}}); // X
		const Json made = f.generate({{"voices", 1}});
		const Json event = f.item("audioEvents", made.at("events").at(0));
		const Json chords = f.call("chord.get").at("events");
		f.call("chord.set", {{"events", {{{"event", chords.at(0).at("id")}, {"chord", "C"}}}}});
		const int soprano = f.call("chord.get").at("events").at(0).at("pitches").back().get<int>();
		CHECK(snapshotShift(f.engine, event.at("id").get<int64_t>()) == Approx(soprano - 62.0).margin(0.05));
	}
}

TEST_CASE("an event cut at its left edge inside a note takes the chord at its start", "[integration]")
{
	Fixture f(sing({{62.0, 1.0}}));
	f.call(
		"clip.setPitchSegments", {{"clip", f.clip}, {"segments", {{{"start", 0}, {"end", 48000}, {"pitch", 62.0}}}}});
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("audioEvent.set", {{"event", f.event}, {"position", 0}, {"offset", 24000}, {"length", 24000}});
	f.call("chord.follow", {{"track", f.track}, {"mode", "singleVoice"}, {"voice", "soprano"}});
	const int soprano = f.call("chord.get").at("events").at(0).at("pitches").back().get<int>();
	CHECK(snapshotShift(f.engine, f.event) == Approx(soprano - 62.0).margin(0.05));
}

TEST_CASE("flattening a following audio event renders the pitch it plays", "[integration]")
{
	const std::vector<float> audio = sing({{62.0, 1.0}});
	Fixture f(audio);
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	const Json made = f.generate({{"voices", 1}});
	const Json event = f.item("audioEvents", made.at("events").at(0));
	const Json chords = f.call("chord.get").at("events");
	f.call("chord.set", {{"events", {{{"event", chords.at(0).at("id")}, {"chord", "D"}}}}});
	const int soprano = f.call("chord.get").at("events").at(0).at("pitches").back().get<int>();
	const Json project = f.call("project.get");
	for (const Json& track : project.at("tracks"))
		if (track.at("channel") != 0)
			f.call("channel.set", {{"channel", track.at("channel")}, {"mute", track.at("id") != event.at("track")}});
	const std::vector<float> before = f.render(48000, static_cast<int64_t>(audio.size()));
	CHECK(pitchAt(before, 0.5) == Approx(soprano).margin(0.15));
	f.call("event.flatten", {{"events", {event.at("id")}}});
	const std::vector<float> after = f.render(48000, static_cast<int64_t>(audio.size()));
	CHECK(after == before);
	const auto eventId = event.at("id").get<int64_t>();
	CHECK(pitchAt(f.played(eventId), 0.5) == Approx(soprano).margin(0.15));
	const Json flattened = f.item("audioEvents", eventId);
	CHECK(f.call("clip.getPitchSegments", {{"clip", flattened.at("clip")}}).at("segments").empty());
}

TEST_CASE("harmony voices of a stretched event follow the chords where its notes play", "[integration]")
{
	Fixture f(sing({{62.0, 0.5}, {64.0, 0.5}}));
	f.call("event.resize", {{"events", {f.event}}, {"edge", "end"}, {"delta", 48000}, {"mode", "timeStretch"}});
	f.call("clip.setPitchSegments",
		{{"clip", f.clip}, {"segments", {{{"start", 0}, {"end", 24000}, {"pitch", 62}, {"shift", 5}}}}});
	f.call("chord.add", {{"position", 0}, {"chord", "C"}});
	f.call("chord.add", {{"position", 4 * time::g_ticksPerQuarter}, {"chord", "F"}}); // 2 s: the second note
	const Json chords = f.call("chord.get").at("events");
	REQUIRE(chords.at(0).at("pitches").back() != chords.at(1).at("pitches").back());
	const Json made = f.generate({{"voices", 1}});
	const Json event = f.item("audioEvents", made.at("events").at(0));
	const std::vector<double> pitches = f.playedPitches(event.at("clip").get<int64_t>());
	REQUIRE(pitches.size() == 2);
	CHECK(pitches.at(0) == Approx(chords.at(0).at("pitches").back().get<int>()).margin(0.25));
	CHECK(pitches.at(1) == Approx(chords.at(1).at("pitches").back().get<int>()).margin(0.25));
	const Json clip = f.item("clips", made.at("clips").at(0));
	CHECK(clip.at("warp") == f.item("clips", f.clip).at("warp"));
	CHECK(clip.at("media") == f.item("clips", f.clip).at("media"));
	// The original's pitch edits aren't the voice's, whose notes are others.
	CHECK(f.call("clip.getPitchSegments", {{"clip", f.clip}}).at("segments").size() == 1);
	CHECK(f.call("clip.getPitchSegments", {{"clip", clip.at("id").get<int64_t>()}}).at("segments").size() == 2);
}

TEST_CASE("harmony voices take the event's part of the clip and reduce its vibrato", "[integration]")
{
	const std::vector<float> audio = sing({{60.0, 0.5}, {64.0, 1.0, 0.7}});
	Fixture f(audio);
	f.call("event.resize", {{"events", {f.event}}, {"edge", "start"}, {"delta", 24000}});
	const Json made = f.generate({{"voices", 2}, {"reduceVibrato", 100}});
	REQUIRE(made.at("tracks").size() == 2);
	const Json altoEvent = f.item("audioEvents", made.at("events").at(1));
	CHECK(altoEvent.at("offset") == 24000);
	const Json clip = f.item("clips", altoEvent.at("clip"));
	CHECK(clip.at("media") == f.item("clips", f.clip).at("media"));
	const Json segments = f.call("clip.getPitchSegments", {{"clip", clip.at("id").get<int64_t>()}}).at("segments");
	REQUIRE(!segments.empty());
	bool vibrato = false;
	for (const Json& segment : segments)
	{
		INFO(segment.dump());
		CHECK(segment.at("start").get<int64_t>() >= 24000);
		CHECK(segment.at("end").get<int64_t>() <= 72000);
		CHECK(segment.at("shift") == Approx(-3.0).margin(0.05));
		CHECK(segment.at("straighten") == Approx(1.0));
		const std::string curve = segment.at("curve").get<std::string>();
		CHECK(!curve.empty());
		std::istringstream values(curve);
		int most = 0;
		for (int cents = 0; values >> cents;)
			most = std::max(most, std::abs(cents));
		if (segment.at("pitch").get<double>() > 63.0)
		{
			CHECK(segment.at("pitch") == Approx(64.0).margin(0.2));
			CHECK(most > 30); // the vibrato that straighten takes out
			vibrato = true;
		}
	}
	CHECK(vibrato);
	CHECK(f.played(f.event) == audio); // the clip outside the event stays as it is
}

TEST_CASE("generating harmony voices refuses what doesn't fit", "[integration]")
{
	Fixture f(sing({{60.0, 0.3}}));
	CHECK_THAT(f.fails({{"event", 999}}), ContainsSubstring("no audio event 999"));
	CHECK_FALSE(f.fails({{"event", f.event}, {"voices", 5}}).empty());
	CHECK_FALSE(f.fails({{"event", f.event}, {"reduceVibrato", 101}}).empty());
	f.call("event.toPart", {{"events", {f.event}}});
	CHECK_THAT(f.fails({{"event", f.event}}), ContainsSubstring("audio part"));

	Fixture frozen(sing({{60.0, 0.3}}));
	frozen.call("audio.setDevice", {{"blockSize", 64}});
	const Json freeze = frozen.call("track.freeze", {{"tracks", {frozen.track}}, {"tail", 0}});
	REQUIRE(test::waitForJob(frozen.client, freeze.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK_THAT(frozen.fails({{"event", frozen.event}}), ContainsSubstring("frozen"));

	Fixture silent(std::vector<float>(24000));
	const Json before = silent.call("project.get");
	const Json job = silent.finish({{"event", silent.event}});
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("monophonic"));
	CHECK(silent.call("project.get") == before);
}

TEST_CASE("harmony voices that are cancelled or that the project changed under leave nothing behind", "[integration]")
{
	Fixture f(sing({{60.0, 0.3}}));
	const Json before = f.call("project.get");
	for (const bool cancel : {true, false})
	{
		INFO(cancel);
		test::HeldJob held(f.engine, "event.generateHarmonyVoices");
		const Json started = f.call("event.generateHarmonyVoices", {{"event", f.event}, {"voices", 1}});
		const auto job = started.at("job").at("id").get<uint64_t>();
		REQUIRE(held.waitUntilHeld());
		if (cancel)
			f.call("job.cancel", {{"job", job}});
		else
			f.call("track.add", {{"type", "audio"}});
		REQUIRE(held.release());
		CHECK(test::waitForJob(f.client, job).at("state") == (cancel ? "cancelled" : "failed"));
		CHECK(f.call("project.get").at("media") == before.at("media"));
		CHECK(f.call("project.get").at("audioEvents") == before.at("audioEvents"));
		CHECK(f.renderedFiles() == 0);
	}
}

TEST_CASE("track versions and other events of the original stay off the harmony tracks", "[integration]")
{
	Fixture f(sing({{60.0, 0.3}}));
	f.call("trackVersion.duplicate", {{"tracks", {f.track}}});
	const Json project = f.call("project.get");
	const Json source = f.item("tracks", f.track);
	const Json event = project.at("audioEvents").at(0).at("id");
	const Json made = f.generate({{"voices", 1}, {"event", event}});
	CHECK(f.item("tracks", f.track) == source);
	CHECK(f.item("audioEvents", event) == project.at("audioEvents").at(0));
	REQUIRE(source.at("versions").size() == 2);
	CHECK(f.item("tracks", made.at("tracks").at(0)).at("versions").size() == 1);
}
