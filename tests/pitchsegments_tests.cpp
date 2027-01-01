// SPDX-License-Identifier: GPL-3.0-or-later
// Audio pitch editing (#183, docs/features/pitch-editing.md): the pitch map of dsp::WarpReader, finding a clip's notes,
// moving, quantizing, straightening and resetting them, and how they play, are saved and follow edits of the audio.
#include "engine/analysis/pitch.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/pitchsegments.h"
#include "engine/dsp/warp.h"
#include "engine/engine.h"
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
#include <map>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;
using test::sing;

namespace
{
	constexpr double g_rate = 48000.0;

	// The middle pitch between two times of audio, 0 without one.
	double pitchBetween(const std::vector<float>& audio, double from, double to)
	{
		const engine::analysis::PitchCurve curve = engine::analysis::pitchCurve(audio, g_rate);
		std::vector<double> pitches;
		for (auto i = static_cast<size_t>(from * g_rate / curve.hop); i < static_cast<size_t>(to * g_rate / curve.hop);
			++i)
			if (const double pitch = curve.notes.at(i); pitch != 0.0)
				pitches.push_back(pitch);
		if (pitches.empty())
			return 0.0;
		std::sort(pitches.begin(), pitches.end());
		return pitches[pitches.size() / 2];
	}

	// How far the pitch between two times is from the pitch given, at most.
	double deviation(const std::vector<float>& audio, double from, double to, double pitch)
	{
		const engine::analysis::PitchCurve curve = engine::analysis::pitchCurve(audio, g_rate);
		double most = 0.0;
		for (auto i = static_cast<size_t>(from * g_rate / curve.hop); i < static_cast<size_t>(to * g_rate / curve.hop);
			++i)
			most = std::max(most, std::abs(curve.notes.at(i) - pitch));
		return most;
	}

	// The root mean square of the audio between two times.
	double level(const std::vector<float>& audio, double from, double to)
	{
		const auto begin = static_cast<size_t>(from * g_rate);
		const auto end = static_cast<size_t>(to * g_rate);
		double sum = 0.0;
		for (auto i = begin; i < end; ++i)
			sum += static_cast<double>(audio[i]) * static_cast<double>(audio[i]);
		return std::sqrt(sum / static_cast<double>(end - begin));
	}

	double decibels(double ratio)
	{
		return 20.0 * std::log10(ratio);
	}

	// How steep the waveform is for its level: higher the more its high partials have.
	double brightness(const std::vector<float>& audio, double from, double to)
	{
		const auto begin = static_cast<size_t>(from * g_rate);
		const auto end = static_cast<size_t>(to * g_rate);
		double steps = 0.0;
		for (size_t i = begin + 1; i < end; ++i)
		{
			const double step = static_cast<double>(audio[i]) - static_cast<double>(audio[i - 1]);
			steps += step * step;
		}
		return std::sqrt(steps / static_cast<double>(end - begin - 1)) / level(audio, from, to);
	}

	// A line sung on an audio track from the project start: a pause of 0.1 s, a sharp C, a D right after it, a pause of
	// 0.2 s, a G with vibrato and a pause of 0.1 s.
	struct Fixture
	{
		explicit Fixture(const std::vector<float>& line = sing(
							 {{0.0, 0.1}, {60.3, 0.5}, {62.0, 0.5}, {0.0, 0.2}, {67.0, 0.8, 0.8}, {0.0, 0.1}}))
			: audio(line)
		{
			test::Audio file;
			file.samples = audio;
			test::writeWav(dir.path() / "lead.wav", file);
			call("project.save", {{"path", song()}});
			call("project.set", {{"sampleRate", 48000}});
			track = id(call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 1}}), "track");
			const int64_t media = id(call("media.add", {{"path", (dir.path() / "lead.wav").u8string()}}), "media");
			clip = id(call("clip.add", {{"media", media}}), "clip");
			event =
				id(call("audioEvent.add",
					   {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", audio.size()}}),
					"event");
		}

		std::string song() const { return (dir.path() / "song.dawproject").u8string(); }

		static int64_t id(const Json& result, const char* object) { return result.at(object).at("id").get<int64_t>(); }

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
			INFO(command << ": " << result.value.dump());
			REQUIRE(!result.ok());
			return result.error;
		}

		Json finish(const Json& parameters)
		{
			const Json started = call("clip.detectPitch", parameters);
			return test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		}

		Json detect()
		{
			const Json job = finish({{"event", event}});
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result").at("segments");
		}

		Json segments() { return call("clip.getPitchSegments", {{"clip", clip}}).at("segments"); }

		std::vector<float> render()
		{
			const auto frames = static_cast<int64_t>(audio.size());
			call("audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 6}});
			call("transport.stop");
			call("transport.locate", {{"position", 0}});
			call("transport.play");
			call("audio.render", {{"frames", frames}});
			call("transport.stop");
			return call("audio.capture", {{"start", 0}, {"frames", frames}, {"channel", 0}})
				.at("samples")
				.get<std::vector<float>>();
		}

		test::TempDir dir;
		std::vector<float> audio;
		engine::Engine engine;
		engine::Client client{engine};
		int64_t track = 0;
		int64_t clip = 0;
		int64_t event = 0;
	};
}

TEST_CASE("a warp reader glides through the points of its pitch map without starting over", "[unit]")
{
	const test::TempDir dir;
	const std::vector<float> audio = sing({{60.0, 2.0, 0.8}});
	test::Audio file;
	file.samples = audio;
	test::writeWav(dir.path() / "vibrato.wav", file);
	const auto frames = static_cast<double>(audio.size());
	const engine::analysis::PitchCurve curve = engine::analysis::pitchCurve(audio, g_rate);
	std::vector<engine::dsp::PitchPoint> against;
	against.reserve(curve.notes.size());
	for (size_t i = 0; i < curve.notes.size(); ++i)
		against.push_back(
			{static_cast<double>(i) * curve.hop, curve.notes[i] != 0.0 ? 60.0 - curve.notes[i] : 0.0, i != 0});
	const auto play = [&](size_t block, int64_t from)
	{
		engine::dsp::WarpReader reader(engine::AudioFileReader::open((dir.path() / "vibrato.wav").u8string()),
			{{0.0, 0.0}, {frames, frames}}, {}, against);
		reader.seek(from);
		std::vector<float> output(audio.size() - static_cast<size_t>(from));
		for (size_t done = 0; done < output.size();)
			done += reader.read(output.data() + done, std::min(block, output.size() - done));
		return output;
	};
	const std::vector<float> flat = play(4096, 0);
	CHECK(deviation(audio, 0.2, 1.8, 60.0) > 0.7);
	CHECK(deviation(flat, 0.2, 1.8, 60.0) < 0.15);
	CHECK((play(333, 0) == flat)); // whatever the blocks
	CHECK(deviation(play(4096, 24000), 0.2, 1.3, 60.0) < 0.15);
}

TEST_CASE("pitch edits add to an event's own pitch map", "[unit]")
{
	using Points = std::vector<engine::dsp::PitchPoint>;
	engine::Clip clip;
	const auto segment = [&clip](int64_t start, int64_t end, double shift, double straighten = 0.0)
	{
		engine::ClipPitchSegment added;
		added.start = start;
		added.end = end;
		added.pitch = 60.0;
		added.curve = {0, 100, 0};
		added.shift = shift;
		added.straighten = straighten;
		clip.pitchSegments.push_back(added);
	};
	const std::vector<engine::dsp::WarpPoint> map{{1000.0, 0.0}, {9000.0, 16000.0}}; // from frame 1000, half as fast
	segment(0, 500, 1.0);                                                            // before the event
	segment(500, 2000, 2.0);                                                         // reaches into it
	segment(2000, 3000, 2.0);                                                        // moves alike: no seam
	segment(3000, 4000, 0.0);                                                        // as it is
	segment(5000, 5100, 0.0, 1.0);
	CHECK(engine::withPitchEdits(clip, map, {}) ==
		Points{{-1000.0, 2.0, false}, {4000.0, 0.0, false}, {8000.0, 0.0, false}, {8050.0, -0.5, true},
			{8100.0, -1.0, true}, {8150.0, -0.5, true}, {8200.0, 0.0, false}});
	CHECK(engine::withPitchEdits(clip, map, {{0.0, 12.0}, {2000.0, 0.0}, {8060.0, 1.0}}) ==
		Points{{-1000.0, 2.0, false}, {0.0, 14.0, false}, {2000.0, 2.0, false}, {4000.0, 0.0, false},
			{8000.0, 0.0, false}, {8050.0, -0.5, true}, {8060.0, 0.5, false}, {8100.0, 0.0, true}, {8150.0, 0.5, true},
			{8200.0, 1.0, false}});

	engine::AudioEvent event;
	event.offset = 3000;
	event.length = 2000;
	CHECK(!engine::playsPitchEdits(clip, event));
	event.length = 2001;
	CHECK(engine::playsPitchEdits(clip, event));
}

TEST_CASE("tilt, rotate and a straighten range shape the pitch map", "[unit]")
{
	using Points = std::vector<engine::dsp::PitchPoint>;
	engine::Clip clip;
	engine::ClipPitchSegment segment;
	segment.start = 0;
	segment.end = 1000;
	segment.pitch = 60.0;
	segment.curve = {0, 100, 0};
	clip.pitchSegments.push_back(segment);
	const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {1000.0, 1000.0}};

	clip.pitchSegments[0].tiltStart = 1.0;
	clip.pitchSegments[0].tiltEnd = -1.0;
	CHECK(engine::withPitchEdits(clip, map, {}) ==
		Points{{0.0, 1.0, false}, {250.0, 0.5, true}, {500.0, 0.0, true}, {750.0, -0.5, true}, {1000.0, 0.0, false}});

	// Tilting only the start leaves the curve after the anchor as it was.
	clip.pitchSegments[0].tiltEnd = 0.0;
	CHECK(engine::withPitchEdits(clip, map, {}) ==
		Points{{0.0, 1.0, false}, {250.0, 0.5, true}, {500.0, 0.0, true}, {1000.0, 0.0, false}});

	// Straightening a range takes out only the curve within it.
	clip.pitchSegments[0].tiltStart = 0.0;
	clip.pitchSegments[0].straighten = 1.0;
	clip.pitchSegments[0].straightenFrom = 0.5;
	clip.pitchSegments[0].straightenTo = 1.0;
	CHECK(engine::withPitchEdits(clip, map, {}) ==
		Points{{0.0, 0.0, false}, {500.0, -1.0, true}, {750.0, -0.5, true}, {1000.0, 0.0, false}});
}

TEST_CASE("detecting pitch finds a clip's notes, in the section asked for", "[integration]")
{
	Fixture line;
	CHECK_THAT(line.fails("clip.movePitchSegments", {{"clip", line.clip}, {"semitones", 1}}),
		ContainsSubstring("detect them first"));
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	const std::vector<double> pitches = {60.3, 62.0, 67.0};
	const std::vector<double> starts = {0.1, 0.6, 1.3};
	const std::vector<double> ends = {0.6, 1.1, 2.1};
	for (size_t i = 0; i < 3; ++i)
	{
		INFO(found[i].dump());
		CHECK(found[i].at("pitch").get<double>() == Approx(pitches[i]).margin(0.2));
		CHECK(found[i].at("start").get<double>() / g_rate == Approx(starts[i]).margin(0.03));
		CHECK(found[i].at("end").get<double>() / g_rate == Approx(ends[i]).margin(0.03));
		CHECK(found[i].at("shift") == 0.0);
		CHECK(found[i].at("straighten") == 0.0);
	}
	CHECK(line.segments() == found);

	// One undo step, and nothing that plays differently.
	CHECK(line.call("history.get").at("steps").back().at("action") == "Detect pitch");
	line.call("history.undo");
	CHECK(line.segments().empty());
	line.call("history.redo");

	// Analyzing a section again leaves the edits outside it.
	line.call("clip.movePitchSegments", {{"clip", line.clip}, {"semitones", 2}});
	const Json job = line.finish({{"clip", line.clip}, {"start", 60000}});
	REQUIRE(job.at("state") == "done");
	const Json again = line.segments();
	REQUIRE(again.size() == 3);
	CHECK(again[0].at("shift") != 0.0);
	CHECK(again[1].at("shift") != 0.0);
	CHECK(again[2].at("shift") == 0.0);

	CHECK_THAT(line.fails("clip.detectPitch", {{"clip", line.clip}, {"start", 5000}, {"end", 5000}}),
		ContainsSubstring("start must be before end"));
	CHECK_THAT(line.fails("clip.detectPitch", Json::object()), ContainsSubstring("give a clip"));
	const Json silent = line.finish({{"clip", line.clip}, {"end", 4000}});
	CHECK(silent.at("state") == "failed");
	CHECK_THAT(silent.at("error").get<std::string>(), ContainsSubstring("monophonic"));
	CHECK(line.segments() == again);
}

TEST_CASE("a pitch detection is one job at a time, can be cancelled and never reaches another clip", "[integration]")
{
	Fixture line;
	const Json parameters = {{"event", line.event}};
	Json job = test::whileHeld(line.engine, line.client, "clip.detectPitch", parameters,
		[&](uint64_t id)
		{
			CHECK(line.call("clip.detectPitch", parameters).at("job").at("id") == id);
			line.call("job.cancel", {{"job", id}});
		});
	CHECK(job.at("state") == "cancelled");
	CHECK(line.segments().empty());
	job = test::whileHeld(line.engine, line.client, "clip.detectPitch", parameters,
		[&](uint64_t)
		{
			line.call("event.remove", {{"events", {line.event}}});
			line.call("clip.remove", {{"clip", line.clip}});
		});
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("no clip"));
	line.call("history.undo");
	job = test::whileHeld(line.engine, line.client, "clip.detectPitch", {{"clip", line.clip}},
		[&](uint64_t) { line.call("project.load", {{"path", line.song()}}); });
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("another project"));
}

TEST_CASE("pitch segments move by semitones with the snap mode, and quantize to semitones and scales", "[integration]")
{
	Fixture line;
	line.detect();
	const auto start = [&](size_t index) { return line.segments().at(index).at("start"); };
	const auto plays = [&](size_t index)
	{
		const Json segment = line.segments().at(index);
		return segment.at("pitch").get<double>() + segment.at("shift").get<double>();
	};
	const auto move = [&](double semitones, const char* snap)
	{
		line.call("clip.movePitchSegments",
			{{"event", line.event}, {"segments", {start(0)}}, {"semitones", semitones}, {"snap", snap}});
	};
	move(0.25, "off");
	CHECK(plays(0) == Approx(60.55).margin(0.1));
	move(1.6, "relative");
	CHECK(plays(0) == Approx(62.55).margin(0.1));
	move(-1.0, "absolute");
	CHECK(plays(0) == Approx(62.0).margin(1e-9));
	CHECK(line.segments()[1].at("shift") == 0.0); // not one of segments
	line.call("clip.movePitchSegments",
		{{"clip", line.clip}, {"segments", {start(0), start(0)}}, {"semitones", 1}}); // given twice, moved once
	CHECK(plays(0) == Approx(63.0).margin(1e-9));
	move(-50.0, "off");
	CHECK(line.segments()[0].at("shift") == -24.0);
	line.call("clip.resetPitchSegments", {{"clip", line.clip}});

	const auto quantize = [&](Json more)
	{
		more["clip"] = line.clip;
		line.call("clip.quantizePitchSegments", more);
	};
	const double sung = plays(0);
	quantize({{"amount", 50}});
	CHECK(plays(0) == Approx((sung + 60.0) / 2.0));
	quantize({});
	CHECK(plays(0) == Approx(60.0));
	CHECK(plays(1) == Approx(62.0));
	quantize({{"scale", {{"root", 3}, {"type", "majorPentatonic"}}}}); // E flat, F, G, B flat and C
	CHECK(plays(0) == Approx(60.0));
	CHECK(plays(1) == Approx(63.0));
	CHECK(plays(2) == Approx(67.0));
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"what", "pitch"}});
	quantize({{"scale", {{"root", 1}, {"type", "major"}}}, {"snap", "relative"}}); // D flat major has C
	CHECK(plays(0) == Approx(sung));
	CHECK(std::abs(plays(1) - 62.0) == Approx(1.0).margin(0.1));

	CHECK_THAT(line.fails("clip.movePitchSegments", {{"clip", line.clip}, {"segments", {17}}, {"semitones", 1}}),
		ContainsSubstring("no pitch segment at 17"));
}

TEST_CASE("pitch segments split, glue and delete, recalculating their pitch", "[integration]")
{
	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	const auto start = [&](size_t index) { return line.segments().at(index).at("start").get<int64_t>(); };
	const int64_t firstStart = start(0);
	const int64_t firstEnd = found[0].at("end").get<int64_t>();
	const int64_t at = firstStart + ((firstEnd - firstStart) / 2);

	// Split makes two notes of the selected one, each with the median pitch of its part; the edits stay.
	line.call(
		"clip.movePitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"semitones", 2}, {"snap", "off"}});
	line.call("clip.splitPitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"at", at}});
	Json segments = line.segments();
	REQUIRE(segments.size() == 4);
	CHECK(segments[0].at("start") == firstStart);
	CHECK(segments[0].at("end") == at);
	CHECK(segments[1].at("start") == at);
	CHECK(segments[1].at("end") == firstEnd);
	for (size_t i = 0; i < 2; ++i)
	{
		CHECK(segments[i].at("pitch").get<double>() == Approx(60.3).margin(0.2));
		CHECK(segments[i].at("shift") == 2.0);
		CHECK(!segments[i].at("curve").get<std::string>().empty());
	}
	CHECK(line.call("history.get").at("steps").back().at("action") == "Split pitch");
	line.call("history.undo");
	CHECK(line.segments().size() == 3);
	line.call("history.undo");
	CHECK(line.segments() == found);
	line.call("history.redo");
	line.call("history.redo");

	// Gluing selected segments to the next or the previous joins them, back into the original note here.
	line.call("clip.gluePitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"direction", "next"}});
	segments = line.segments();
	REQUIRE(segments.size() == 3);
	CHECK(segments[0].at("start") == firstStart);
	CHECK(segments[0].at("end") == firstEnd);
	CHECK(segments[0].at("pitch").get<double>() == Approx(60.3).margin(0.2));
	CHECK(segments[0].at("shift") == 2.0);
	CHECK(line.call("history.get").at("steps").back().at("action") == "Glue pitch");
	line.call("history.undo");
	CHECK(line.segments().size() == 4);

	const int64_t secondStart = start(1);
	line.call("clip.gluePitchSegments", {{"clip", line.clip}, {"segments", {secondStart}}, {"direction", "previous"}});
	segments = line.segments();
	REQUIRE(segments.size() == 3);
	CHECK(segments[0].at("start") == firstStart);
	CHECK(segments[0].at("end") == firstEnd);
	CHECK(segments[0].at("pitch").get<double>() == Approx(60.3).margin(0.2));
	line.call("history.undo");
	CHECK(line.segments().size() == 4);

	// Several contiguous selected segments glue into one, spanning the gaps between them.
	const Json beforeAll = line.segments();
	line.call("clip.gluePitchSegments", {{"clip", line.clip}, {"segments", {start(0), start(1), start(2), start(3)}}});
	segments = line.segments();
	REQUIRE(segments.size() == 1);
	CHECK(segments[0].at("start") == firstStart);
	CHECK(segments[0].at("end") == beforeAll[3].at("end"));
	CHECK(segments[0].at("shift") == 2.0);
	line.call("history.undo");
	CHECK(line.segments() == beforeAll);

	// A selection that skips a segment doesn't glue.
	CHECK_THAT(line.fails("clip.gluePitchSegments", {{"clip", line.clip}, {"segments", {start(0), start(2)}}}),
		ContainsSubstring("contiguous"));
	CHECK_THAT(line.fails("clip.gluePitchSegments",
				   {{"clip", line.clip}, {"segments", {firstStart}}, {"direction", "previous"}}),
		ContainsSubstring("no pitch segment before"));
	CHECK_THAT(line.fails("clip.gluePitchSegments", {{"clip", line.clip}, {"segments", {start(3)}}}),
		ContainsSubstring("no pitch segment after"));

	// Splitting needs a frame strictly inside a chosen segment.
	CHECK_THAT(
		line.fails("clip.splitPitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"at", firstStart}}),
		ContainsSubstring("contains frame"));
	CHECK_THAT(
		line.fails("clip.splitPitchSegments", {{"clip", line.clip}, {"segments", {start(2)}}, {"at", firstStart + 1}}),
		ContainsSubstring("contains frame"));

	// Delete takes the selected segments away, or all of them.
	const Json beforeDelete = line.segments();
	line.call("clip.deletePitchSegments", {{"clip", line.clip}, {"segments", {start(1)}}});
	segments = line.segments();
	REQUIRE(segments.size() == 3);
	CHECK(segments[0].at("start") == beforeDelete[0].at("start"));
	CHECK(segments[1].at("start") == beforeDelete[2].at("start"));
	CHECK(line.call("history.get").at("steps").back().at("action") == "Delete pitch");
	line.call("history.undo");
	CHECK(line.segments() == beforeDelete);
	line.call("clip.deletePitchSegments", {{"clip", line.clip}});
	CHECK(line.segments().empty());
	line.call("history.undo");
	CHECK(line.segments() == beforeDelete);
}

TEST_CASE(
	"pitch segment starts and ends move within their neighbours and the clip, recalculating pitch", "[integration]")
{
	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	const int64_t firstStart = found[0].at("start").get<int64_t>();
	const int64_t firstEnd = found[0].at("end").get<int64_t>();
	const int64_t secondStart = found[1].at("start").get<int64_t>();
	const int64_t lastEnd = found[2].at("end").get<int64_t>();
	const auto length = static_cast<int64_t>(line.audio.size());
	const auto resize = [&](Json more)
	{
		more["clip"] = line.clip;
		line.call("clip.resizePitchSegments", more);
	};

	// Trimming the start keeps the end and recalculates the pitch of what is left.
	resize({{"segments", {firstStart}}, {"start", firstStart + 4800}});
	Json segments = line.segments();
	REQUIRE(segments.size() == 3);
	CHECK(segments[0].at("start") == firstStart + 4800);
	CHECK(segments[0].at("end") == firstEnd);
	CHECK(segments[0].at("pitch").get<double>() == Approx(60.3).margin(0.2));
	CHECK(!segments[0].at("curve").get<std::string>().empty());
	CHECK(line.call("history.get").at("steps").back().at("action") == "Resize pitch");
	line.call("history.undo");
	CHECK(line.segments() == found);

	// The end stops at the next segment's start, the start at the previous segment's end.
	const int64_t lastStart = found[2].at("start").get<int64_t>();
	const int64_t secondEnd = found[1].at("end").get<int64_t>();
	resize({{"segments", {secondStart}}, {"end", lastStart + 4800}});
	CHECK(line.segments().at(1).at("end") == lastStart);
	line.call("history.undo");
	resize({{"segments", {lastStart}}, {"start", secondEnd - 4800}});
	CHECK(line.segments().at(2).at("start") == secondEnd);
	line.call("history.undo");

	// And the end stops at the clip's end; the edits stay.
	line.call("clip.movePitchSegments",
		{{"clip", line.clip}, {"segments", {found[2].at("start")}}, {"semitones", -2}, {"snap", "off"}});
	resize({{"segments", {found[2].at("start")}}, {"end", length + 4800}});
	segments = line.segments();
	REQUIRE(segments.size() == 3);
	CHECK(segments[2].at("end") == length);
	CHECK(segments[2].at("shift") == -2.0);
	line.call("history.undo");
	CHECK(line.segments().at(2).at("end") == lastEnd);
	line.call("history.undo");

	CHECK_THAT(line.fails("clip.resizePitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}}),
		ContainsSubstring("start or end"));
	CHECK_THAT(
		line.fails("clip.resizePitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"start", firstEnd}}),
		ContainsSubstring("start must be before end"));
	CHECK_THAT(line.fails("clip.resizePitchSegments",
				   {{"clip", line.clip}, {"segments", {firstStart, secondStart}}, {"start", firstStart + 4800}}),
		ContainsSubstring("one pitch segment"));
}

TEST_CASE("splitting a note divides its tilt, rotation and straighten range so it plays as before", "[integration]")
{
	Fixture line;
	const auto length = static_cast<int64_t>(line.audio.size());
	constexpr int64_t start = 4800;
	constexpr int64_t end = 48000;
	constexpr int64_t splitAt = start + (((end - start) * 3) / 10);
	constexpr double f = 0.3;
	const std::vector<engine::dsp::WarpPoint> unwarped{
		{0.0, 0.0}, {static_cast<double>(length), static_cast<double>(length)}};
	const auto set = [&](Json edits)
	{
		edits["start"] = start;
		edits["end"] = end;
		edits["pitch"] = 60.0;
		edits["curve"] = "0";
		line.call("clip.setPitchSegments", {{"clip", line.clip}, {"segments", {edits}}});
	};
	const auto pitchMap = [&]
	{
		engine::Clip clip;
		clip.pitchSegments = engine::pitchSegmentsFromJson(line.segments(), length);
		return engine::withPitchEdits(clip, unwarped, {});
	};
	const auto awayFromSplit = [](std::vector<engine::dsp::PitchPoint> points)
	{
		points.erase(std::remove_if(points.begin(), points.end(), [](const engine::dsp::PitchPoint& point)
						 { return std::abs(point.target - static_cast<double>(splitAt)) < 0.5; }),
			points.end());
		return points;
	};
	const auto sameMap =
		[](const std::vector<engine::dsp::PitchPoint>& after, const std::vector<engine::dsp::PitchPoint>& before)
	{
		REQUIRE(after.size() == before.size());
		for (size_t i = 0; i < after.size(); ++i)
		{
			CHECK(after[i].target == Approx(before[i].target).margin(1e-6));
			CHECK(after[i].semitones == Approx(before[i].semitones).margin(1e-9));
			CHECK(after[i].glide == before[i].glide);
		}
	};

	// Tilting either side of the anchor, the note's pitch map stays the same away from the split itself.
	for (const double anchor : {0.5, 0.2})
	{
		set({{"anchor", anchor}, {"tiltStart", 2.0}, {"tiltEnd", -1.5}});
		const std::vector<engine::dsp::PitchPoint> before = pitchMap();
		line.call("clip.splitPitchSegments", {{"clip", line.clip}, {"segments", {start}}, {"at", splitAt}});
		sameMap(awayFromSplit(pitchMap()), awayFromSplit(before));
	}

	// The straighten range covers the same part of each half; a half it does not reach is not straightened. Without
	// a tilt the anchor stays as it was.
	const auto splitRange = [&](double from, double to)
	{
		set({{"anchor", 0.25}, {"straighten", 0.5}, {"straightenFrom", from}, {"straightenTo", to}});
		line.call("clip.splitPitchSegments", {{"clip", line.clip}, {"segments", {start}}, {"at", splitAt}});
		const Json segments = line.segments();
		REQUIRE(segments.size() == 2);
		for (const Json& half : segments)
		{
			CHECK(half.at("anchor") == 0.25);
			CHECK(half.at("shift") == 0.0);
		}
		return segments;
	};
	Json halves = splitRange(0.25, 0.75);
	CHECK(halves[0].at("straighten") == 0.5);
	CHECK(halves[0].at("straightenFrom").get<double>() == Approx(0.25 / f));
	CHECK(halves[0].at("straightenTo") == 1.0);
	CHECK(halves[1].at("straighten") == 0.5);
	CHECK(halves[1].at("straightenFrom") == 0.0);
	CHECK(halves[1].at("straightenTo").get<double>() == Approx((0.75 - f) / (1.0 - f)));
	halves = splitRange(0.5, 0.75);
	CHECK(halves[0].at("straighten") == 0.0);
	CHECK(halves[0].at("straightenFrom") == 0.0);
	CHECK(halves[0].at("straightenTo") == 1.0);
	CHECK(halves[1].at("straighten") == 0.5);
	CHECK(halves[1].at("straightenFrom").get<double>() == Approx((0.5 - f) / (1.0 - f)));
	CHECK(halves[1].at("straightenTo").get<double>() == Approx((0.75 - f) / (1.0 - f)));
	halves = splitRange(0.0, 0.2);
	CHECK(halves[0].at("straighten") == 0.5);
	CHECK(halves[0].at("straightenFrom") == 0.0);
	CHECK(halves[0].at("straightenTo").get<double>() == Approx(0.2 / f));
	CHECK(halves[1].at("straighten") == 0.0);
	CHECK(halves[1].at("straightenFrom") == 0.0);
	CHECK(halves[1].at("straightenTo") == 1.0);

	// A split that would push a half's shift past what the stretcher reaches clamps it, so the halves survive saving
	// and loading.
	set({{"shift", 20.0}, {"tiltStart", 12.0}, {"anchor", 0.5}});
	line.call(
		"clip.splitPitchSegments", {{"clip", line.clip}, {"segments", {start}}, {"at", start + ((end - start) / 5)}});
	line.call("project.save", {{"path", line.song()}});
	line.call("project.load", {{"path", line.song()}});
	const Json kept = line.segments();
	REQUIRE(kept.size() == 2);
	CHECK(kept[0].at("shift") == 24.0);
	CHECK(kept[1].at("shift") == 20.0);
}

TEST_CASE("pitch is recalculated from the stored curves across notes, not from the audio", "[integration]")
{
	const auto curveValues = [](const Json& segment)
	{
		const std::string text = segment.at("curve").get<std::string>();
		return text.empty() ? size_t{0} : static_cast<size_t>(std::count(text.begin(), text.end(), ' ')) + 1;
	};
	const auto expectedValues = [](int64_t length)
	{
		const auto steps = static_cast<size_t>(std::max(1L, std::lround(static_cast<double>(length) / g_rate / 0.01)));
		return steps + 1;
	};

	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	const int64_t cStart = found[0].at("start").get<int64_t>();
	const int64_t boundary = found[0].at("end").get<int64_t>();
	REQUIRE(found[1].at("start") == boundary);
	const int64_t dEnd = found[1].at("end").get<int64_t>();

	// Gluing the C and the D makes one note whose pitch is the median across both and whose curve spans both.
	line.call("clip.gluePitchSegments", {{"clip", line.clip}, {"segments", {cStart}}});
	Json segments = line.segments();
	REQUIRE(segments.size() == 2);
	CHECK(segments[0].at("start") == cStart);
	CHECK(segments[0].at("end") == dEnd);
	CHECK(segments[0].at("pitch").get<double>() == Approx(61.19).margin(0.1));
	CHECK(curveValues(segments[0]) == expectedValues(dEnd - cStart));

	// Splitting them where they meet gives the two notes their own pitches back.
	line.call("clip.splitPitchSegments", {{"clip", line.clip}, {"segments", {cStart}}, {"at", boundary}});
	segments = line.segments();
	REQUIRE(segments.size() == 3);
	CHECK(segments[0].at("start") == cStart);
	CHECK(segments[0].at("end") == boundary);
	CHECK(segments[1].at("start") == boundary);
	CHECK(segments[1].at("end") == dEnd);
	CHECK(segments[0].at("pitch").get<double>() == Approx(60.3).margin(0.2));
	CHECK(segments[1].at("pitch").get<double>() == Approx(62.0).margin(0.2));
	CHECK(curveValues(segments[0]) == expectedValues(boundary - cStart));
	CHECK(curveValues(segments[1]) == expectedValues(dEnd - boundary));

	// Gluing them again and moving the start into the D gives the pitch of the D.
	line.call("clip.gluePitchSegments", {{"clip", line.clip}, {"segments", {cStart}}});
	const int64_t intoD = boundary + ((dEnd - boundary) / 2);
	line.call("clip.resizePitchSegments", {{"clip", line.clip}, {"segments", {cStart}}, {"start", intoD}});
	segments = line.segments();
	REQUIRE(segments.size() == 2);
	CHECK(segments[0].at("start") == intoD);
	CHECK(segments[0].at("end") == dEnd);
	CHECK(segments[0].at("pitch").get<double>() == Approx(62.0).margin(0.2));
	CHECK(curveValues(segments[0]) == expectedValues(dEnd - intoD));

	// When the two have different edits, gluing keeps the first's.
	Fixture edited;
	const Json notes = edited.detect();
	REQUIRE(notes.size() == 3);
	const int64_t first = notes[0].at("start").get<int64_t>();
	const int64_t second = notes[1].at("start").get<int64_t>();
	edited.call(
		"clip.movePitchSegments", {{"clip", edited.clip}, {"segments", {second}}, {"semitones", -3}, {"snap", "off"}});
	edited.call("clip.straightenPitchSegments", {{"clip", edited.clip}, {"segments", {second}}, {"amount", 50}});
	edited.call(
		"clip.movePitchSegments", {{"clip", edited.clip}, {"segments", {first}}, {"semitones", 2}, {"snap", "off"}});
	edited.call("clip.straightenPitchSegments", {{"clip", edited.clip}, {"segments", {first}}, {"amount", 25}});
	edited.call("clip.gluePitchSegments", {{"clip", edited.clip}, {"segments", {first}}});
	const Json merged = edited.segments();
	REQUIRE(merged.size() == 2);
	CHECK(merged[0].at("shift") == 2.0);
	CHECK(merged[0].at("straighten") == 0.25);
}

TEST_CASE("pitch curves tilt and rotate around an anchor, and straighten a range", "[integration]")
{
	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	CHECK(found[0].at("tiltStart") == 0.0);
	CHECK(found[0].at("tiltEnd") == 0.0);
	CHECK(found[0].at("anchor") == 0.5);
	CHECK(found[0].at("straightenFrom") == 0.0);
	CHECK(found[0].at("straightenTo") == 1.0);
	const auto firstStart = found[0].at("start").get<int64_t>();
	const auto secondStart = found[1].at("start").get<int64_t>();
	const auto segment = [&](size_t index) { return line.segments().at(index); };

	// The anchor moves along the segment and resets to its center without one.
	line.call("clip.setPitchSegmentAnchor", {{"clip", line.clip}, {"segments", {secondStart}}, {"anchor", 0.25}});
	CHECK(segment(1).at("anchor") == 0.25);
	CHECK(segment(0).at("anchor") == 0.5);
	CHECK_THAT(
		line.fails("clip.setPitchSegmentAnchor", {{"clip", line.clip}, {"segments", {secondStart}}, {"anchor", 1.5}}),
		ContainsSubstring("at most 1"));
	line.call("clip.setPitchSegmentAnchor", {{"clip", line.clip}, {"segments", {secondStart}}});
	CHECK(segment(1).at("anchor") == 0.5);

	// Tilt raises or lowers one end of the curve; rotate turns it around the anchor.
	line.call("clip.tiltPitchSegments",
		{{"clip", line.clip}, {"segments", {firstStart}}, {"edge", "start"}, {"semitones", 1.5}});
	CHECK(segment(0).at("tiltStart") == 1.5);
	CHECK(segment(0).at("tiltEnd") == 0.0);
	line.call("clip.tiltPitchSegments",
		{{"clip", line.clip}, {"segments", {firstStart}}, {"edge", "end"}, {"semitones", -0.5}});
	CHECK(segment(0).at("tiltEnd") == -0.5);
	line.call("clip.rotatePitchSegments",
		{{"clip", line.clip}, {"segments", {firstStart}}, {"edge", "start"}, {"semitones", 1.0}});
	CHECK(segment(0).at("tiltStart").get<double>() == Approx(2.5));
	CHECK(segment(0).at("tiltEnd").get<double>() == Approx(-1.5));
	CHECK(line.call("history.get").at("steps").back().at("action") == "Rotate pitch");
	line.call("clip.setPitchSegmentAnchor", {{"clip", line.clip}, {"segments", {firstStart}}, {"anchor", 0.25}});
	line.call("clip.rotatePitchSegments",
		{{"clip", line.clip}, {"segments", {firstStart}}, {"edge", "end"}, {"semitones", 0.75}});
	CHECK(segment(0).at("tiltStart").get<double>() == Approx(2.25));
	CHECK(segment(0).at("tiltEnd").get<double>() == Approx(-0.75));
	line.call("clip.setPitchSegmentAnchor", {{"clip", line.clip}, {"segments", {firstStart}}, {"anchor", 0.0}});
	CHECK_THAT(line.fails("clip.rotatePitchSegments",
				   {{"clip", line.clip}, {"segments", {firstStart}}, {"edge", "start"}, {"semitones", 1.0}}),
		ContainsSubstring("anchor is at the start"));

	// Straightening can be limited to a range of the curve, and resetting the curve takes tilt and rotation back.
	line.call("clip.movePitchSegments",
		{{"clip", line.clip}, {"segments", {firstStart}}, {"semitones", 2.0}, {"snap", "off"}});
	line.call("clip.straightenPitchSegments",
		{{"clip", line.clip}, {"segments", {firstStart}}, {"amount", 50}, {"from", 0.25}, {"to", 0.75}});
	CHECK(segment(0).at("straighten") == 0.5);
	CHECK(segment(0).at("straightenFrom") == 0.25);
	CHECK(segment(0).at("straightenTo") == 0.75);
	CHECK_THAT(line.fails("clip.straightenPitchSegments",
				   {{"clip", line.clip}, {"segments", {firstStart}}, {"amount", 50}, {"from", 0.75}, {"to", 0.25}}),
		ContainsSubstring("from not after to"));
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"what", "curve"}});
	CHECK(segment(0).at("straighten") == 0.0);
	CHECK(segment(0).at("tiltStart") == 0.0);
	CHECK(segment(0).at("tiltEnd") == 0.0);
	CHECK(segment(0).at("straightenFrom") == 0.0);
	CHECK(segment(0).at("straightenTo") == 1.0);
	CHECK(segment(0).at("shift") == 2.0);
	CHECK(segment(0).at("anchor") == 0.0);

	// A tilted note plays higher at its start and lower at its end.
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"what", "all"}});
	line.call("clip.setPitchSegmentAnchor", {{"clip", line.clip}, {"segments", {firstStart}}, {"anchor", 0.5}});
	line.call("clip.tiltPitchSegments",
		{{"clip", line.clip}, {"segments", {firstStart}}, {"edge", "start"}, {"semitones", 1.0}});
	line.call("clip.tiltPitchSegments",
		{{"clip", line.clip}, {"segments", {firstStart}}, {"edge", "end"}, {"semitones", -1.0}});
	const std::vector<float> played = line.render();
	CHECK(pitchBetween(played, 0.15, 0.25) == Approx(60.9).margin(0.2));
	CHECK(pitchBetween(played, 0.45, 0.55) == Approx(59.7).margin(0.2));
}

TEST_CASE("pitch segments warp in time through the clip's warp markers and reset", "[integration]")
{
	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	const auto firstStart = found[0].at("start").get<int64_t>();
	const auto secondStart = found[1].at("start").get<int64_t>();
	const auto secondEnd = found[1].at("end").get<int64_t>();
	const auto thirdStart = found[2].at("start").get<int64_t>();
	const auto thirdEnd = found[2].at("end").get<int64_t>();
	const auto markers = [&line]
	{
		const Json project = line.call("project.get");
		for (const Json& clip : project.at("clips"))
			if (clip.at("id") == line.clip)
				return clip.at("warp").at("markers");
		return Json::array();
	};
	const auto warp = [&](int64_t start, const char* edge, int64_t frames)
	{
		line.call(
			"clip.warpPitchSegments", {{"clip", line.clip}, {"segments", {start}}, {"edge", edge}, {"frames", frames}});
	};

	// Warping a start anchors the previous segment's start and the segment's own end.
	warp(secondStart, "start", 4800);
	CHECK(line.segments() == found);
	CHECK(line.call("history.get").at("steps").back().at("action") == "Warp pitch");
	Json warpMarkers = markers();
	REQUIRE(warpMarkers.size() == 3);
	CHECK(warpMarkers[0] == Json{{"position", firstStart}, {"target", firstStart}});
	CHECK(warpMarkers[1] == Json{{"position", secondStart}, {"target", secondStart + 4800}});
	CHECK(warpMarkers[2] == Json{{"position", secondEnd}, {"target", secondEnd}});
	const std::vector<float> played = line.render();
	CHECK(pitchBetween(played, 0.3, 0.5) == Approx(60.3).margin(0.1));
	CHECK(pitchBetween(played, 0.62, 0.68) == Approx(60.3).margin(0.1));
	CHECK(pitchBetween(played, 0.75, 0.95) == Approx(62.0).margin(0.1));

	// One undo step takes the warp back.
	line.call("history.undo");
	CHECK(markers().empty());
	line.call("history.redo");
	line.call("history.undo");

	// Resetting a segment without a warp change of its own leaves the anchor and the markers as they are.
	warp(secondStart, "start", 4800);
	const Json anchored = markers();
	REQUIRE(anchored.size() == 3);
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {thirdStart}}, {"what", "warp"}});
	CHECK(markers() == anchored);
	CHECK(markers()[0] == Json{{"position", firstStart}, {"target", firstStart}});
	// Reset with all (the default, which the sample editor's Reset button sends) takes the warp changes too.
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {secondStart}}});
	CHECK(markers().empty());

	// Warping an end anchors the segment's start and the next segment's end.
	warp(secondStart, "end", 4800);
	warpMarkers = markers();
	REQUIRE(warpMarkers.size() == 3);
	CHECK(warpMarkers[0] == Json{{"position", secondStart}, {"target", secondStart}});
	CHECK(warpMarkers[1] == Json{{"position", secondEnd}, {"target", secondEnd + 4800}});
	CHECK(warpMarkers[2] == Json{{"position", thirdEnd}, {"target", thirdEnd}});
	// Resetting a segment whose end is the anchor left at the third note's end leaves the markers as they are.
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {thirdStart}}, {"what", "warp"}});
	CHECK(markers() == warpMarkers);
	CHECK(markers()[2] == Json{{"position", thirdEnd}, {"target", thirdEnd}});
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {secondStart}}, {"what", "warp"}});
	CHECK(markers().empty());

	// Resetting one segment's warp changes leaves the warp changes of another.
	warp(secondStart, "start", 4800);
	warp(thirdStart, "start", 4800);
	warpMarkers = markers();
	REQUIRE(warpMarkers.size() == 5);
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {thirdStart}}, {"what", "warp"}});
	warpMarkers = markers();
	REQUIRE(warpMarkers.size() == 3);
	CHECK(warpMarkers[1] == Json{{"position", secondStart}, {"target", secondStart + 4800}});
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {secondStart}}, {"what", "warp"}});
	CHECK(markers().empty());

	// A shared boundary belongs to both segments: resetting the first half of a split note takes back the warp of its
	// end.
	const int64_t splitAt = firstStart + ((secondStart - firstStart) / 2);
	line.call("clip.splitPitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"at", splitAt}});
	warp(firstStart, "end", 2400);
	REQUIRE(!markers().empty());
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {firstStart}}, {"what", "warp"}});
	CHECK(markers().empty());

	// Only one segment warps at a time, not one at the clip's edge, and not beyond the clip.
	CHECK_THAT(line.fails("clip.warpPitchSegments",
				   {{"clip", line.clip}, {"segments", {firstStart, secondStart}}, {"edge", "start"}, {"frames", 100}}),
		ContainsSubstring("one pitch segment"));
	CHECK_THAT(line.fails("clip.warpPitchSegments",
				   {{"clip", line.clip}, {"segments", {secondStart}}, {"edge", "start"}, {"frames", 10000000}}),
		ContainsSubstring("within the clip"));
	CHECK_THAT(line.fails("clip.warpPitchSegments",
				   {{"clip", line.clip}, {"segments", {secondStart}}, {"edge", "start"}, {"frames", -10000000}}),
		ContainsSubstring("within the clip"));
	line.call("clip.setPitchSegments",
		{{"clip", line.clip}, {"segments", {Json{{"start", 0}, {"end", 1000}, {"pitch", 60}}}}});
	CHECK_THAT(line.fails("clip.warpPitchSegments",
				   {{"clip", line.clip}, {"segments", {0}}, {"edge", "start"}, {"frames", 100}}),
		ContainsSubstring("clip's edge"));
}

TEST_CASE("pitch edits play in tune and in time, the same on any number of threads", "[integration]")
{
	Fixture line;
	const std::vector<float> before = line.render();
	line.detect();
	CHECK((line.render() == before)); // segments that aren't edited play the audio as it is
	const Json found = line.segments();
	line.call("clip.movePitchSegments", {{"clip", line.clip}, {"segments", {found[0].at("start")}}, {"semitones", 4}});
	line.call("clip.quantizePitchSegments", {{"clip", line.clip}, {"segments", {found[1].at("start")}}});
	line.call(
		"clip.straightenPitchSegments", {{"clip", line.clip}, {"segments", {found[2].at("start")}}, {"amount", 100}});
	const std::vector<float> played = line.render();
	CHECK(pitchBetween(played, 0.2, 0.5) == Approx(64.0).margin(0.05));
	CHECK(pitchBetween(played, 0.7, 1.0) == Approx(62.0).margin(0.05));
	CHECK(deviation(before, 1.4, 2.0, 67.0) > 0.7);
	CHECK(deviation(played, 1.4, 2.0, found[2].at("pitch").get<double>()) < 0.2);
	// The notes stay where they are: the pauses stay silent, up to the notes.
	const auto loudest = [&](double from, double to)
	{
		float most = 0.0F;
		for (auto i = static_cast<size_t>(from * g_rate); i < static_cast<size_t>(to * g_rate); ++i)
			most = std::max(most, std::abs(played[i]));
		return most;
	};
	CHECK(loudest(0.0, 0.07) < 0.01F);
	CHECK(loudest(0.12, 0.14) > 0.2F);
	CHECK(loudest(1.05, 1.09) > 0.2F);
	CHECK(loudest(1.13, 1.27) < 0.01F);
	CHECK(loudest(1.32, 1.34) > 0.2F);

	for (const int threads : {1, 2, 8})
	{
		line.call("audio.setProcessing", {{"threads", threads}});
		CHECK((line.render() == played));
	}

	// The event's own transposition adds.
	line.call("audioEvent.set", {{"event", line.event}, {"transpose", 12}});
	CHECK(pitchBetween(line.render(), 0.2, 0.5) == Approx(76.0).margin(0.05));
	line.call("history.undo");

	// Flattened, it plays exactly as before, of a clip without segments.
	line.call("event.flatten", {{"events", {line.event}}});
	CHECK((line.render() == played));
	CHECK(line.call("clip.getPitchSegments", {{"event", line.event}}).at("segments").empty());
	line.call("history.undo");
	line.call("clip.resetPitchSegments", {{"clip", line.clip}});
	CHECK((line.render() == before));

	// Another event of the clip that has no edited note, here from the pause before the G on, plays as it was.
	constexpr size_t pause = 57600;
	line.call("audioEvent.set", {{"event", line.event}, {"length", pause}});
	line.call("audioEvent.add",
		{{"track", line.track}, {"clip", line.clip}, {"position", pause}, {"offset", pause},
			{"length", line.audio.size() - pause}});
	const std::vector<float> split = line.render();
	line.call("clip.movePitchSegments", {{"clip", line.clip}, {"segments", {found[0].at("start")}}, {"semitones", 4}});
	const std::vector<float> moved = line.render();
	CHECK((moved != split));
	CHECK(std::equal(split.begin() + pause, split.end(), moved.begin() + pause));
}

TEST_CASE("pitch edits play through a clip's warp", "[integration]")
{
	Fixture line(sing({{0.0, 0.1}, {60.0, 0.6}, {0.0, 0.2}, {67.0, 0.6}, {0.0, 0.1}}));
	const Json found = line.detect();
	REQUIRE(found.size() == 2);
	line.call("clip.movePitchSegments", {{"clip", line.clip}, {"segments", {found[1].at("start")}}, {"semitones", -3}});
	// The pause between the notes plays three times as long.
	line.call("clip.addWarpMarker", {{"clip", line.clip}, {"position", 33600}, {"target", 33600}});
	line.call("clip.addWarpMarker", {{"clip", line.clip}, {"position", 43200}, {"target", 52800}});
	const std::vector<float> played = line.render();
	CHECK(pitchBetween(played, 0.2, 0.6) == Approx(60.0).margin(0.05));
	CHECK(pitchBetween(played, 1.2, 1.4) == Approx(64.0).margin(0.05));
}

TEST_CASE("pitch segments are saved and follow edits of the audio", "[integration]")
{
	Fixture line;
	line.detect();
	line.call("clip.quantizePitchSegments", {{"clip", line.clip}});
	line.call("clip.straightenPitchSegments", {{"clip", line.clip}, {"amount", 40}, {"from", 0.25}, {"to", 0.75}});
	line.call("clip.setPitchSegmentAnchor", {{"clip", line.clip}, {"anchor", 0.25}});
	line.call("clip.tiltPitchSegments", {{"clip", line.clip}, {"edge", "start"}, {"semitones", 0.5}});
	line.call("clip.rotatePitchSegments", {{"clip", line.clip}, {"edge", "end"}, {"semitones", 0.25}});
	const Json edited = line.segments();
	line.call("project.save", {{"path", line.song()}});
	line.call("project.load", {{"path", line.song()}});
	CHECK(line.segments() == edited);

	// Silence inserted in the first pause moves the notes after it.
	const Json started = line.call(
		"sampleEditor.process", {{"event", line.event}, {"operation", "insertSilence"}, {"start", 0}, {"end", 2400}});
	const Json job = test::waitForJob(line.client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json moved = line.call("clip.getPitchSegments", {{"event", line.event}}).at("segments");
	REQUIRE(moved.size() == 3);
	for (size_t i = 0; i < 3; ++i)
	{
		CHECK(moved[i].at("start").get<int64_t>() == edited[i].at("start").get<int64_t>() + 2400);
		CHECK(moved[i].at("end").get<int64_t>() == edited[i].at("end").get<int64_t>() + 2400);
		CHECK(moved[i].at("shift") == edited[i].at("shift"));
	}
}

TEST_CASE("pitch segments shift formants, change volume and mute, and reset them", "[integration]")
{
	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	for (const Json& segment : found)
	{
		CHECK(segment.at("formant") == 0.0);
		CHECK(segment.at("volume") == 0.0);
		CHECK(segment.at("muted") == false);
	}
	const int64_t first = found[0].at("start").get<int64_t>();
	const int64_t second = found[1].at("start").get<int64_t>();

	line.call("clip.setPitchSegmentFormant", {{"clip", line.clip}, {"segments", {first}}, {"percent", 50}});
	line.call("clip.setPitchSegmentVolume", {{"clip", line.clip}, {"segments", {first}}, {"volume", -6}});
	line.call("clip.setPitchSegmentMute", {{"clip", line.clip}, {"segments", {second}}, {"muted", true}});
	Json segments = line.segments();
	CHECK(segments[0].at("formant") == 50.0);
	CHECK(segments[0].at("volume") == -6.0);
	CHECK(segments[0].at("muted") == false);
	CHECK(segments[1].at("formant") == 0.0);
	CHECK(segments[1].at("volume") == 0.0);
	CHECK(segments[1].at("muted") == true);
	CHECK(segments[2].at("muted") == false);

	// Each reset takes back only its own changes.
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {first}}, {"what", "formant"}});
	segments = line.segments();
	CHECK(segments[0].at("formant") == 0.0);
	CHECK(segments[0].at("volume") == -6.0);
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {second}}, {"what", "volume"}});
	segments = line.segments();
	CHECK(segments[0].at("volume") == -6.0);
	CHECK(segments[1].at("muted") == false);
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"what", "all"}});
	segments = line.segments();
	for (const Json& segment : segments)
	{
		CHECK(segment.at("formant") == 0.0);
		CHECK(segment.at("volume") == 0.0);
		CHECK(segment.at("muted") == false);
	}

	// Values out of range are refused, from commands and from segments from elsewhere.
	CHECK_THAT(line.fails("clip.setPitchSegmentFormant", {{"clip", line.clip}, {"percent", 101}}),
		ContainsSubstring("percent"));
	CHECK_THAT(
		line.fails("clip.setPitchSegmentVolume", {{"clip", line.clip}, {"volume", 25}}), ContainsSubstring("volume"));
	const Json good = {{"start", 100}, {"end", 200}, {"pitch", 60}};
	for (const auto& [key, value] :
		std::vector<std::pair<const char*, Json>>{{"formant", 101}, {"formant", -101}, {"volume", 25}, {"volume", -25}})
	{
		Json bad = good;
		bad[key] = value;
		CHECK_THAT(line.fails("clip.setPitchSegments", {{"clip", line.clip}, {"segments", {bad}}}),
			ContainsSubstring("values in range"));
	}
	line.call("clip.setPitchSegments", {{"clip", line.clip}, {"segments", {good}}});
	line.call("clip.setPitchSegmentFormant", {{"clip", line.clip}, {"percent", -25}});
	line.call("clip.setPitchSegmentVolume", {{"clip", line.clip}, {"volume", 12}});
	line.call("clip.setPitchSegmentMute", {{"clip", line.clip}, {"muted", true}});
	const Json edited = line.segments();
	line.call("project.save", {{"path", line.song()}});
	line.call("project.load", {{"path", line.song()}});
	CHECK(line.segments() == edited);
	line.call("clip.setPitchBypass", {{"clip", line.clip}, {"bypass", true}});
	line.call("project.save", {{"path", line.song()}});
	line.call("project.load", {{"path", line.song()}});
	bool bypass = false;
	const Json project = line.call("project.get");
	for (const Json& clip : project.at("clips"))
		if (clip.at("id") == line.clip)
			bypass = clip.value("pitchBypass", false);
	CHECK(bypass);
}

TEST_CASE("formant shift, volume and mute play on a clip, and bypass plays it as before", "[integration]")
{
	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	const int64_t first = found[0].at("start").get<int64_t>();
	const int64_t second = found[1].at("start").get<int64_t>();
	const int64_t third = found[2].at("start").get<int64_t>();
	const std::vector<float> before = line.render();

	// Shifting the formants up raises the upper partials and leaves the pitch alone; down lowers them.
	const double plain = brightness(before, 0.2, 0.45);
	line.call("clip.setPitchSegmentFormant", {{"clip", line.clip}, {"segments", {first}}, {"percent", 100}});
	const std::vector<float> shifted = line.render();
	CHECK(brightness(shifted, 0.2, 0.45) > plain * 1.05);
	CHECK(pitchBetween(shifted, 0.2, 0.45) == Approx(found[0].at("pitch").get<double>()).margin(0.1));
	line.call("clip.setPitchSegmentFormant", {{"clip", line.clip}, {"segments", {first}}, {"percent", -100}});
	const std::vector<float> lowered = line.render();
	CHECK(brightness(lowered, 0.2, 0.45) < plain * 0.95);
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"segments", {first}}, {"what", "formant"}});
	CHECK((line.render() == before));

	// Volume raises and lowers a note's level and leaves its pitch alone.
	line.call("clip.setPitchSegmentVolume", {{"clip", line.clip}, {"segments", {first}}, {"volume", -6}});
	line.call("clip.setPitchSegmentVolume", {{"clip", line.clip}, {"segments", {second}}, {"volume", 6}});
	line.call("clip.setPitchSegmentMute", {{"clip", line.clip}, {"segments", {third}}, {"muted", true}});
	const std::vector<float> played = line.render();
	CHECK(decibels(level(played, 0.2, 0.45) / level(before, 0.2, 0.45)) == Approx(-6.0).margin(1.5));
	CHECK(decibels(level(played, 0.7, 1.0) / level(before, 0.7, 1.0)) == Approx(6.0).margin(1.5));
	CHECK(level(played, 1.45, 1.95) < level(before, 1.45, 1.95) * 0.01);
	CHECK(pitchBetween(played, 0.2, 0.45) == Approx(found[0].at("pitch").get<double>()).margin(0.1));

	// Bypassing plays the clip as its audio is, and turning it off brings the changes back.
	line.call("clip.setPitchBypass", {{"clip", line.clip}, {"bypass", true}});
	CHECK((line.render() == before));
	line.call("clip.setPitchBypass", {{"clip", line.clip}, {"bypass", false}});
	CHECK((line.render() == played));

	// Reset Volume Changes takes volumes and mutes back, so the clip plays as it was.
	line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"what", "volume"}});
	CHECK((line.render() == before));
}

TEST_CASE("formant shifts start and end at rounded boundaries of a warped clip", "[integration]")
{
	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	// Move the boundaries to known frames, then warp the clip so that their target frames fall above and below a
	// half: segment 0 starts above and ends below, segment 2 starts and ends below.
	line.call(
		"clip.resizePitchSegments", {{"clip", line.clip}, {"segments", {found[1].at("start")}}, {"start", 40000}});
	line.call("clip.resizePitchSegments",
		{{"clip", line.clip}, {"segments", {found[0].at("start")}}, {"start", 9600}, {"end", 28800}});
	line.call("clip.resizePitchSegments",
		{{"clip", line.clip}, {"segments", {found[2].at("start")}}, {"start", 62400}, {"end", 80000}});
	line.call("clip.addWarpMarker", {{"clip", line.clip}, {"position", 48000}, {"target", 15999}});
	const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {48000.0, 15999.0}, {105600.0, 105600.0}};
	const auto fraction = [](double target) { return target - std::floor(target); };
	REQUIRE(fraction(engine::dsp::warpTarget(map, 9600.0)) > 0.5);  // above a half
	REQUIRE(fraction(engine::dsp::warpTarget(map, 28800.0)) < 0.5); // below a half
	REQUIRE(fraction(engine::dsp::warpTarget(map, 62400.0)) < 0.5); // below a half
	REQUIRE(fraction(engine::dsp::warpTarget(map, 80000.0)) < 0.5); // below a half

	// The warped clip as it plays without formant shifts: each boundary's shifts stay inside its segment only.
	const std::vector<float> before = line.render();
	line.call("clip.setPitchSegmentFormant", {{"clip", line.clip}, {"segments", {9600}}, {"percent", 100}});
	line.call("clip.setPitchSegmentFormant", {{"clip", line.clip}, {"segments", {62400}}, {"percent", 100}});
	const std::vector<float> shifted = line.render();
	const auto near = [&](double from, double to)
	{
		const double plain = brightness(before, from, to);
		return std::abs((brightness(shifted, from, to) / plain) - 1.0);
	};
	CHECK(brightness(shifted, 0.10, 0.18) > brightness(before, 0.10, 0.18) * 1.05);
	CHECK(near(0.22, 0.32) < 0.05);
	CHECK(brightness(shifted, 0.90, 1.25) > brightness(before, 0.90, 1.25) * 1.05);
	CHECK(near(1.45, 1.85) < 0.05);
}

TEST_CASE("Extract MIDI makes a MIDI part from a clip's pitch segments, curves and volume", "[integration]")
{
	const auto partOf = [](const Json& project, int64_t id)
	{
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == id)
				return part;
		return Json();
	};
	const auto notesByPitch = [](const Json& part)
	{
		std::multimap<int, Json> notes;
		for (const Json& note : part.at("notes"))
			notes.emplace(note.at("pitch").get<int>(), note);
		return notes;
	};

	Fixture line;
	const Json found = line.detect();
	REQUIRE(found.size() == 3);
	const Json made = line.call("clip.extractMidi", {{"event", line.event}});
	const int64_t track = made.at("track").get<int64_t>();
	const int64_t partId = made.at("part").get<int64_t>();
	Json project = line.call("project.get");
	Json part = partOf(project, partId);
	REQUIRE(!part.is_null());
	CHECK(part.at("fromPitchSegments") == true);
	REQUIRE(part.at("notes").size() == 3);
	std::vector<int> pitches;
	for (const Json& note : part.at("notes"))
	{
		pitches.push_back(note.at("pitch").get<int>());
		CHECK(note.at("length").get<int64_t>() > 0);
		CHECK(note.at("velocity").get<double>() == Approx(100.0 / 127.0).margin(0.005));
	}
	std::sort(pitches.begin(), pitches.end());
	CHECK(pitches == std::vector<int>{60, 62, 67});
	bool midiTrack = false;
	for (const Json& each : project.at("tracks"))
		if (each.at("id") == track)
			midiTrack = each.at("type") == "midi";
	CHECK(midiTrack);

	// Static pitch bends on the same track replace the earlier extraction.
	line.call("clip.extractMidi",
		{{"event", line.event}, {"track", track}, {"pitchMode", "staticPitchBend"}, {"pitchBendRange", 2}});
	project = line.call("project.get");
	int extracted = 0;
	for (const Json& each : project.at("midiParts"))
		if (each.at("fromPitchSegments") == true)
			++extracted;
	CHECK(extracted == 1);
	part = partOf(project, partId);
	if (part.is_null())
	{
		for (const Json& each : project.at("midiParts"))
			if (each.at("track") == track)
				part = each;
	}
	REQUIRE(!part.is_null());
	REQUIRE(part.at("notes").size() == 3);
	REQUIRE(part.at("controllers").size() == 3);
	for (const Json& control : part.at("controllers"))
	{
		CHECK(control.at("type") == "pitchBend");
		CHECK(control.value("curve", "step") == "step");
		CHECK(control.at("value").get<double>() >= 0.5);
		CHECK(control.at("value").get<double>() <= 0.6);
	}

	// The continuous pitch bend follows the vibrato, and the note expressions carry the curve.
	const Json continuous =
		line.call("clip.extractMidi", {{"event", line.event}, {"track", track}, {"pitchMode", "continuousPitchBend"}});
	part = partOf(line.call("project.get"), continuous.at("part").get<int64_t>());
	double lowestBend = 1.0;
	double highestBend = 0.0;
	for (const Json& control : part.at("controllers"))
	{
		REQUIRE(control.at("type") == "pitchBend");
		const double value = control.at("value").get<double>();
		lowestBend = std::min(lowestBend, value);
		highestBend = std::max(highestBend, value);
	}
	CHECK(highestBend - lowestBend > 0.2);
	CHECK(part.at("controllers").size() > 10);

	const Json expressions = line.call("clip.extractMidi",
		{{"event", line.event}, {"track", track}, {"pitchMode", "noteExpressionTuning"},
			{"volumeMode", "noteExpressionVolume"}});
	part = partOf(line.call("project.get"), expressions.at("part").get<int64_t>());
	REQUIRE(part.at("notes").size() == 3);
	int tuningPoints = 0;
	int volumePoints = 0;
	for (const Json& note : part.at("notes"))
		for (const Json& point : note.value("expressions", Json::array()))
		{
			if (point.at("type") == "tuning")
				++tuningPoints;
			if (point.at("type") == "volume")
				++volumePoints;
		}
	CHECK(tuningPoints > 10);
	CHECK(volumePoints > 10);

	// Dynamic velocity and volume curves follow the audio's level; a quieter note gets a lower velocity.
	std::vector<float> scaled = sing({{0.0, 0.1}, {60.0, 0.5}, {62.0, 0.5}, {0.0, 0.2}, {67.0, 0.8}, {0.0, 0.1}});
	const auto secondStart = static_cast<size_t>(0.6 * g_rate);
	const auto secondEnd = static_cast<size_t>(1.1 * g_rate);
	for (size_t i = secondStart; i < secondEnd; ++i)
		scaled[i] *= 0.25F;
	Fixture loud(scaled);
	loud.detect();
	const Json dynamic = loud.call("clip.extractMidi", {{"event", loud.event}, {"volumeMode", "dynamic"}});
	part = partOf(loud.call("project.get"), dynamic.at("part").get<int64_t>());
	const std::multimap<int, Json> levels = notesByPitch(part);
	REQUIRE(levels.count(60) == 1);
	REQUIRE(levels.count(62) == 1);
	CHECK(levels.find(60)->second.at("velocity").get<double>() > 0.7);
	CHECK(levels.find(62)->second.at("velocity").get<double>() < 0.5);

	const Json curve =
		loud.call("clip.extractMidi", {{"event", loud.event}, {"volumeMode", "controller"}, {"controller", 7}});
	part = partOf(loud.call("project.get"), curve.at("part").get<int64_t>());
	double lowestCurve = 1.0;
	double highestCurve = 0.0;
	int controls = 0;
	for (const Json& control : part.at("controllers"))
	{
		CHECK(control.at("type") == "controller");
		CHECK(control.at("number") == 7);
		lowestCurve = std::min(lowestCurve, control.at("value").get<double>());
		highestCurve = std::max(highestCurve, control.at("value").get<double>());
		++controls;
	}
	CHECK(controls > 10);
	CHECK(highestCurve > 0.7);
	CHECK(lowestCurve < 0.5);

	const Json clipCurve = loud.call(
		"clip.extractMidi", {{"event", loud.event}, {"volumeMode", "noteExpressionController"}, {"controller", 7}});
	part = partOf(loud.call("project.get"), clipCurve.at("part").get<int64_t>());
	for (const Json& note : part.at("notes"))
		for (const Json& point : note.value("expressions", Json::array()))
			CHECK(point.at("type") == "cc7");

	const size_t parts = loud.call("project.get").at("midiParts").size();
	CHECK(loud.call("clip.extractMidi", {{"event", loud.event}, {"clipboard", true}}) == Json::object());
	CHECK(loud.call("project.get").at("midiParts").size() == parts);
	CHECK_THAT(loud.fails("clip.extractMidi", {{"event", loud.event}, {"clipboard", true}, {"track", partId}}),
		ContainsSubstring("not both"));
}

TEST_CASE("pitch segments from elsewhere are checked", "[integration]")
{
	Fixture line;
	const auto set = [&](const Json& segments)
	{ return line.fails("clip.setPitchSegments", {{"clip", line.clip}, {"segments", segments}}); };
	const Json good = {{"start", 100}, {"end", 200}, {"pitch", 60}};
	const auto with = [&](const char* key, const Json& value)
	{
		Json changed = good;
		changed[key] = value;
		return Json::array({changed});
	};
	CHECK_THAT(set({good, good}), ContainsSubstring("not overlap"));
	CHECK_THAT(set(with("end", 100)), ContainsSubstring("not overlap"));
	CHECK_THAT(set(with("start", -1)), ContainsSubstring("within start and end"));
	CHECK_THAT(set(with("end", 10000000)), ContainsSubstring("within start and end"));
	CHECK_THAT(set(with("pitch", 200)), ContainsSubstring("values in range"));
	CHECK_THAT(set(with("shift", 30)), ContainsSubstring("values in range"));
	CHECK_THAT(set(with("straighten", 2)), ContainsSubstring("values in range"));
	CHECK_THAT(set(with("curve", "5 9999")), ContainsSubstring("values in range"));
	CHECK_THAT(set(with("curve", "-2147483648")), ContainsSubstring("values in range")); // has no absolute value
	CHECK_THAT(set(with("curve", "5,6")), ContainsSubstring("values in range"));
	CHECK_THAT(set(with("curve", "5 x")), ContainsSubstring("values in range"));
	line.call("clip.setPitchSegments", {{"clip", line.clip}, {"segments", {good}}});
	CHECK(line.segments().size() == 1);
}

TEST_CASE("the Scale Assistant shares the editor scale and suggests scales", "[integration]")
{
	Fixture line;
	const Json initial = line.call("editor.get", {{"editor", "window"}});
	CHECK(initial.at("useEditorScale") == false);
	CHECK(initial.at("scale") == Json({{"root", 0}, {"type", "major"}}));
	CHECK(initial.at("useChordTrack") == false);
	CHECK(initial.at("chordTrackMode") == "chordsAndScales");
	CHECK(initial.at("showScaleNoteGuides") == false);
	CHECK(initial.at("snapPitchEditing") == false);
	CHECK(initial.at("scaleSuggestions").is_array());

	// The key editor's view sets the shared editor scale and settings; the sample editor's view shows them too.
	const Json set = line.call("editor.set",
		{{"editor", "window"}, {"useEditorScale", true}, {"scale", {{"root", 2}, {"type", "dorian"}}},
			{"showScaleNoteGuides", true}, {"snapPitchEditing", true}});
	CHECK(set.at("useEditorScale") == true);
	CHECK(set.at("scale") == Json({{"root", 2}, {"type", "dorian"}}));
	CHECK(set.at("showScaleNoteGuides") == true);
	CHECK(set.at("snapPitchEditing") == true);
	Json sample = line.call("sampleEditor.get");
	CHECK(sample.at("useEditorScale") == true);
	CHECK(sample.at("scale") == Json({{"root", 2}, {"type", "dorian"}}));
	CHECK(sample.at("showScaleNoteGuides") == true);
	CHECK(sample.at("snapPitchEditing") == true);

	// The sample editor sets the chord track as the scale; the key editor sees it, and the other turns off.
	line.call("sampleEditor.open", {{"event", line.event}});
	const Json chordSet = line.call("sampleEditor.set", {{"useChordTrack", true}, {"chordTrackMode", "chords"}});
	CHECK(chordSet.at("useChordTrack") == true);
	CHECK(chordSet.at("useEditorScale") == false);
	CHECK(chordSet.at("chordTrackMode") == "chords");
	const Json keyView = line.call("editor.get", {{"editor", "lower"}});
	CHECK(keyView.at("useChordTrack") == true);
	CHECK(keyView.at("useEditorScale") == false);
	CHECK(keyView.at("chordTrackMode") == "chords");
	CHECK_THAT(line.fails("editor.set", {{"editor", "window"}, {"useEditorScale", true}, {"useChordTrack", true}}),
		ContainsSubstring("exclude"));
	CHECK_THAT(line.fails("editor.set", {{"editor", "window"}, {"scale", {{"root", 0}, {"type", "chromatic"}}}}),
		ContainsSubstring("scale"));
	CHECK_THAT(line.fails("sampleEditor.set", {{"chordTrackMode", "rootNotes"}}), ContainsSubstring("chordTrackMode"));

	// Suggestions for notes: C major first for C, E and G, each once, at most twelve.
	const Json notes = line.call("scaleAssistant.suggestions", {{"notes", {60, 64, 67}}});
	REQUIRE(notes.at("count").get<size_t>() >= 1);
	REQUIRE(notes.at("count").get<size_t>() <= 12);
	CHECK(notes.at("suggestions").size() == notes.at("count").get<size_t>());
	CHECK(notes.at("suggestions").at(0) == Json({{"root", 0}, {"type", "major"}, {"name", "C major"}}));
	CHECK_THAT(line.fails("scaleAssistant.suggestions", Json::object()), ContainsSubstring("event or notes"));
	CHECK_THAT(line.fails("scaleAssistant.suggestions", {{"event", line.event}, {"notes", {60}}}),
		ContainsSubstring("not both"));

	// Suggestions for the event's segments: a sharp C and a G fit D major, and a selection limits them.
	line.call("clip.setPitchSegments",
		{{"clip", line.clip},
			{"segments",
				{Json{{"start", 4800}, {"end", 28800}, {"pitch", 61.3}},
					Json{{"start", 33600}, {"end", 62400}, {"pitch", 67.0}}}}});
	const Json suggested = line.call("scaleAssistant.suggestions", {{"event", line.event}});
	bool fits = false;
	for (const Json& suggestion : suggested.at("suggestions"))
		if (suggestion.at("root") == 2 && suggestion.at("type") == "major" && suggestion.at("name") == "D major")
			fits = true;
	CHECK(fits);
	const Json selected = line.call("scaleAssistant.suggestions", {{"event", line.event}, {"segments", {4800}}});
	CHECK(selected.at("count").get<size_t>() >= 1);
	CHECK_THAT(line.fails("scaleAssistant.suggestions", {{"event", line.event}, {"segments", {17}}}),
		ContainsSubstring("no pitch segment"));

	// The guides give the editor scale's pitch classes across the event.
	line.call("sampleEditor.set",
		{{"useEditorScale", true}, {"useChordTrack", false}, {"scale", {{"root", 0}, {"type", "major"}}}});
	const Json view = line.call("sampleEditor.get");
	REQUIRE(view.at("scaleGuides").size() == 1);
	CHECK(view.at("scaleGuides").at(0).at("start") == 0);
	CHECK(view.at("scaleGuides").at(0).at("end") == static_cast<int64_t>(line.audio.size()));
	CHECK(view.at("scaleGuides").at(0).at("notes") == Json::array({0, 2, 4, 5, 7, 9, 11}));
}

TEST_CASE("the chord track and scales quantize and snap pitch segments", "[integration]")
{
	Fixture line;
	line.call("clip.setPitchSegments",
		{{"clip", line.clip},
			{"segments",
				{Json{{"start", 4800}, {"end", 28800}, {"pitch", 61.3}},
					Json{{"start", 33600}, {"end", 62400}, {"pitch", 67.0}}}}});
	const auto plays = [&](size_t index)
	{
		const Json segment = line.segments().at(index);
		return segment.at("pitch").get<double>() + segment.at("shift").get<double>();
	};
	const auto reset = [&] { line.call("clip.resetPitchSegments", {{"clip", line.clip}, {"what", "pitch"}}); };
	line.call("chord.add", {{"position", 0}, {"chord", "C"}});
	line.call("chord.add", {{"position", 0}, {"scale", "D major"}});
	line.call("chord.setTrack", {{"automaticScales", false}});

	// Quantize Pitches to the chord track: the C chord's notes in Chords mode, D major's in Scales mode.
	line.call(
		"clip.quantizePitchSegments", {{"event", line.event}, {"segments", {4800}}, {"chordTrackMode", "chords"}});
	CHECK(plays(0) == Approx(60.0));
	CHECK(plays(1) == Approx(67.0));
	reset();
	line.call(
		"clip.quantizePitchSegments", {{"event", line.event}, {"segments", {4800}}, {"chordTrackMode", "scales"}});
	CHECK(plays(0) == Approx(61.0));
	reset();
	line.call("clip.quantizePitchSegments",
		{{"event", line.event}, {"segments", {4800}}, {"chordTrackMode", "chordsAndScales"}});
	CHECK(plays(0) == Approx(61.0));

	// A scale of its own, absolute keeps no cents, relative keeps its cents and off snaps to nothing.
	reset();
	line.call("clip.quantizePitchSegments",
		{{"clip", line.clip}, {"segments", {4800}}, {"scale", {{"root", 0}, {"type", "major"}}}});
	CHECK(plays(0) == Approx(62.0));
	reset();
	line.call("clip.quantizePitchSegments",
		{{"clip", line.clip}, {"segments", {4800}}, {"scale", {{"root", 0}, {"type", "major"}}}, {"snap", "relative"}});
	CHECK(plays(0) == Approx(60.3));
	reset();
	line.call("clip.movePitchSegments",
		{{"clip", line.clip}, {"segments", {4800}}, {"semitones", 0.0}, {"snap", "absolute"},
			{"scale", {{"root", 0}, {"type", "major"}}}});
	CHECK(plays(0) == Approx(60.0));
	reset();
	line.call("clip.movePitchSegments",
		{{"clip", line.clip}, {"segments", {4800}}, {"semitones", 0.0}, {"snap", "relative"},
			{"scale", {{"root", 0}, {"type", "major"}}}});
	CHECK(plays(0) == Approx(60.3));
	reset();
	line.call("clip.movePitchSegments",
		{{"clip", line.clip}, {"segments", {4800}}, {"semitones", 1.0}, {"snap", "off"},
			{"scale", {{"root", 0}, {"type", "major"}}}});
	CHECK(plays(0) == Approx(62.3));
	reset();
	line.call("clip.movePitchSegments",
		{{"event", line.event}, {"segments", {4800}}, {"semitones", 0.0}, {"snap", "absolute"},
			{"chordTrackMode", "chords"}});
	CHECK(plays(0) == Approx(60.0));

	// Mistakes: the chord track needs the event that places the clip, and the sources exclude each other.
	reset();
	CHECK_THAT(line.fails("clip.quantizePitchSegments",
				   {{"clip", line.clip}, {"segments", {4800}}, {"chordTrackMode", "chords"}}),
		ContainsSubstring("event"));
	CHECK_THAT(line.fails("clip.quantizePitchSegments",
				   {{"event", line.event}, {"segments", {4800}}, {"chordTrackMode", "chords"},
					   {"scale", {{"root", 0}, {"type", "major"}}}}),
		ContainsSubstring("not both"));

	// The guides follow the chord track's events as they play: Chords, Scales and both.
	line.call("sampleEditor.open", {{"event", line.event}});
	line.call("sampleEditor.set", {{"useChordTrack", true}, {"useEditorScale", false}, {"chordTrackMode", "chords"}});
	Json view = line.call("sampleEditor.get");
	REQUIRE(view.at("scaleGuides").size() == 1);
	CHECK(view.at("scaleGuides").at(0).at("notes") == Json::array({0, 4, 7}));
	line.call("sampleEditor.set", {{"chordTrackMode", "scales"}});
	view = line.call("sampleEditor.get");
	REQUIRE(view.at("scaleGuides").size() == 1);
	CHECK(view.at("scaleGuides").at(0).at("notes") == Json::array({1, 2, 4, 6, 7, 9, 11}));
	line.call("sampleEditor.set", {{"chordTrackMode", "chordsAndScales"}});
	view = line.call("sampleEditor.get");
	REQUIRE(view.at("scaleGuides").size() == 1);
	CHECK(view.at("scaleGuides").at(0).at("notes") == Json::array({0, 1, 2, 4, 6, 7, 9, 11}));
}

TEST_CASE("moving pitch segments to the next pitch of a scale or chord track", "[integration]")
{
	Fixture line;
	line.call("clip.setPitchSegments",
		{{"clip", line.clip},
			{"segments",
				{Json{{"start", 4800}, {"end", 28800}, {"pitch", 60.0}},
					Json{{"start", 33600}, {"end", 62400}, {"pitch", 64.0}}}}});
	line.call("chord.add", {{"position", 0}, {"chord", "C"}});
	line.call("chord.add", {{"position", 0}, {"scale", "D major"}});
	line.call("chord.setTrack", {{"automaticScales", false}});
	const auto plays = [&](size_t index)
	{
		const Json segment = line.segments().at(index);
		return segment.at("pitch").get<double>() + segment.at("shift").get<double>();
	};
	const Json cMajor = {{"root", 0}, {"type", "major"}};
	const Json chords = {{"event", line.event}, {"chordTrackMode", "chords"}};
	const auto step = [&](int64_t at, double semitones, const Json& target, const char* snap = "absolute")
	{
		Json parameters = {{"segments", {at}}, {"semitones", semitones}, {"snap", snap}, {"next", true}};
		if (target.contains("event"))
			parameters["event"] = line.event;
		else
			parameters["clip"] = line.clip;
		parameters.update(target);
		line.call("clip.movePitchSegments", parameters);
	};

	// Up from C in C major goes to D and back down to C; the nearest pitch would stay on C.
	step(4800, 1.0, {{"scale", cMajor}});
	CHECK(plays(0) == Approx(62.0));
	step(4800, 1.0, {{"scale", cMajor}});
	CHECK(plays(0) == Approx(64.0));
	step(4800, -1.0, {{"scale", cMajor}});
	CHECK(plays(0) == Approx(62.0));
	step(4800, -1.0, {{"scale", cMajor}});
	CHECK(plays(0) == Approx(60.0));

	// In Chords mode (C, E, G), Up from C goes to E and Down comes back to C.
	step(4800, 1.0, chords);
	CHECK(plays(0) == Approx(64.0));
	step(4800, -1.0, chords);
	CHECK(plays(0) == Approx(60.0));

	// A pentatonic scale jumps from E to G, where E's nearest pitch stays on E.
	step(33600, 1.0, {{"scale", {{"root", 0}, {"type", "majorPentatonic"}}}});
	CHECK(plays(1) == Approx(67.0));

	// Relative keeps the deviation in cents.
	line.call(
		"clip.movePitchSegments", {{"clip", line.clip}, {"segments", {4800}}, {"semitones", 0.3}, {"snap", "off"}});
	REQUIRE(plays(0) == Approx(60.3).margin(1e-6));
	step(4800, 1.0, {{"scale", cMajor}}, "relative");
	CHECK(plays(0) == Approx(62.3).margin(1e-6));
}
