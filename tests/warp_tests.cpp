// SPDX-License-Identifier: GPL-3.0-or-later
// Tempo matching and warping (#144, docs/features/warp.md): dsp::WarpReader on clicks, musical mode following tempo
// changes in a render, the definition grid from hitpoints and by hand, free warp markers, unstretching, flattening and
// saving.
#include "engine/audiofile/audiofile.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/dsp/warp.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <pugixml.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using Catch::Generators::from_range;
using Catch::Matchers::ContainsSubstring;
using engine::Json;
using engine::ObjectId;
using time::g_ticksPerQuarter;

namespace
{
	constexpr double g_pi = 3.14159265358979323846;
	constexpr int64_t g_quarter = 24000; // samples per quarter at 120 BPM and 48 kHz

	Json run(engine::Client& client, const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(engine::Client& client, const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	// 5 ms of 1.5 kHz under a Hann window centred on each of the frames, mono at 48 kHz.
	test::Audio clicks(const std::vector<int64_t>& at, int64_t frames)
	{
		test::Audio audio;
		audio.samples.assign(static_cast<size_t>(frames), 0.0F);
		constexpr int64_t burst = 240;
		for (const int64_t click : at)
			for (int64_t i = 0; i < burst; ++i)
			{
				const double t = (static_cast<double>(i) + 0.5) / burst;
				const double envelope = 0.5 - (0.5 * std::cos(2.0 * g_pi * t));
				const double phase = 2.0 * g_pi * 1500.0 * static_cast<double>(i) / 48000.0;
				audio.samples[static_cast<size_t>(click - (burst / 2) + i)] =
					static_cast<float>(0.8 * envelope * std::sin(phase));
			}
		return audio;
	}

	// Audio that every part of a stretcher answers to, at 48 kHz and a peak of about 0.9: a rising tone with harmonics,
	// a low hum, a kick four times a second and noise, different on the two sides if it is stereo.
	test::Audio busyAudio(int channels, int64_t frames)
	{
		test::Audio audio;
		audio.channels = channels;
		uint32_t random = 1;
		for (int64_t i = 0; i < frames; ++i)
		{
			const double t = static_cast<double>(i) / 48000.0;
			const double phase = 2.0 * g_pi * ((220.0 * t) + (110.0 * t * t));
			const double tone = std::sin(phase) + (0.5 * std::sin(3.0 * phase)) + (0.3 * std::sin(7.0 * phase));
			const double hum = std::sin(2.0 * g_pi * 95.0 * t);
			const double beat = std::fmod(t, 0.25);
			const double kick = std::exp(-beat * 40.0) * std::sin(2.0 * g_pi * 70.0 * beat);
			random = (random * 1664525U) + 1013904223U;
			const double noise = (static_cast<double>(random >> 8U) / 8388608.0) - 1.0;
			audio.samples.push_back(static_cast<float>((0.25 * tone) + (0.35 * kick) + (0.05 * noise)));
			if (channels == 2)
				audio.samples.push_back(
					static_cast<float>((0.15 * tone) + (0.35 * kick) + (0.2 * hum) - (0.05 * noise)));
		}
		return audio;
	}

	// The next frames of a reader, fewer at its end, read 1000 at a time.
	std::vector<float> readOn(engine::AudioFileReader& reader, size_t frames)
	{
		const auto channels = static_cast<size_t>(reader.info().channels);
		std::vector<float> output(frames * channels);
		size_t done = 0;
		while (done < frames)
		{
			const size_t got = reader.read(output.data() + (done * channels), std::min<size_t>(1000, frames - done));
			if (got == 0)
				break;
			done += got;
		}
		output.resize(done * channels);
		return output;
	}

	// The largest difference between two pieces of audio of the same length.
	float difference(const std::vector<float>& a, const std::vector<float>& b)
	{
		REQUIRE(a.size() == b.size());
		float largest = 0.0F;
		for (size_t i = 0; i < a.size(); ++i)
			largest = std::max(largest, std::abs(a[i] - b[i]));
		return largest;
	}

	// The centre of the energy within 50 ms of expected.
	double centre(const std::vector<float>& samples, double expected)
	{
		const auto from = std::max<int64_t>(0, std::llround(expected) - 2400);
		const auto to = std::min<int64_t>(static_cast<int64_t>(samples.size()), std::llround(expected) + 2400);
		double energy = 0.0;
		double moment = 0.0;
		for (int64_t i = from; i < to; ++i)
		{
			const double square =
				static_cast<double>(samples[static_cast<size_t>(i)]) * samples[static_cast<size_t>(i)];
			energy += square;
			moment += square * static_cast<double>(i);
		}
		REQUIRE(energy > 0.0);
		return moment / energy;
	}

	// Checks that a click is within 10 ms of each of the frames.
	void checkClicks(const std::vector<float>& samples, const std::vector<double>& expected)
	{
		for (const double at : expected)
		{
			const double offset = centre(samples, at) - at;
			CAPTURE(at, offset);
			CHECK(std::abs(offset) <= 480.0);
		}
	}

	// A steady 750 Hz sine at half scale, mono at 48 kHz.
	test::Audio sine(int64_t frames)
	{
		test::Audio audio;
		for (int64_t i = 0; i < frames; ++i)
			audio.samples.push_back(
				static_cast<float>(0.5 * std::sin(2.0 * g_pi * 750.0 * static_cast<double>(i) / 48000.0)));
		return audio;
	}

	// The RMS level of 1200 samples from a frame.
	double level(const std::vector<float>& samples, int64_t from)
	{
		double sum = 0.0;
		for (int64_t i = from; i < from + 1200; ++i)
			sum += static_cast<double>(samples[static_cast<size_t>(i)]) * samples[static_cast<size_t>(i)];
		return std::sqrt(sum / 1200.0);
	}

	// The frequency from the zero crossings of 9600 frames (0.2 s at 48 kHz) from a frame.
	double frequency(const std::vector<float>& samples, size_t from)
	{
		int crossings = 0;
		for (size_t i = from + 1; i < from + 9600; ++i)
			if ((samples[i - 1] < 0.0F) != (samples[i] < 0.0F))
				++crossings;
		return crossings / 2.0 / 0.2;
	}

	// The loop as a clip, and an event of it at the project start on a new audio track.
	struct Loop
	{
		ObjectId track = 0;
		ObjectId clip = 0;
		ObjectId event = 0;
	};

	Loop addLoop(engine::Client& client, const test::TempDir& dir, const test::Audio& audio,
		const std::string& timeBase = "musical")
	{
		const std::string file = (dir.path() / "loop.wav").u8string();
		test::writeWav(file, audio);
		Loop loop;
		loop.track = run(client, "track.add", {{"type", "audio"}, {"timeBase", timeBase}, {"channels", 1}})
						 .at("track")
						 .at("id")
						 .get<ObjectId>();
		const Json media = run(client, "media.add", {{"path", file}}).at("media");
		loop.clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<ObjectId>();
		loop.event = run(client, "audioEvent.add",
			{{"track", loop.track}, {"clip", loop.clip}, {"position", 0}, {"offset", 0},
				{"length", static_cast<int64_t>(audio.frames())}})
						 .at("event")
						 .at("id")
						 .get<ObjectId>();
		return loop;
	}

	// The left channel of the main mix rendered offline from the project start, by a new dummy device, which
	// captures from its own start.
	std::vector<float> render(engine::Client& client, int64_t frames)
	{
		run(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 6}});
		run(client, "transport.stop");
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", frames}});
		run(client, "transport.stop");
		return run(client, "audio.capture", {{"start", 0}, {"frames", frames}, {"channel", 0}})
			.at("samples")
			.get<std::vector<float>>();
	}

	// The object of a project.get list with the id, or null.
	Json byId(engine::Client& client, const char* list, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at(list))
			if (each.at("id") == id)
				return each;
		return nullptr;
	}

	Json warpOf(engine::Client& client, ObjectId clip)
	{
		const Json found = byId(client, "clips", clip);
		REQUIRE(found.is_object());
		return found.at("warp");
	}

	Json eventOf(engine::Client& client, ObjectId event)
	{
		Json found = byId(client, "audioEvents", event);
		REQUIRE(found.is_object());
		return found;
	}
}

TEST_CASE("a warp reader plays clicks where its map puts them", "[unit]")
{

	const test::TempDir dir;
	const std::string file = (dir.path() / "clicks.wav").u8string();
	test::writeWav(file, clicks({6000, 18000, 30000, 42000}, 48000));
	// Twice as long up to frame 24000, then as fast as the file.
	const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {24000.0, 48000.0}, {48000.0, 72000.0}};
	CHECK(engine::dsp::warpTarget(map, 12000.0) == 24000.0);
	CHECK(engine::dsp::warpTarget(map, 36000.0) == 60000.0);
	CHECK(engine::dsp::warpSource(map, 60000.0) == 36000.0);
	CHECK(engine::dsp::warpTarget(map, 60000.0) == 84000.0); // the last segment goes on
	engine::dsp::WarpReader reader(engine::AudioFileReader::open(file), map, {});
	REQUIRE(reader.info().frames == 72000);
	std::vector<float> output(72000);
	size_t done = 0;
	while (done < output.size())
	{
		const size_t got = reader.read(output.data() + done, std::min<size_t>(4096, output.size() - done));
		REQUIRE(got > 0);
		done += got;
	}
	CHECK(reader.read(output.data(), 1) == 0);
	checkClicks(output, {12000.0, 36000.0, 54000.0, 66000.0});

	// After a seek it plays the same clicks from there.
	reader.seek(40000);
	std::vector<float> after(32000);
	REQUIRE(reader.read(after.data(), after.size()) == after.size());
	std::vector<float> placed(40000, 0.0F);
	placed.insert(placed.end(), after.begin(), after.end());
	checkClicks(placed, {54000.0, 66000.0});
	CHECK_THROWS(engine::dsp::WarpReader(engine::AudioFileReader::open(file), {{0.0, 0.0}}, {}));
}

TEST_CASE("a warp reader plays to the end of the file with the spectral presets", "[unit]")
{
	const auto preset = GENERATE(engine::dsp::StretchPreset::Spectral, engine::dsp::StretchPreset::Smear);
	const test::TempDir dir;
	const std::string file = (dir.path() / "sine.wav").u8string();
	test::writeWav(file, sine(48000));
	engine::dsp::StretchAlgorithm algorithm;
	algorithm.preset = preset;
	engine::dsp::WarpReader reader(engine::AudioFileReader::open(file), {{0.0, 0.0}, {48000.0, 72000.0}}, algorithm);
	std::vector<float> output(72000);
	REQUIRE(reader.read(output.data(), output.size()) == output.size());
	const auto over = [&output](size_t from, size_t to)
	{
		double sum = 0.0;
		for (size_t i = from; i < to; ++i)
			sum += static_cast<double>(output[i]) * output[i];
		return std::sqrt(sum / static_cast<double>(to - from));
	};
	const double middle = over(24000, 48000);
	CAPTURE(middle, over(69600, 72000), over(71520, 72000));
	CHECK(over(69600, 72000) > middle * 0.8); // the last 50 ms
	CHECK(over(71520, 72000) > middle * 0.4); // and the last 10, where half of each window is past the end
}

TEST_CASE("a warp reader follows a map point near the end of the file with a long spectral window", "[unit]")
{
	// The point is nearer to the end than the start pad, 0.5 s here: twice as fast up to it, then half as fast.
	const auto preset = GENERATE(engine::dsp::StretchPreset::Spectral, engine::dsp::StretchPreset::Smear);
	const test::TempDir dir;
	const std::string file = (dir.path() / "tone.wav").u8string();
	test::Audio tone = sine(48000);
	std::fill_n(tone.samples.begin(), 36000, 0.0F);
	test::writeWav(file, tone);
	engine::dsp::StretchAlgorithm algorithm;
	algorithm.preset = preset;
	algorithm.spectral.window = 500.0;
	const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {36000.0, 18000.0}, {48000.0, 42000.0}};
	engine::dsp::WarpReader reader(engine::AudioFileReader::open(file), map, algorithm);
	REQUIRE(reader.info().frames == 42000);
	// From the start, and after a seek behind the point: the tone sounds from the point to the end. The window
	// blurs its start, so the first 50 ms don't count.
	for (const int64_t from : {0, 30000})
	{
		reader.seek(from);
		std::vector<float> output(static_cast<size_t>(42000 - from));
		REQUIRE(reader.read(output.data(), output.size()) == output.size());
		std::vector<double> levels;
		for (int64_t at = std::max<int64_t>(from, 20400); at < 42000; at += 1200)
			levels.push_back(level(output, at - from));
		const double loudest = *std::max_element(levels.begin(), levels.end());
		CAPTURE(from, levels);
		CHECK(loudest > 0.1);
		CHECK(*std::min_element(levels.begin(), levels.end()) > loudest * 0.2);
	}
}

TEST_CASE("a warp reader shifts the pitch where its pitch map says", "[unit]")
{
	const test::TempDir dir;
	const std::string file = (dir.path() / "sine.wav").u8string();
	test::writeWav(file, sine(96000));
	// As long as the file, an octave up from frame 48000 (#1368).
	const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {96000.0, 96000.0}};
	engine::dsp::WarpReader reader(engine::AudioFileReader::open(file), map, {}, {{0.0, 0.0}, {48000.0, 12.0}});
	REQUIRE(reader.info().frames == 96000);
	std::vector<float> output(96000);
	REQUIRE(reader.read(output.data(), output.size()) == output.size());
	CHECK(std::abs(frequency(output, 24000) - 750.0) < 15.0);
	CHECK(std::abs(frequency(output, 72000) - 1500.0) < 15.0);
	// After a seek into the shifted part, it plays shifted from there.
	reader.seek(60000);
	std::vector<float> after(36000);
	REQUIRE(reader.read(after.data(), after.size()) == after.size());
	CHECK(std::abs(frequency(after, 12000) - 1500.0) < 15.0);
}

TEST_CASE("a warp reader plays clicks after a pitch point where its map puts them", "[unit]")
{
	// The stretcher's latency depends on the pitch: the reader starts over at a pitch point, or the clicks after it
	// would play early (up) or late (down) by the difference (#1368).
	const double semitones = GENERATE(12.0, -12.0);
	CAPTURE(semitones);
	const test::TempDir dir;
	const std::string file = (dir.path() / "clicks.wav").u8string();
	test::writeWav(file, clicks({6000, 18000, 30000, 42000}, 48000));
	const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {48000.0, 48000.0}};
	engine::dsp::WarpReader reader(engine::AudioFileReader::open(file), map, {}, {{24000.0, semitones}});
	std::vector<float> output(48000);
	size_t done = 0;
	while (done < output.size())
	{
		const size_t got = reader.read(output.data() + done, std::min<size_t>(4096, output.size() - done));
		REQUIRE(got > 0);
		done += got;
	}
	checkClicks(output, {6000.0, 18000.0, 30000.0, 42000.0});

	// After a seek before the point, the same.
	reader.seek(12000);
	std::vector<float> after(36000);
	REQUIRE(reader.read(after.data(), after.size()) == after.size());
	std::vector<float> placed(12000, 0.0F);
	placed.insert(placed.end(), after.begin(), after.end());
	checkClicks(placed, {18000.0, 30000.0, 42000.0});
}

TEST_CASE("a warp reader plays after a seek what a new reader plays from there", "[unit][slow]")
{
	// #3145: the stretcher kept state from before the seek, so what played after a locate depended on what had played.
	const std::string name = GENERATE(from_range(engine::dsp::stretchPresetNames()));
	struct Case
	{
		const char* name;
		int channels;
		std::vector<engine::dsp::WarpPoint> map;
		std::vector<engine::dsp::PitchPoint> pitch;
	};
	const std::vector<engine::dsp::WarpPoint> plain{{0.0, 0.0}, {60000.0, 60000.0}};
	const std::vector<engine::dsp::WarpPoint> stretched{{0.0, 0.0}, {24000.0, 36000.0}, {60000.0, 60000.0}};
	const Case each = GENERATE_COPY(Case{"pitch", 1, plain, {{0.0, 5.0}}}, Case{"stretch", 2, stretched, {}},
		Case{"stretch and pitch", 2, stretched, {{0.0, 5.0}, {35000.0, -4.0}}});
	CAPTURE(name, each.name, each.channels);
	engine::dsp::StretchAlgorithm algorithm;
	algorithm.preset = engine::dsp::stretchPresetFromString(name).value_or(engine::dsp::StretchPreset::Quality);
	const test::TempDir dir;
	const std::string file = (dir.path() / "busy.wav").u8string();
	test::writeWav(file, busyAudio(each.channels, 60000));
	const auto open = [&]
	{
		return std::make_unique<engine::dsp::WarpReader>(
			engine::AudioFileReader::open(file), each.map, algorithm, each.pitch);
	};
	// Seek away from the middle of the audio, where every part of the stretcher is busy.
	const auto used = open();
	used->seek(6000);
	REQUIRE(readOn(*used, 24000).size() == 24000 * static_cast<size_t>(each.channels));
	for (const int64_t to : {0, 30000})
	{
		CAPTURE(to);
		used->seek(to);
		const auto fresh = open();
		fresh->seek(to);
		const std::vector<float> expected = readOn(*fresh, 8000);
		REQUIRE(expected.size() == 8000 * static_cast<size_t>(each.channels));
		CHECK(difference(readOn(*used, 8000), expected) == 0.0F);
	}
}

TEST_CASE("a warp reader crossfades where it starts over, without a step", "[unit]")
{
	// It starts over at a pitch point and at the end of a segment beyond the real-time range: the two runs are
	// crossfaded, or sustained audio would click there (#1564).
	struct Case
	{
		std::vector<engine::dsp::WarpPoint> map;
		std::vector<engine::dsp::PitchPoint> pitch;
		int64_t at = 0;
	};
	const Case each = GENERATE(Case{{{0.0, 0.0}, {96000.0, 96000.0}}, {{48000.0, 12.0}}, 48000},
		Case{{{0.0, 0.0}, {96000.0, 96000.0}}, {{48000.0, -7.0}}, 48000},
		// A second restart while the first fade is still going fades over what is left of that one. The run between
		// plays lower than the ones around it, so that the sine's own slope around the points bounds it too.
		Case{{{0.0, 0.0}, {96000.0, 96000.0}}, {{48000.0, -12.0}, {48100.0, -5.0}}, 48000},
		Case{{{0.0, 0.0}, {12000.0, 72000.0}, {36000.0, 96000.0}}, {}, 72000});
	CAPTURE(each.at, each.pitch.size());
	const test::TempDir dir;
	const std::string file = (dir.path() / "sine.wav").u8string();
	test::writeWav(file, sine(96000));
	engine::dsp::WarpReader reader(engine::AudioFileReader::open(file), each.map, {}, each.pitch);
	std::vector<float> output(96000);
	size_t done = 0;
	while (done < output.size())
	{
		const size_t got = reader.read(output.data() + done, std::min<size_t>(1000, output.size() - done));
		REQUIRE(got > 0);
		done += got;
	}
	// The largest step between neighbouring samples within a range: the sine's own slope away from the point.
	const auto step = [&output](int64_t from, int64_t to)
	{
		float largest = 0.0F;
		for (auto i = static_cast<size_t>(from); i < static_cast<size_t>(to); ++i)
			largest = std::max(largest, std::abs(output[i] - output[i - 1]));
		return largest;
	};
	const float own = std::max(step(each.at - 14400, each.at - 9600), step(each.at + 9600, each.at + 14400));
	CAPTURE(own);
	REQUIRE(own > 0.01F);
	CHECK(step(each.at - 2400, each.at + 2400) <= 1.2F * own);
}

TEST_CASE("an audio event that follows global transpose plays shifted in real time", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client{engine};
	const Loop loop = addLoop(client, dir, sine(96000), "linear");
	// An event in C in a project in E plays 4 semitones up (#1368), 945 Hz; from a second on a transpose event of an
	// octave down puts it 8 semitones down, 472 Hz.
	run(client, "project.set", {{"rootKey", "E"}});
	run(client, "audioEvent.set", {{"event", loop.event}, {"rootKey", "C"}});
	run(client, "transpose.add", {{"position", 2 * g_ticksPerQuarter}, {"value", -12}});
	const double up = 750.0 * std::pow(2.0, 4.0 / 12.0);
	const double down = 750.0 * std::pow(2.0, -8.0 / 12.0);
	std::vector<float> played = render(client, 96000);
	CHECK(std::abs(frequency(played, 12000) - up) < 15.0);
	CHECK(std::abs(frequency(played, 72000) - down) < 15.0);
	// Independent, it plays its file as it is.
	run(client, "audioEvent.set", {{"event", loop.event}, {"globalTranspose", "independent"}});
	played = render(client, 96000);
	CHECK(std::abs(frequency(played, 48000) - 750.0) < 15.0);
}

TEST_CASE("audio in musical mode follows tempo changes", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 6}});
	// Four quarters at 120 BPM with a click on each.
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
	const std::vector<double> straight{1000.0, 25000.0, 49000.0, 73000.0};

	// Without musical mode a tempo change leaves the audio as it is.
	run(client, "project.set", {{"tempo", 60.0}});
	checkClicks(render(client, 6 * g_quarter), straight);

	// Musical mode takes the tempo where its event starts, so turning it on changes nothing until the tempo changes.
	Json result = run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Set musical mode");
	CHECK(result.at("warp").at("musical") == true);
	CHECK(result.at("warp").at("tempo") == 60.0);
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"tempo", 120.0}});
	// At 60 BPM each quarter takes twice as long.
	const std::vector<float> slow = render(client, 10 * g_quarter);
	checkClicks(slow, {2000.0, 50000.0, 98000.0, 146000.0});
	CHECK(eventOf(client, loop.event).at("length") == 4 * g_quarter); // in clip frames, as before
	// Undo brings back the tempo the clip took, at which it plays as recorded; redo the tempo again.
	run(client, "history.undo");
	CHECK(warpOf(client, loop.clip).at("tempo") == 60.0);
	checkClicks(render(client, 6 * g_quarter), straight);
	run(client, "history.redo");

	// A tempo track: 120 BPM for two quarters, then 240.
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 2 * g_ticksPerQuarter}, {"bpm", 240.0}, {"ramp", false}});
	checkClicks(render(client, 4 * g_quarter), {1000.0, 25000.0, 48000.0 + 500.0, 60000.0 + 500.0});
	// The event ends where its last quarter does.
	const engine::RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
	for (const engine::RenderChannel& channel : snapshot.channels)
		for (const engine::RenderAudioEvent& event : channel.audioEvents)
			if (event.id == loop.event)
				CHECK(std::abs(event.length - (3 * g_quarter)) <= 1);

	// Off again, it plays as recorded.
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", false}});
	checkClicks(render(client, 6 * g_quarter), straight);
	CHECK_THAT(reject(client, "clip.setWarp", {{"clip", loop.clip}, {"tempo", 0.5}}), ContainsSubstring("1 to 999"));
	CHECK_THAT(reject(client, "clip.setWarp", {{"clip", 999}}), ContainsSubstring("no clip"));
}

TEST_CASE("splitting and resizing a warped event leaves its audio where it plays", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 6}});
	const std::vector<double> slow{2000.0, 50000.0, 98000.0, 146000.0};

	SECTION("musical mode")
	{
		// Four quarters at 120 BPM in musical mode, then the project goes to 60 BPM: each quarter takes twice as long.
		const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
		run(client, "project.set", {{"tempo", 120.0}});
		run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
		run(client, "project.set", {{"tempo", 60.0}});
		checkClicks(render(client, 8 * g_quarter), slow);

		// A split at project beat 1 cuts at clip beat 1.
		const Json pieces =
			run(client, "event.split", {{"events", {loop.event}}, {"positions", {2 * g_quarter}}}).at("events");
		REQUIRE(pieces.size() == 1);
		const auto right = pieces[0].get<ObjectId>();
		CHECK(eventOf(client, loop.event).at("length") == g_quarter);
		CHECK(eventOf(client, right).at("offset") == g_quarter);
		CHECK(eventOf(client, right).at("length") == 3 * g_quarter);
		checkClicks(render(client, 8 * g_quarter), slow);
		CHECK(
			run(client, "event.split", {{"events", {right}}, {"positions", {4 * g_quarter}}}).at("events").size() == 1);
		run(client, "history.undo");

		// The start a beat later hides clip beat 1, the end a beat earlier clip beat 3.
		run(client, "event.resize", {{"events", {right}}, {"edge", "start"}, {"delta", 2 * g_quarter}});
		CHECK(eventOf(client, right).at("offset") == 2 * g_quarter);
		CHECK(eventOf(client, right).at("length") == 2 * g_quarter);
		run(client, "event.resize", {{"events", {right}}, {"edge", "end"}, {"delta", -2 * g_quarter}});
		CHECK(eventOf(client, right).at("length") == g_quarter);
		checkClicks(render(client, 8 * g_quarter), {2000.0, 98000.0});

		// The snap point at project beat 2 is clip beat 2.
		run(client, "event.setSnapPoint", {{"events", {right}}, {"position", 4 * g_quarter}});
		CHECK(eventOf(client, right).at("snapPoint") == 2 * g_quarter);
	}

	SECTION("free warp markers")
	{
		const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
		run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});
		const std::vector<double> warped{
			1000.0 * 49000.0 / 52000.0, 25000.0 * 49000.0 / 52000.0, 49000.0, 49000.0 + (21000.0 * 47000.0 / 44000.0)};
		run(client, "event.split", {{"events", {loop.event}}, {"positions", {30000}}});
		checkClicks(render(client, 4 * g_quarter), warped);
		// A snap point goes to the clip frame that plays at its position.
		run(client, "event.setSnapPoint", {{"events", {loop.event}}, {"position", 49000 - 30000}});
		CHECK(eventOf(client, loop.event).at("snapPoint") == std::llround((49000.0 - 30000.0) * 52000.0 / 49000.0));
	}

	SECTION("a start resized past the clip's start")
	{
		// Clip frame 60000 plays at 96000, so frame 0 plays where the warp puts it before 60000: at 38454.5.
		const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
		run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});
		run(client, "event.remove", {{"events", {loop.event}}});
		const auto event = run(client, "audioEvent.add",
			{{"track", loop.track}, {"clip", loop.clip}, {"position", 96000}, {"offset", 60000}, {"length", 36000}})
							   .at("event")
							   .at("id")
							   .get<ObjectId>();
		const double frame0 = 96000.0 - (49000.0 + (8000.0 * 47000.0 / 44000.0));
		checkClicks(render(client, 5 * g_quarter), {frame0 + 49000.0 + (21000.0 * 47000.0 / 44000.0)});
		run(client, "event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", -96000}});
		CHECK(eventOf(client, event).at("offset") == 0);
		CHECK(std::abs(eventOf(client, event).at("position").get<double>() - frame0) <= 1.0);
		checkClicks(render(client, 5 * g_quarter),
			{frame0 + (1000.0 * 49000.0 / 52000.0), frame0 + (25000.0 * 49000.0 / 52000.0), frame0 + 49000.0,
				frame0 + 49000.0 + (21000.0 * 47000.0 / 44000.0)});
	}
}

TEST_CASE("bars and beats, Auto Adjust and Manual Adjust define a clip's grid", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Two bars at 100 BPM (28800 frames a quarter), the third quarter's click 1000 frames late.
	const int64_t beat = 28800;
	std::vector<int64_t> at;
	at.reserve(8);
	for (int64_t q = 0; q < 8; ++q)
		at.push_back(500 + (q * beat) + (q == 2 ? 1000 : 0));
	const Loop loop = addLoop(client, dir, clicks(at, (8 * beat) + 1000), "linear");

	// Two bars long: eight quarters in its frames.
	Json warp = run(client, "clip.setWarp", {{"clip", loop.clip}, {"bars", 2}}).at("warp");
	CHECK(std::abs(warp.at("tempo").get<double>() - (8.0 * 60.0 * 48000.0 / ((8.0 * beat) + 1000.0))) < 1e-9);
	CHECK(warp.at("musical") == false);
	CHECK_THAT(reject(client, "clip.setWarp", {{"clip", loop.clip}, {"bars", 0}}), ContainsSubstring("length"));
	CHECK_THAT(reject(client, "clip.setWarp", {{"clip", loop.clip}, {"beatsPerBar", 0}}), ContainsSubstring("1 to 64"));

	// Auto Adjust needs hitpoints.
	CHECK_THAT(reject(client, "clip.autoAdjust", {{"clip", loop.clip}}), ContainsSubstring("hitpoints"));
	Json hitpoints = Json::array();
	for (const int64_t click : at)
		hitpoints.push_back({{"position", click - 120}, {"peak", -2.0}, {"intensity", 1.0}});
	run(client, "clip.setHitpoints", {{"clip", loop.clip}, {"hitpoints", hitpoints}});
	// From the first click to the end, two bars: the late click's beat is edited onto it, and the event's snap point
	// moves to the start of the section.
	CHECK_THAT(
		reject(client, "clip.autoAdjust", {{"clip", loop.clip}, {"event", 999}}), ContainsSubstring("no audio event"));
	warp = run(client, "clip.autoAdjust",
		{{"clip", loop.clip}, {"event", loop.event}, {"start", 380}, {"end", (8 * beat) + 380}})
			   .at("warp");
	CHECK(eventOf(client, loop.event).at("snapPoint") == 380);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Auto adjust");
	CHECK(std::abs(warp.at("tempo").get<double>() - 100.0) < 1e-9);
	CHECK(warp.at("gridStart") == 380);
	REQUIRE(warp.at("beats").size() == 1);
	CHECK(warp.at("beats").at(0) == Json{{"beat", 2}, {"frame", 380 + (2 * beat) + 1000}});

	// Manual Adjust.
	warp = run(client, "clip.adjustGrid", {{"clip", loop.clip}, {"mode", "start"}, {"frame", 400}}).at("warp");
	CHECK(warp.at("gridStart") == 400);
	CHECK(warp.at("beats").at(0).at("frame") == 400 + (2 * beat) + 1000); // moved with it
	warp = run(client, "clip.adjustGrid",
		{{"clip", loop.clip}, {"mode", "beat"}, {"beat", 5}, {"frame", 400 + (5 * beat) + 300}})
			   .at("warp");
	REQUIRE(warp.at("beats").size() == 2);
	// Set Bar Position at the second bar moves the beats edited after it with it.
	warp = run(client, "clip.adjustGrid",
		{{"clip", loop.clip}, {"mode", "bar"}, {"beat", 4}, {"frame", 400 + (4 * beat) + 100}})
			   .at("warp");
	REQUIRE(warp.at("beats").size() == 3);
	CHECK(warp.at("beats").at(1) == Json{{"beat", 4}, {"frame", 400 + (4 * beat) + 100}});
	// Beat 4 was between the edits of beats 2 and 5, at 400 + 4 * beat + 533: beat 5 moves by -433 with it.
	CHECK(warp.at("beats").at(2) == Json{{"beat", 5}, {"frame", 400 + (5 * beat) + 300 - 433}});
	warp = run(client, "clip.adjustGrid", {{"clip", loop.clip}, {"mode", "remove"}, {"beat", 5}}).at("warp");
	CHECK(warp.at("beats").size() == 2);
	CHECK_THAT(reject(client, "clip.adjustGrid", {{"clip", loop.clip}, {"mode", "remove"}, {"beat", 5}}),
		ContainsSubstring("isn't edited"));
	CHECK_THAT(reject(client, "clip.adjustGrid", {{"clip", loop.clip}, {"mode", "beat"}, {"beat", 3}, {"frame", 10}}),
		ContainsSubstring("must come after"));
	// Stretch Grid: the second bar at 4 * 24000 frames from the grid start makes 120 BPM, and drops the edits.
	warp = run(client, "clip.adjustGrid", {{"clip", loop.clip}, {"mode", "stretch"}, {"frame", 400 + (4 * g_quarter)}})
			   .at("warp");
	CHECK(std::abs(warp.at("tempo").get<double>() - 120.0) < 1e-9);
	CHECK(warp.at("beats").empty());
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Adjust grid");
}

TEST_CASE("an edited beat plays on the project's beat in musical mode", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 6}});
	// Clicks at 120 BPM, the third one 3000 frames late, and the beat edited onto it.
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}, {"gridStart", 1000}});
	run(client, "clip.adjustGrid", {{"clip", loop.clip}, {"mode", "beat"}, {"beat", 2}, {"frame", 52000}});
	// Beat 0 is at clip frame 1000, beat 2 at 52000: the clicks between play at 24000 / 25500 of their distance
	// from the grid start, those after it 3000 frames early, where the beats are.
	checkClicks(render(client, 4 * g_quarter), {1000.0, 1000.0 + (24000.0 * 24000.0 / 25500.0), 49000.0, 70000.0});
}

TEST_CASE("free warp markers move the audio between them", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");

	// The late click moves back onto its beat; the audio before and after stretches to fit.
	Json warp =
		run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}}).at("warp");
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Insert warp marker");
	CHECK(warp.at("markers") == Json::array({{{"position", 52000}, {"target", 49000}}}));
	CHECK(warp.at("musical") == false);
	checkClicks(render(client, 4 * g_quarter),
		{1000.0 * 49000.0 / 52000.0, 25000.0 * 49000.0 / 52000.0, 49000.0, 49000.0 + (21000.0 * 47000.0 / 44000.0)});

	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 25000}});
	warp = run(client, "clip.setWarpMarker", {{"clip", loop.clip}, {"position", 25000}, {"target", 24000}}).at("warp");
	CHECK(warp.at("markers").size() == 2);
	CHECK(warp.at("markers").at(0) == Json{{"position", 25000}, {"target", 24000}});
	CHECK_THAT(reject(client, "clip.setWarpMarker", {{"clip", loop.clip}, {"position", 25000}, {"target", 50000}}),
		ContainsSubstring("pass each other"));
	CHECK_THAT(
		reject(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 25000}}), ContainsSubstring("already"));
	CHECK_THAT(reject(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 0}}),
		ContainsSubstring("within the clip"));
	CHECK_THAT(reject(client, "clip.setWarpMarker", {{"clip", loop.clip}, {"position", 7}, {"target", 8}}),
		ContainsSubstring("no warp marker"));
	warp = run(client, "clip.removeWarpMarkers", {{"clip", loop.clip}, {"positions", {25000}}}).at("warp");
	CHECK(warp.at("markers").size() == 1);
	// Reset removes them all.
	warp = run(client, "clip.removeWarpMarkers", {{"clip", loop.clip}}).at("warp");
	CHECK(warp.at("markers").empty());
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Remove warp markers");
}

TEST_CASE("unstretching and flattening end real-time warping", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
	CHECK_THAT(reject(client, "event.flatten", {{"events", {loop.event}}}), ContainsSubstring("warped"));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 49000}, {"target", 50000}});
	run(client, "project.set", {{"tempo", 80.0}});
	const std::vector<float> warped = render(client, 6 * g_quarter);
	// The marker plays clip frame 49000 at 50000, then each quarter takes one and a half of the clip's.
	const auto at = [](double frame)
	{ return 1.5 * (frame < 49000.0 ? frame * 50000.0 / 49000.0 : 50000.0 + ((frame - 49000.0) * 46000.0 / 47000.0)); };
	const std::vector<double> expected{at(1000.0), at(25000.0), at(49000.0), at(73000.0)};
	checkClicks(warped, expected);

	SECTION("unstretch")
	{
		const Json result = run(client, "event.unstretch", {{"events", {loop.event}}});
		CHECK(result.at("clips") == Json::array({loop.clip}));
		CHECK(run(client, "history.get").at("steps").back().at("action") == "Unstretch audio");
		const Json warp = warpOf(client, loop.clip);
		CHECK(warp.at("musical") == false);
		CHECK(warp.at("markers").empty());
		CHECK(warp.at("tempo") == 120.0); // the definition stays
		checkClicks(render(client, 4 * g_quarter), {1000.0, 25000.0, 49000.0, 73000.0});
	}
	SECTION("flatten")
	{
		const Json result = run(client, "event.flatten", {{"events", {loop.event}}});
		CHECK(run(client, "history.get").at("steps").back().at("action") == "Flatten real-time processing");
		REQUIRE(result.at("clips").size() == 1);
		const auto clip = result.at("clips").at(0).get<ObjectId>();
		const Json event = eventOf(client, loop.event);
		CHECK(event.at("clip") == clip);
		CHECK(event.at("offset") == 0);
		CHECK(std::abs(event.at("length").get<int64_t>() - (int64_t{4} * 36000)) <= 1); // four quarters at 80 BPM
		CHECK(warpOf(client, clip).at("musical") == false);
		// It plays as it did, and no longer follows the tempo.
		const std::vector<float> flat = render(client, 6 * g_quarter);
		double difference = 0.0;
		for (size_t i = 0; i < flat.size(); ++i)
			difference = std::max(difference, static_cast<double>(std::abs(flat[i] - warped[i])));
		CHECK(difference < 1e-6);
		run(client, "project.set", {{"tempo", 120.0}});
		checkClicks(render(client, 6 * g_quarter), expected);
		// Undo plays the warped clip again.
		run(client, "history.undo");
		run(client, "history.undo");
		CHECK(eventOf(client, loop.event).at("clip") == loop.clip);
	}
}

TEST_CASE("a clip's warp is saved with the project", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}, {"preset", "drums"}, {"gridStart", 1000}});
	run(client, "clip.adjustGrid", {{"clip", loop.clip}, {"mode", "beat"}, {"beat", 2}, {"frame", 50000}});
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 25000}, {"target", 26000}});
	const Json warp = warpOf(client, loop.clip);
	const std::string file = (dir.path() / "warp.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(warpOf(client, loop.clip) == warp);
	CHECK(warp.at("preset") == "drums");
	CHECK(warp.at("beats").size() == 1);
	CHECK(warp.at("markers").size() == 1);
}

// Follow-ups of #884 (#887, #890).
TEST_CASE("warp markers that stretch or squeeze beyond the real-time range are refused", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	// 1:8 both ways: the first 8000 frames eight times as long, or 64000 frames in 8000.
	CHECK_THAT(reject(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 8000}, {"target", 64000}}),
		ContainsSubstring("4 times"));
	CHECK_THAT(reject(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 64000}, {"target", 8000}}),
		ContainsSubstring("4 times"));
	// The segment up to the clip's end counts too: 6000 frames in 1000.
	CHECK_THAT(reject(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 90000}, {"target", 95000}}),
		ContainsSubstring("4 times"));
	// 1:4 is within it; moving the marker beyond is refused.
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 16000}, {"target", 64000}});
	CHECK_THAT(reject(client, "clip.setWarpMarker", {{"clip", loop.clip}, {"position", 16000}, {"target", 80000}}),
		ContainsSubstring("4 times"));
	CHECK(warpOf(client, loop.clip).at("markers") == Json::array({{{"position", 16000}, {"target", 64000}}}));
}

TEST_CASE("the spectral presets stretch an event up to 100 times as it plays", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, sine(24000), "linear");
	CHECK_THAT(reject(client, "clip.setWarp", {{"clip", loop.clip}, {"window", 5}}), ContainsSubstring("window"));
	CHECK_THAT(reject(client, "clip.setWarp", {{"clip", loop.clip}, {"smear", 101}}), ContainsSubstring("smear"));
	CHECK_THAT(
		reject(client, "clip.setWarp", {{"clip", loop.clip}, {"formantShift", 25}}), ContainsSubstring("formantShift"));
	run(client, "clip.setWarp",
		{{"clip", loop.clip}, {"preset", "spectral"}, {"window", 60.0}, {"smear", 80.0}, {"formantShift", 0.0}});
	const auto resize = [&](int64_t delta)
	{
		run(client, "event.resize",
			{{"events", {loop.event}}, {"edge", "end"}, {"delta", delta}, {"mode", "timeStretch"}});
	};
	resize(int64_t{24000} * 19); // 20 times as long
	Json warp = warpOf(client, loop.clip);
	CHECK(warp.at("stretch") == 20.0);
	CHECK(warp.at("window") == 60.0);
	CHECK(warp.at("smear") == 80.0);
	const std::vector<float> played = render(client, 240000);
	for (const size_t at : {size_t{24000}, size_t{120000}, size_t{220000}})
	{
		CHECK(frequency(played, at) == 750.0);
		CHECK(std::abs(level(played, static_cast<int64_t>(at)) - level(played, 100000)) < 0.005);
	}
	// The same on every number of threads.
	for (const int threads : {2, 8})
	{
		run(client, "audio.setProcessing", {{"threads", threads}});
		CHECK(render(client, 240000) == played);
	}
	// No further than 100 times; the other presets reach 4 times.
	resize(int64_t{24000} * 200);
	CHECK(warpOf(client, loop.clip).at("stretch").get<double>() == Approx(100.0));
	CHECK_THAT(reject(client, "clip.setWarp", {{"clip", loop.clip}, {"preset", "quality"}}),
		ContainsSubstring("quality preset can stretch"));
	// Nor can flattening with another preset; a tenth of the event is enough to flatten.
	run(client, "audioEvent.set", {{"event", loop.event}, {"length", 2400}});
	CHECK_THAT(reject(client, "event.flatten", {{"events", {loop.event}}, {"preset", "quality"}}),
		ContainsSubstring("quality preset can stretch"));
	run(client, "event.flatten", {{"events", {loop.event}}});
	CHECK(std::abs(eventOf(client, loop.event).at("length").get<int64_t>() - 240000) <= 1);
	run(client, "history.undo");
	run(client, "history.undo");
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"preset", "smear"}});

	// The project keeps all of it.
	const std::string file = (dir.path() / "spectral.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	warp = warpOf(client, loop.clip);
	run(client, "project.load", {{"path", file}});
	CHECK(warpOf(client, loop.clip) == warp);
}

TEST_CASE("a warped event plays its clip fades where they play, also from inside them", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, sine(4 * g_quarter), "linear");
	run(client, "clip.setFades",
		{{"clip", loop.clip}, {"fadeIn", {{"length", 24000}, {"shape", "linear"}}},
			{"fadeOut", {{"length", 24000}, {"shape", "linear"}}}});
	// Clip frames 0 to 48000 play in 24000 samples, the rest one and a half times as long.
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 48000}, {"target", 24000}});
	// The event plays clip frames 12000 to 84000: it starts halfway into the fade in, which plays from 6000 samples
	// before its start to 6000 after it, and ends halfway into the fade out, from 54000 to 90000.
	run(client, "audioEvent.set", {{"event", loop.event}, {"offset", 12000}, {"length", 72000}});
	const std::vector<float> played = render(client, 72000);
	const double steady = level(played, 30000);
	REQUIRE(steady > 0.2);
	CHECK(std::abs((level(played, 600) / steady) - 0.6) < 0.08);
	CHECK(std::abs((level(played, 70200) / steady) - (19200.0 / 36000.0)) < 0.08);
}

TEST_CASE("flattening renders the clip fades and keeps the event fades as they played", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, sine(4 * g_quarter), "linear");
	run(client, "clip.setFades",
		{{"clip", loop.clip}, {"fadeIn", {{"length", 24000}, {"shape", "linear"}}},
			{"fadeOut", {{"length", 24000}, {"shape", "sCurve"}}}});
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 48000}, {"target", 24000}});
	run(client, "audioEvent.set", {{"event", loop.event}, {"offset", 12000}, {"length", 72000}});
	run(client, "audioEvent.setFades",
		{{"event", loop.event}, {"fadeIn", {{"length", 4800}}}, {"fadeOut", {{"length", 9600}}}});
	const std::vector<float> warped = render(client, 80000);
	run(client, "event.flatten", {{"events", {loop.event}}});
	const Json event = eventOf(client, loop.event);
	CHECK(event.at("fadeIn").at("length") == 4800);
	CHECK(event.at("fadeOut").at("length") == 9600);
	const std::vector<float> flat = render(client, 80000);
	double difference = 0.0;
	for (size_t i = 0; i < flat.size(); ++i)
		difference = std::max(difference, static_cast<double>(std::abs(flat[i] - warped[i])));
	CHECK(difference < 1e-5);
}

TEST_CASE("a failed flatten leaves no files behind", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	// A second warped clip whose file is gone: flattening its event fails after the first one's file is written.
	const std::string other = (dir.path() / "other.wav").u8string();
	test::writeWav(other, clicks({1000}, g_quarter));
	const Json media = run(client, "media.add", {{"path", other}}).at("media");
	const auto clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<ObjectId>();
	run(client, "clip.setWarp", {{"clip", clip}, {"musical", true}});
	const auto second = run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", clip}, {"position", 8 * g_quarter}, {"offset", 0}, {"length", g_quarter}})
							.at("event")
							.at("id")
							.get<ObjectId>();
	const std::string file = (dir.path() / "flatten.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	std::filesystem::remove(std::filesystem::u8path(other));
	reject(client, "event.flatten", {{"events", {loop.event, second}}});
	for (const auto& entry : std::filesystem::recursive_directory_iterator(dir.path()))
		CHECK(entry.path().filename().u8string().find("Flattened") == std::string::npos);
	CHECK(eventOf(client, loop.event).at("clip") == loop.clip);
}

TEST_CASE("flattening refuses an unsaved project without a folder to write into (#2001)", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "not a folder";
	REQUIRE(std::ofstream(file) << "a file");
	const test::TempFolderAt temporary(file); // and there is no settings folder
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	const Json before = run(client, "project.get");
	CHECK_THAT(reject(client, "event.flatten", {{"events", {loop.event}}}), ContainsSubstring("no folder"));
	CHECK(run(client, "project.get") == before);
}

TEST_CASE("timeline positions within a warped event go through its warp", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Clip frame 52000 plays at 49000.
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});

	// Fade In to Range Start, and Fade Out from Range End.
	run(client, "range.fades", {{"start", 0}, {"end", 49000}, {"tracks", {loop.track}}, {"fade", "in"}});
	// The event's own fades play from its edges in frames at the clip's sample rate (where they play: below).
	CHECK(eventOf(client, loop.event).at("fadeIn").at("length") == 49000);
	run(client, "range.fades", {{"start", 49000}, {"end", 96000}, {"tracks", {loop.track}}, {"fade", "out"}});
	CHECK(eventOf(client, loop.event).at("fadeOut").at("length") == (4 * g_quarter) - 49000);

	// A volume curve drawn from 49000 starts at clip frame 52000.
	run(client, "range.volumeCurve", {{"start", 49000}, {"end", 70000}, {"tracks", {loop.track}}, {"volume", -6.0}});
	bool found = false;
	const Json curve = eventOf(client, loop.event).at("volumeCurve");
	for (const Json& point : curve)
		found = found || (point.at("position") == 52000 && point.at("volume") == -6.0);
	CHECK(found);

	// Cut at the hitpoint at clip frame 52000: the piece after it starts at 49000.
	run(client, "clip.setHitpoints",
		{{"clip", loop.clip}, {"hitpoints", {{{"position", 52000}, {"peak", -2.0}, {"intensity", 1.0}}}}});
	const Json events = run(client, "event.fromHitpoints", {{"event", loop.event}, {"create", "events"}}).at("events");
	REQUIRE(events.size() == 2);
	const Json piece = eventOf(client, events.at(1).get<ObjectId>());
	CHECK(piece.at("offset") == 52000);
	CHECK(std::abs(piece.at("position").get<int64_t>() - 49000) <= 1);
}

TEST_CASE("fades to a range on a warped event play to the range", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Clip frame 52000 plays at 49000.
	const Loop loop = addLoop(client, dir, sine(4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});

	// Fade In to Range Start over 0 to 49000: full gain at 49000, half of it halfway there.
	run(client, "range.fades", {{"start", 0}, {"end", 49000}, {"tracks", {loop.track}}, {"fade", "in"}});
	std::vector<float> played = render(client, 4 * g_quarter);
	double steady = level(played, 70000);
	REQUIRE(steady > 0.2);
	CHECK(std::abs((level(played, 23900) / steady) - 0.5) < 0.015);
	CHECK(level(played, 49000) / steady > 0.98);

	// Fade Out from Range End at 49000: it starts falling there, half of it halfway to the event's end at 96000.
	run(client, "audioEvent.setFades", {{"event", loop.event}, {"fadeIn", {{"length", 0}}}});
	run(client, "range.fades", {{"start", 49000}, {"end", 96000}, {"tracks", {loop.track}}, {"fade", "out"}});
	played = render(client, 4 * g_quarter);
	steady = level(played, 20000);
	REQUIRE(steady > 0.2);
	CHECK(level(played, 47800) / steady > 0.98);
	CHECK(std::abs((level(played, 71900) / steady) - 0.5) < 0.015);
}

TEST_CASE("an event's fades fit into what a stretched warped event plays", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Four quarters at 120 BPM in musical mode, then the project goes to 60 BPM: the event plays twice its length.
	const Loop loop = addLoop(client, dir, sine(4 * g_quarter));
	run(client, "project.set", {{"tempo", 120.0}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	run(client, "project.set", {{"tempo", 60.0}});

	// Adjust Fades to Range inside it: both fades together take more than the event's length.
	run(client, "range.fades", {{"start", 90000}, {"end", 100000}, {"tracks", {loop.track}}, {"fade", "adjust"}});
	CHECK(eventOf(client, loop.event).at("fadeIn").at("length") == 90000);
	CHECK(eventOf(client, loop.event).at("fadeOut").at("length") == (8 * g_quarter) - 100000);

	// audioEvent.setFades checks them against the same length: a shape change keeps both.
	run(client, "audioEvent.setFades", {{"event", loop.event}, {"fadeIn", {{"shape", "sCurve"}}}});
	CHECK(eventOf(client, loop.event).at("fadeIn").at("shape") == "sCurve");
	CHECK(eventOf(client, loop.event).at("fadeIn").at("length") == 90000);
	CHECK_THAT(reject(client, "audioEvent.setFades", {{"event", loop.event}, {"fadeIn", {{"length", 100001}}}}),
		ContainsSubstring("192000 sample frames"));

	// Back at 120 BPM it plays its 96000 frames, less than the fades: they stay, a shape change and a shorter fade
	// still go, a longer one doesn't.
	run(client, "project.set", {{"tempo", 120.0}});
	run(client, "audioEvent.setFades", {{"event", loop.event}, {"fadeOut", {{"shape", "sCurve"}}}});
	CHECK(eventOf(client, loop.event).at("fadeOut").at("shape") == "sCurve");
	run(client, "audioEvent.setFades", {{"event", loop.event}, {"fadeIn", {{"length", 50000}}}});
	CHECK(eventOf(client, loop.event).at("fadeIn").at("length") == 50000);
	CHECK_THAT(reject(client, "audioEvent.setFades", {{"event", loop.event}, {"fadeIn", {{"length", 50001}}}}),
		ContainsSubstring("96000 sample frames"));
}

TEST_CASE("warp quantizing keeps the markers within the real-time range", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// The marker at 1000 plays nearest to the quarter at 0, but the 1000 frames before it can't play in less than
	// 250: it goes as near as it can.
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 1000}});
	run(client, "quantize.set", {{"preset", "1/4"}, {"settings", {{"warpQuantize", true}}}});
	run(client, "quantize.apply", {{"events", {loop.event}}});
	CHECK(warpOf(client, loop.clip).at("markers") == Json::array({{{"position", 1000}, {"target", 250}}}));
}

// Follow-ups of #968 (#1129).
TEST_CASE("warp quantizing leaves room for the markers after the one it moves", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Two markers 5 frames apart, 10 and 5 frames before the clip's end, both nearest to the quarter 2 frames after
	// it. The first goes only as far as leaves the two sections after it a quarter of their 5 frames each, so that
	// the second still finds a target between it and the end.
	const Loop loop = addLoop(client, dir, clicks({1000, 25000}, 47998), "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 47988}});
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 47993}});
	run(client, "quantize.set", {{"preset", "1/4"}, {"settings", {{"warpQuantize", true}}}});
	run(client, "quantize.apply", {{"events", {loop.event}}});
	CHECK(warpOf(client, loop.clip).at("markers") ==
		Json::array({{{"position", 47988}, {"target", 47994}}, {{"position", 47993}, {"target", 47996}}}));
}

TEST_CASE("a clip loaded with a section beyond the real-time range still takes edits elsewhere", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 50000}});
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 80000}, {"target", 82000}});
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 90000}, {"target", 92000}});
	const Loop other = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", other.clip}, {"position", 30000}, {"target", 31000}});

	// As in a project saved before the range was checked: the 6000 frames after the last marker play in 500.
	const std::string file = (dir.path() / "old.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& clip : extension.at("project").at("clips"))
		if (clip.at("id") == loop.clip)
			clip.at("warp").at("markers")[2]["target"] = 95500;
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	const Json old{{"position", 90000}, {"target", 95500}};
	REQUIRE(warpOf(client, loop.clip).at("markers")[2] == old);

	// Warp quantizing an event that ends before them: the marker at 50000 plays at 146000, nearest to the quarter at
	// 144000.
	const ObjectId event = run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", loop.clip}, {"position", 4 * g_quarter}, {"offset", 0}, {"length", 60000}})
							   .at("event")
							   .at("id")
							   .get<ObjectId>();
	run(client, "quantize.set", {{"preset", "1/4"}, {"settings", {{"warpQuantize", true}}}});
	run(client, "quantize.apply", {{"events", {event}}});
	Json markers = warpOf(client, loop.clip).at("markers");
	REQUIRE(markers.size() == 3);
	CHECK(markers[0] == Json{{"position", 50000}, {"target", 48000}});
	CHECK(markers[2] == old);

	// Pasting the other clip's marker, and inserting one.
	CHECK(run(client, "event.pasteWarpMarkers", {{"from", other.event}, {"events", {loop.event}}}).at("markers") == 1);
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 70000}});
	markers = warpOf(client, loop.clip).at("markers");
	CHECK(markers.size() == 5);
	CHECK(markers.back() == old);
	// The section itself is still checked when an edit changes it.
	CHECK_THAT(reject(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 93000}, {"target", 95600}}),
		ContainsSubstring("4 times"));
	// A marker inserted on it, its target rounded: 93001 plays at 95750.08 (#1266). Both its sections stay beyond the
	// range, as the section was.
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 93001}, {"target", 95750}});
	CHECK(warpOf(client, loop.clip).at("markers").size() == 6);

	// Another preset with the same range takes it, and one with a wider range, but then none with a narrower one.
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"preset", "drums"}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"preset", "spectral"}});
	CHECK_THAT(reject(client, "clip.setWarp", {{"clip", loop.clip}, {"preset", "quality"}}),
		ContainsSubstring("quality preset can stretch"));
}

// Follow-ups of #1273 (#1288).
TEST_CASE("a clip in musical mode loaded without a tempo takes the project's at its first event", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 100.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", 4 * g_ticksPerQuarter}, {"bpm", 140.0}, {"ramp", false}});
	const Loop loop = addLoop(client, dir, clicks({1000, 25000}, 48000));
	run(client, "audioEvent.set", {{"event", loop.event}, {"position", 8 * g_ticksPerQuarter}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}, {"tempo", 120.0}});

	// As in a file edited elsewhere: musical mode without a tempo, which commands and the DAWproject reader never
	// write. Without one its length in beats would change with the project's tempo, as a MIDI file import does.
	const std::string file = (dir.path() / "edited.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& clip : extension.at("project").at("clips"))
		if (clip.at("id") == loop.clip)
			clip.at("warp")["tempo"] = 0.0;
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	CHECK(warpOf(client, loop.clip).at("tempo") == 140.0);
}

// #1461: an event on an inactive track version plays the clip too, as soon as its version is active again.
TEST_CASE("a clip whose first event is on an inactive track version takes the tempo there", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 100.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", 4 * g_ticksPerQuarter}, {"bpm", 140.0}, {"ramp", false}});
	const Loop loop = addLoop(client, dir, clicks({1000, 25000}, 48000));
	run(client, "audioEvent.set", {{"event", loop.event}, {"position", 8 * g_ticksPerQuarter}});
	run(client, "trackVersion.add", {{"tracks", {loop.track}}}); // the event stays on the first version
	REQUIRE(run(client, "project.get").at("audioEvents").empty());

	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	CHECK(warpOf(client, loop.clip).at("tempo") == 140.0);
}

// Follow-ups of #1461 (#1534).
TEST_CASE("a clip's events on the active track versions decide its tempo over earlier ones on inactive versions",
	"[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 100.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", 4 * g_ticksPerQuarter}, {"bpm", 140.0}, {"ramp", false}});
	const Loop loop = addLoop(client, dir, clicks({1000, 25000}, 48000)); // at the start, where the tempo is 100
	run(client, "trackVersion.add", {{"tracks", {loop.track}}});          // the event stays on the first version
	run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", loop.clip}, {"position", 8 * g_ticksPerQuarter}, {"offset", 0},
			{"length", 48000}});

	// The event that plays keeps playing as it did, until the tempo changes.
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	CHECK(warpOf(client, loop.clip).at("tempo") == 140.0);
}

TEST_CASE("a clip in musical mode loaded without a tempo whose first event is on an inactive track version takes the "
		  "tempo there",
	"[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 100.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", 4 * g_ticksPerQuarter}, {"bpm", 140.0}, {"ramp", false}});
	const Loop loop = addLoop(client, dir, clicks({1000, 25000}, 48000));
	run(client, "audioEvent.set", {{"event", loop.event}, {"position", 8 * g_ticksPerQuarter}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}, {"tempo", 120.0}});
	run(client, "trackVersion.add", {{"tracks", {loop.track}}}); // the event stays on the first version

	// Without a tempo in the file, the inactive version's event is read before the clip takes the tempo there.
	const std::string file = (dir.path() / "edited.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& clip : extension.at("project").at("clips"))
		if (clip.at("id") == loop.clip)
			clip.at("warp")["tempo"] = 0.0;
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	REQUIRE(run(client, "project.get").at("audioEvents").empty());
	CHECK(warpOf(client, loop.clip).at("tempo") == 140.0);
}

// Follow-ups of #1129 (#1266).
TEST_CASE("a marker inserted next to a section at the limit of the real-time range may be off by its rounding only",
	"[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	// The first 4000 frames play in 1000, a quarter, and the first 1000 of the other clip in 4000.
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 4000}, {"target", 1000}});
	const Loop other = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", other.clip}, {"position", 1000}, {"target", 4000}});
	// A frame off the map: 8 frames in 1, which plays at 2, and 1 frame 5 times as long.
	CHECK_THAT(reject(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 8}, {"target", 1}}),
		ContainsSubstring("4 times"));
	CHECK_THAT(reject(client, "clip.addWarpMarker", {{"clip", other.clip}, {"position", 1}, {"target", 5}}),
		ContainsSubstring("4 times"));
	// Rounded onto the map: 9 frames in 2 for the 2.25 the map plays them in.
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 9}, {"target", 2}});
	CHECK(warpOf(client, loop.clip).at("markers") ==
		Json::array({{{"position", 9}, {"target", 2}}, {{"position", 4000}, {"target", 1000}}}));
}

TEST_CASE("Crossfade closes a gap and overlaps through the warp of warped events", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Clip frame f before 52000 plays at f * 49 / 52. Two events of the clip: 0 to 20000 and, at 40000, 30000 on.
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});
	const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {52000.0, 49000.0}, {96000.0, 96000.0}};
	const auto plays = [&map](double frame) { return engine::dsp::warpTarget(map, frame); };
	run(client, "audioEvent.set", {{"event", loop.event}, {"length", 20000}});
	const auto later = run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", loop.clip}, {"position", 40000}, {"offset", 30000}, {"length", 30000}})
						   .at("event")
						   .at("id")
						   .get<ObjectId>();

	run(client, "quantize.crossfade", {{"events", {loop.event, later}}, {"length", 10.0}});
	// The later event starts where the first one ended, its audio where it played: clip frame 30000 still at 40000.
	const Json second = eventOf(client, later);
	const auto offset = second.at("offset").get<double>();
	const auto start = second.at("position").get<double>();
	CHECK(std::abs(start - plays(20000.0)) <= 1.0);
	CHECK(std::abs(start + plays(30000.0) - plays(offset) - 40000.0) <= 1.5);
	// The first one goes on 10 ms (480 samples) into it, with a crossfade.
	const Json first = eventOf(client, loop.event);
	CHECK(std::abs(plays(first.at("length").get<double>()) - (start + 480.0)) <= 1.5);
	CHECK(second.at("crossfade").is_object());
}

TEST_CASE("snapping and Detect Silence in a warped event go through its warp", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Clip frame f before 52000 plays at f * 49 / 52. Silence but for a sine from 24000 to 72000, which crosses zero
	// at every 32nd frame.
	test::Audio audio = sine(4 * g_quarter);
	for (size_t i = 0; i < audio.samples.size(); ++i)
		if (i < 24000 || i >= 72000)
			audio.samples[i] = 0.0F;
	const Loop loop = addLoop(client, dir, audio, "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});

	SECTION("zero crossings")
	{
		// 24510 plays clip frame 26010.6; the crossing nearest to it is at 26016, which plays at 24515.
		const Json split =
			run(client, "event.split", {{"events", {loop.event}}, {"positions", {24510}}, {"zeroCrossing", true}});
		REQUIRE(split.at("events").size() == 1);
		const Json piece = eventOf(client, split.at("events").at(0).get<ObjectId>());
		CHECK(piece.at("offset") == 26016);
		CHECK(std::abs(piece.at("position").get<int64_t>() - 24515) <= 1);
	}
	SECTION("the snap point")
	{
		// 24500 plays clip frame 26000, and snapping finds it there.
		run(client, "event.setSnapPoint", {{"events", {loop.event}}, {"position", 24500}});
		CHECK(eventOf(client, loop.event).at("snapPoint") == 26000);
		run(client, "snap.set", {{"on", true}, {"type", "events"}});
		CHECK(run(client, "snap.position", {{"position", 24600}}).at("position") == 24500);
	}
	SECTION("Detect Silence's splits")
	{
		// The event that remains plays its audio where it played.
		const Json job = run(client, "event.stripSilence", {{"events", {loop.event}}, {"minimumClosed", 0}}).at("job");
		const Json done = test::waitForJob(client, job.at("id").get<uint64_t>());
		REQUIRE(done.at("state") == "done");
		const Json kept = done.at("result").at("events");
		REQUIRE(kept.size() == 1);
		const Json piece = eventOf(client, kept.at(0).get<ObjectId>());
		const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {52000.0, 49000.0}, {96000.0, 96000.0}};
		CHECK(std::abs(piece.at("offset").get<int64_t>() - 24000) <= 48);
		CHECK(std::abs(piece.at("position").get<double>() -
				  engine::dsp::warpTarget(map, piece.at("offset").get<double>())) <= 1.0);
	}
}

TEST_CASE("the sample editor selects the locators through the warp", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Clip frame 52000 plays at 49000, and 26000 at 24500.
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});
	run(client, "sampleEditor.open", {{"event", loop.event}});
	run(client, "transport.set", {{"left", 24500}, {"right", 49000}});
	const Json view = run(client, "sampleEditor.set", {{"select", "loop"}});
	CHECK(view.at("selectionStart") == 26000);
	CHECK(view.at("selectionEnd") == 52000);
}

TEST_CASE("Apply Fades of Strip Silence fit into what a squeezed warped event plays", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Four quarters at 120 BPM in musical mode, then the project goes to 240 BPM: the event plays half its length.
	const Loop loop = addLoop(client, dir, sine(4 * g_quarter));
	run(client, "project.set", {{"tempo", 120.0}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	run(client, "project.set", {{"tempo", 240.0}});

	// A second each asks for 48000 frames, half the event's length: each gets half of the 48000 it plays.
	const Json job =
		run(client, "event.stripSilence", {{"events", {loop.event}}, {"strip", false}, {"fades", 1000}}).at("job");
	REQUIRE(test::waitForJob(client, job.at("id").get<uint64_t>()).at("state") == "done");
	const Json event = eventOf(client, loop.event);
	CHECK(event.at("fadeIn").at("length") == 24000);
	CHECK(event.at("fadeOut").at("length") == 24000);
}

TEST_CASE("resizing a warped event with its contents keeps the edge that stays put", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
	run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});
	// Where the event ends: clip frames play where the marker puts them, from the event's position.
	const std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}, {52000.0, 49000.0}, {96000.0, 96000.0}};
	const auto end = [&client, &loop, &map]
	{
		const Json event = eventOf(client, loop.event);
		const auto offset = event.at("offset").get<double>();
		return event.at("position").get<double>() +
			engine::dsp::warpTarget(map, offset + event.at("length").get<double>()) -
			engine::dsp::warpTarget(map, offset);
	};

	SECTION("the end")
	{
		// The clip's last frame stays at the end, now at 76000.
		run(client, "event.resize",
			{{"events", {loop.event}}, {"edge", "end"}, {"delta", -20000}, {"mode", "moveContents"}});
		const Json event = eventOf(client, loop.event);
		CHECK(event.at("position") == 0);
		CHECK(event.at("offset").get<int64_t>() + event.at("length").get<int64_t>() == 4 * g_quarter);
		CHECK(std::abs(end() - 76000.0) <= 1.5);
	}
	SECTION("the start")
	{
		// The start goes to 20000 with the clip's first frame; the end stays at 96000.
		run(client, "event.resize",
			{{"events", {loop.event}}, {"edge", "start"}, {"delta", 20000}, {"mode", "moveContents"}});
		const Json event = eventOf(client, loop.event);
		CHECK(event.at("position") == 20000);
		CHECK(event.at("offset") == 0);
		CHECK(std::abs(end() - 96000.0) <= 1.5);
	}
}

// Sizing Applies Time Stretch (#2872).
TEST_CASE("an audio event sized with time stretch plays slower at the same pitch, also when loaded", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, sine(96000), GENERATE("linear", "musical"));
	const Json before = eventOf(client, loop.event);
	const Json resize = {{"events", {loop.event}}, {"edge", "end"}, {"delta", 96000}, {"mode", "timeStretch"}};
	run(client, "event.resize", resize);
	const auto check = [&client]
	{
		const std::vector<float> output = render(client, 200000);
		CHECK(std::abs(frequency(output, 40000) - 750.0) < 15.0);
		CHECK(std::abs(frequency(output, 150000) - 750.0) < 15.0);
		CHECK(level(output, 185000) > 0.2);
		CHECK(level(output, 194000) < 0.001);
	};
	check();
	const std::string file = (dir.path() / "stretched.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	run(client, "project.load", {{"path", file}});
	CHECK(warpOf(client, loop.clip).at("stretch") == 2.0);
	check();
	// Unstretch Audio ends it, as do an undo and, here, sizing it back.
	run(client, "event.resize",
		{{"events", {loop.event}}, {"edge", "end"}, {"delta", -96000}, {"mode", "timeStretch"}});
	CHECK(eventOf(client, loop.event) == before);
	run(client, "history.undo");
	run(client, "event.unstretch", {{"events", {loop.event}}});
	CHECK(eventOf(client, loop.event) == before);
}

TEST_CASE("time stretch adds to a clip's warp", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
	const Json longer = {
		{"events", {loop.event}}, {"edge", "end"}, {"ticks", 4 * g_ticksPerQuarter}, {"mode", "timeStretch"}};

	SECTION("free warp markers move with it and stay within the stretcher's range")
	{
		run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 13000}, {"target", 19000}});
		run(client, "event.resize", longer);
		const auto plays = [](double frame) { return 2.0 * (19000.0 + ((frame - 13000.0) * 77000.0 / 83000.0)); };
		checkClicks(render(client, 8 * g_quarter), {plays(25000.0), plays(49000.0), plays(73000.0)});
		// Sections that play up to 4 times as long, the stretch included.
		CHECK_THAT(reject(client, "clip.setWarpMarker", {{"clip", loop.clip}, {"position", 13000}, {"target", 27000}}),
			ContainsSubstring("4 times"));
		// 13000 frames play as 19000 without the stretch: it stops at 4 times those.
		run(client, "event.resize",
			{{"events", {loop.event}}, {"edge", "end"}, {"ticks", 100 * g_ticksPerQuarter}, {"mode", "timeStretch"}});
		CHECK(std::abs(warpOf(client, loop.clip).at("stretch").get<double>() - (52.0 / 19.0)) < 1e-6);
	}
	SECTION("in musical mode it stretches the beats, which follow the tempo")
	{
		run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
		run(client, "event.resize", longer);
		CHECK(warpOf(client, loop.clip).at("stretch") == 2.0);
		CHECK(eventOf(client, loop.event).at("playedLength") == 8 * g_quarter);
		run(client, "project.set", {{"tempo", 240.0}});
		CHECK(eventOf(client, loop.event).at("playedLength") == 4 * g_quarter);
		checkClicks(render(client, 4 * g_quarter), {1000.0, 25000.0, 49000.0, 73000.0});
	}
	SECTION("the range counts the warp markers times the tempo in musical mode")
	{
		run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
		run(client, "project.set", {{"tempo", 60.0}}); // twice as long
		// Twice as long again before the marker: 4 times.
		run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 16000}, {"target", 32000}});
		run(client, "event.resize", longer);
		CHECK(std::abs(warpOf(client, loop.clip).at("stretch").get<double>() - 1.0) < 1e-5);
		// The other way the markers count alone too: 80000 frames as 64000, to a quarter as long.
		run(client, "event.resize",
			{{"events", {loop.event}}, {"edge", "end"}, {"ticks", -3 * g_ticksPerQuarter}, {"mode", "timeStretch"}});
		CHECK(std::abs(warpOf(client, loop.clip).at("stretch").get<double>() - 0.3125) < 1e-5);
	}
	SECTION("musical mode turned on takes it into the clip's tempo")
	{
		run(client, "event.resize", longer);
		run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
		CHECK(warpOf(client, loop.clip).at("tempo") == 240.0);
		CHECK(warpOf(client, loop.clip).at("stretch") == 1.0);
		CHECK(eventOf(client, loop.event).at("playedLength") == 8 * g_quarter);
	}
	SECTION("Set Definition from Tempo keeps what plays")
	{
		run(client, "event.resize", longer);
		run(client, "event.setDefinitionFromTempo", {{"events", {loop.event}}});
		CHECK(warpOf(client, loop.clip).at("stretch") == 1.0);
		CHECK(std::abs(eventOf(client, loop.event).at("playedLength").get<double>() - (8.0 * g_quarter)) <= 2.0);
	}
}

TEST_CASE("the warped events' own media entries are no media files", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	reject(client, "media.peaks", {{"media", loop.event}, {"pixels", 10}});
	run(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}});
	CHECK_THAT(
		reject(client, "audition.start", {{"media", loop.event}, {"position", 0}}), ContainsSubstring("no media file"));
}

// Follow-ups of #887 (#965).
TEST_CASE("musical mode beyond the real-time range plays on the map after it", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	const Loop loop = addLoop(client, dir, clicks({1000, 25000, 49000, 73000}, 4 * g_quarter));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"tempo", 120.0}});
	// The first quarter at 15 BPM plays 8 times as long as the clip's, twice the real-time stretcher's range; the
	// clicks after it are where the map puts them all the same.
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 15.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", g_ticksPerQuarter}, {"bpm", 120.0}, {"ramp", false}});
	checkClicks(render(client, 11 * g_quarter),
		{(8.0 * g_quarter) + 1000.0, (9.0 * g_quarter) + 1000.0, (10.0 * g_quarter) + 1000.0});
}

TEST_CASE("a warped event's JSON has what it plays for and its fade room, announced when the tempo moves them",
	"[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	std::mutex mutex;
	std::vector<Json> changed;
	const engine::Listener listener(engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "audioEvent.changed")
				changed.push_back(event.data.at("event"));
		});
	// The event as last announced, and the announcements forgotten.
	const auto announced = [&](ObjectId id)
	{
		const std::scoped_lock lock(mutex);
		Json last;
		for (const Json& event : changed)
			if (event.at("id") == id)
				last = event;
		changed.clear();
		return last;
	};
	const Loop loop = addLoop(client, dir, clicks({1000}, 4 * g_quarter));
	CHECK(!eventOf(client, loop.event).contains("playedLength"));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"tempo", 120.0}});
	Json event = eventOf(client, loop.event);
	CHECK(event.at("playedLength") == 4 * g_quarter);
	CHECK(event.at("fadeRoom") == 4 * g_quarter);
	CHECK(announced(loop.event).at("playedLength") == 4 * g_quarter);

	// At 60 BPM it plays twice as long, and has twice the room for its fades.
	run(client, "project.set", {{"tempo", 60.0}});
	event = announced(loop.event);
	REQUIRE(event.is_object());
	CHECK(event.at("playedLength") == 8 * g_quarter);
	CHECK(event.at("fadeRoom") == 8 * g_quarter);
	CHECK(eventOf(client, loop.event).at("playedLength") == 8 * g_quarter);
	run(client, "history.undo");
	event = announced(loop.event);
	REQUIRE(event.is_object());
	CHECK(event.at("playedLength") == 4 * g_quarter);
	// A change of the event itself keeps them in what it announces.
	run(client, "audioEvent.set", {{"event", loop.event}, {"volume", -6.0}});
	event = announced(loop.event);
	REQUIRE(event.is_object());
	CHECK(event.at("playedLength") == 4 * g_quarter);

	// Out of musical mode they go.
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", false}});
	event = announced(loop.event);
	REQUIRE(event.is_object());
	CHECK(!event.contains("playedLength"));
	CHECK(!event.contains("fadeRoom"));
}

TEST_CASE("project.get reports each clip's definition tempo", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 100.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", 4 * g_ticksPerQuarter}, {"bpm", 140.0}, {"ramp", false}});
	const Loop loop = addLoop(client, dir, clicks({1000}, 48000));
	run(client, "audioEvent.set", {{"event", loop.event}, {"position", 8 * g_ticksPerQuarter}});
	const auto definitionTempo = [&]() { return byId(client, "clips", loop.clip).at("definitionTempo"); };
	// Without a tempo of its own, the project's at the clip's earliest playing event.
	CHECK(definitionTempo() == 140.0);
	run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", loop.clip}, {"position", 0}, {"offset", 0}, {"length", 48000}});
	CHECK(definitionTempo() == 100.0);
	// Its own tempo wins.
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}, {"tempo", 120.0}});
	CHECK(definitionTempo() == 120.0);
}

TEST_CASE("project.get reports each clip's definition tempo as definitionTempo does", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 100.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", 4 * g_ticksPerQuarter}, {"bpm", 140.0}, {"ramp", false}});
	const Loop loop = addLoop(client, dir, clicks({1000}, 48000));
	const ObjectId media = run(client, "project.get").at("media").at(0).at("id").get<ObjectId>();
	const auto addClip = [&]
	{ return run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>(); };
	// A clip with its own tempo.
	const ObjectId own = addClip();
	run(client, "clip.setWarp", {{"clip", own}, {"musical", true}, {"tempo", 120.0}});
	run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", own}, {"position", 12 * g_ticksPerQuarter}, {"offset", 0}, {"length", 48000}});
	// A clip without one, used by two events at different tempos: the earliest playing one decides.
	const ObjectId shared = addClip();
	run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", shared}, {"position", 8 * g_ticksPerQuarter}, {"offset", 0},
			{"length", 48000}});
	run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", shared}, {"position", 0}, {"offset", 0}, {"length", 48000}});
	// An unused clip: the project's tempo at its start.
	const ObjectId unused = addClip();
	const Json projectJson = run(client, "project.get");
	const engine::Project project = engine::projectFromJson(projectJson);
	REQUIRE(project.clips.size() == 4);
	const auto reportedTempo = [&](ObjectId id)
	{
		for (const Json& clip : projectJson.at("clips"))
			if (clip.at("id") == id)
				return clip.at("definitionTempo").get<double>();
		return 0.0;
	};
	for (const Json& clip : projectJson.at("clips"))
	{
		const ObjectId id = clip.at("id").get<ObjectId>();
		INFO("clip " << id);
		CHECK(clip.at("definitionTempo").get<double>() == engine::definitionTempo(project, project.clips.at(id)));
	}
	CHECK(reportedTempo(own) == 120.0);
	CHECK(reportedTempo(shared) == 100.0);
	CHECK(reportedTempo(unused) == 100.0);
}

TEST_CASE("definitionTempos walks the events once rather than once per clip", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	addLoop(client, dir, clicks({1000}, 48000));
	Json json = run(client, "project.get");
	const Json clipTemplate = json.at("clips").at(0);
	const Json eventTemplate = json.at("audioEvents").at(0);
	Json clips = Json::array();
	Json events = Json::array();
	constexpr int64_t count = 3000;
	for (int64_t i = 0; i < count; ++i)
	{
		Json clip = clipTemplate;
		clip["id"] = 100000 + i;
		clips.push_back(std::move(clip));
		Json event = eventTemplate;
		event["id"] = 200000 + i;
		event["clip"] = 100000 + i;
		event["position"] = (i % 8) * g_ticksPerQuarter;
		events.push_back(std::move(event));
	}
	json["clips"] = std::move(clips);
	json["audioEvents"] = std::move(events);
	const engine::Project project = engine::projectFromJson(json);
	REQUIRE(project.clips.size() == static_cast<size_t>(count));

	// Calling definitionTempo per clip walks the events once per clip, quadratically; definitionTempos must be much
	// faster on the same project. Each takes its best of three, so a runner that is busy for a moment doesn't count.
	double sum = 0.0;
	std::map<ObjectId, double> tempos;
	std::chrono::microseconds perClip{std::chrono::hours(1)};
	std::chrono::microseconds all{std::chrono::hours(1)};
	for (int round = 0; round < 3; ++round)
	{
		const auto perClipStarted = std::chrono::steady_clock::now();
		for (const auto& entry : project.clips)
			sum += engine::definitionTempo(project, entry.second);
		perClip = std::min(perClip,
			std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - perClipStarted));
		const auto allStarted = std::chrono::steady_clock::now();
		tempos = engine::definitionTempos(project);
		all = std::min(
			all, std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - allStarted));
	}
	CHECK(sum > 0.0);
	REQUIRE(tempos.size() == project.clips.size());
	for (const auto& [id, clip] : project.clips)
	{
		INFO("clip " << id);
		CHECK(tempos.at(id) == engine::definitionTempo(project, clip));
	}
	WARN("per clip: " << perClip.count() << " us, definitionTempos: " << all.count() << " us");
	CHECK(all < perClip / 2);
}

TEST_CASE("warped events reach other applications through DAWproject's Warps", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// Saves the project without GNUbase's entry and loads it, as from another application: its Warps element.
	const auto throughProjectXml = [&]()
	{
		const std::string file = (dir.path() / "warp.dawproject").u8string();
		run(client, "project.save", {{"path", file}, {"embedMedia", false}});
		std::map<std::string, std::string> entries = test::readZip(file);
		REQUIRE(entries.erase("gnubase.json") == 1);
		const std::string other = (dir.path() / "other.dawproject").u8string();
		test::writeZip(other, entries);
		run(client, "project.load", {{"path", other}});
		pugi::xml_document document;
		REQUIRE(document.load_string(entries.at("project.xml").c_str()));
		const pugi::xml_node warps = document.select_node("//Warps").node();
		REQUIRE(warps);
		CHECK(std::string(warps.attribute("contentTimeUnit").as_string()) == "seconds");
		CHECK(warps.child("Audio"));
		const Json project = run(client, "project.get");
		REQUIRE(project.at("audioEvents").size() == 1);
		return std::make_pair(std::string(warps.attribute("timeUnit").as_string()),
			warpOf(client, project.at("audioEvents").at(0).at("clip").get<ObjectId>()));
	};

	SECTION("musical mode in beats, still following the tempo")
	{
		// The clip at 60 BPM plays twice as fast at the project's 120.
		const Loop loop = addLoop(client, dir, clicks({1000, 49000, 97000, 145000}, 8 * g_quarter));
		run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
		run(client, "clip.setWarp", {{"clip", loop.clip}, {"tempo", 60.0}});
		const std::vector<double> fast{500.0, 24500.0, 48500.0, 72500.0};
		checkClicks(render(client, 4 * g_quarter), fast);
		const auto [unit, warp] = throughProjectXml();
		CHECK(unit == "beats");
		CHECK(warp.at("musical") == true);
		CHECK(std::abs(warp.at("tempo").get<double>() - 60.0) < 0.01);
		const Json event = run(client, "project.get").at("audioEvents").at(0);
		CHECK(std::abs(event.at("playedLength").get<double>() - (4.0 * g_quarter)) <= 1.0);
		checkClicks(render(client, 4 * g_quarter), fast);
		run(client, "project.set", {{"tempo", 60.0}});
		checkClicks(render(client, 8 * g_quarter), {1000.0, 49000.0, 97000.0, 145000.0});
	}

	SECTION("warp markers in seconds")
	{
		const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
		run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});
		const std::vector<double> moved{
			1000.0 * 49000.0 / 52000.0, 25000.0 * 49000.0 / 52000.0, 49000.0, 49000.0 + (21000.0 * 47000.0 / 44000.0)};
		checkClicks(render(client, 4 * g_quarter), moved);
		const auto [unit, warp] = throughProjectXml();
		CHECK(unit == "seconds");
		CHECK(warp.at("musical") == false);
		CHECK(!warp.at("markers").empty());
		checkClicks(render(client, 4 * g_quarter), moved);
	}

	// #2975.
	SECTION("a stretch of the whole clip in seconds")
	{
		const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
		run(client, "event.resize",
			{{"events", {loop.event}}, {"edge", "end"}, {"delta", 4 * g_quarter}, {"mode", "timeStretch"}});
		const std::vector<double> slow{2000.0, 50000.0, 104000.0, 146000.0};
		checkClicks(render(client, 8 * g_quarter), slow);
		const auto [unit, warp] = throughProjectXml();
		CHECK(unit == "seconds");
		CHECK(warp.at("stretch") == 2.0);
		CHECK(warp.at("markers").empty());
		CHECK(run(client, "project.get").at("audioEvents").at(0).at("playedLength") == 8 * g_quarter);
		checkClicks(render(client, 8 * g_quarter), slow);
	}

	SECTION("a stretch with warp markers in seconds")
	{
		const Loop loop = addLoop(client, dir, clicks({1000, 25000, 52000, 73000}, 4 * g_quarter), "linear");
		run(client, "clip.addWarpMarker", {{"clip", loop.clip}, {"position", 52000}, {"target", 49000}});
		run(client, "event.resize",
			{{"events", {loop.event}}, {"edge", "end"}, {"delta", 2 * g_quarter}, {"mode", "timeStretch"}});
		const std::vector<double> moved{1.5 * 1000.0 * 49000.0 / 52000.0, 1.5 * 25000.0 * 49000.0 / 52000.0,
			1.5 * 49000.0, 1.5 * (49000.0 + (21000.0 * 47000.0 / 44000.0))};
		checkClicks(render(client, 6 * g_quarter), moved);
		const Json warp = throughProjectXml().second;
		CHECK(warp.at("stretch") == 1.5);
		REQUIRE(warp.at("markers").size() == 1);
		CHECK(std::abs(warp.at("markers")[0].at("position").get<int64_t>() - 52000) <= 1);
		CHECK(std::abs(warp.at("markers")[0].at("target").get<int64_t>() - 49000) <= 1);
		checkClicks(render(client, 6 * g_quarter), moved);
	}

	SECTION("a stretched section of a clip in seconds")
	{
		const Loop loop = addLoop(client, dir, clicks({1000, 30000, 52000, 73000}, 4 * g_quarter), "linear");
		run(client, "audioEvent.set", {{"event", loop.event}, {"offset", g_quarter}, {"length", 2 * g_quarter}});
		run(client, "event.resize",
			{{"events", {loop.event}}, {"edge", "end"}, {"delta", g_quarter}, {"mode", "timeStretch"}});
		const std::vector<double> slow{1.5 * 6000.0, 1.5 * 28000.0};
		checkClicks(render(client, 3 * g_quarter), slow);
		const Json warp = throughProjectXml().second;
		CHECK(warp.at("stretch") == 1.5);
		CHECK(warp.at("markers").empty());
		CHECK(run(client, "project.get").at("audioEvents").at(0).at("offset") == g_quarter);
		checkClicks(render(client, 3 * g_quarter), slow);
	}

	SECTION("beats beyond the tempo range leave the event unwarped, and load promptly")
	{
		const Loop loop = addLoop(client, dir, clicks({1000, 49000, 97000, 145000}, 8 * g_quarter));
		run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
		const std::string file = (dir.path() / "warp.dawproject").u8string();
		run(client, "project.save", {{"path", file}, {"embedMedia", false}});
		std::map<std::string, std::string> entries = test::readZip(file);
		REQUIRE(entries.erase("gnubase.json") == 1);
		const std::string saved = entries.at("project.xml");
		// The Warp points (time, contentTime) and the clip's playStart and duration: a nearly flat last segment,
		// whose grid would go on for billions of beats, and times so large that a beat more is the same time.
		const std::vector<std::tuple<std::vector<std::pair<double, double>>, double, double>> cases{
			{{{0.0, 0.0}, {1.0, 0.5}, {2.0, 0.500000001}}, 0.0, 8.0},
			{{{1e17, -0.001}, {2e17, 1e16}}, 1.0000000000000016e17, 64.0},
			// The audio's start so far before it that its frame is no 64-bit number, and the end within it (#1184,
			// #1266).
			{{{0.0, 0.0}, {1.0, 1e300}}, -1.0, 1.0}};
		for (const auto& [points, playStart, duration] : cases)
		{
			pugi::xml_document document;
			REQUIRE(document.load_string(saved.c_str()));
			pugi::xml_node warps = document.select_node("//Warps").node();
			REQUIRE(warps);
			while (warps.remove_child("Warp"))
			{
			}
			for (const auto& [time, contentTime] : points)
			{
				pugi::xml_node warp = warps.append_child("Warp");
				warp.append_attribute("time") = time;
				warp.append_attribute("contentTime") = contentTime;
			}
			warps.parent().attribute("playStart").set_value(playStart);
			warps.parent().attribute("duration").set_value(duration);
			std::ostringstream xml;
			document.save(xml);
			entries["project.xml"] = xml.str();
			const std::string other = (dir.path() / "other.dawproject").u8string();
			test::writeZip(other, entries);
			const auto started = std::chrono::steady_clock::now();
			run(client, "project.load", {{"path", other}});
			CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(10));
			const Json project = run(client, "project.get");
			REQUIRE(project.at("audioEvents").size() == 1);
			CHECK(warpOf(client, project.at("audioEvents").at(0).at("clip").get<ObjectId>()).at("musical") == false);
		}
	}
}

// #2975: from 1 to 3 s and 2 to 4 s, stretched to double length in their part, they play from 1 to 5 s and 3 to 7 s.
TEST_CASE("project.xml has the crossfade of stretched events as long as they overlap", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	constexpr int64_t second = 48000;
	const Loop loop = addLoop(client, dir, sine(8 * second), "linear");
	run(client, "audioEvent.set", {{"event", loop.event}, {"position", second}, {"length", 2 * second}});
	const Json next = run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", loop.clip}, {"position", 2 * second}, {"offset", 4 * second},
			{"length", 2 * second}})
						  .at("event")
						  .at("id");
	run(client, "crossfade.set", {{"from", loop.event}, {"to", next}});
	const Json part = run(client, "event.glue", {{"events", {loop.event, next}}}).at("event");
	run(client, "event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", 3 * second}, {"mode", "timeStretch"}});
	const std::string file = (dir.path() / "crossfade.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	pugi::xml_document document;
	const std::string xml = test::readZip(file).at("project.xml");
	REQUIRE(document.load_string(xml.c_str()));
	std::vector<double> fades;
	for (const pugi::xpath_node& node : document.select_nodes("//Clip[Warps]"))
		for (const char* fade : {"fadeInTime", "fadeOutTime"})
			fades.push_back(node.node().attribute(fade).as_double());
	REQUIRE(fades.size() == 4);
	CHECK(fades[0] == 0.0);
	CHECK(std::abs(fades[1] - 2.0) < 1e-3);
	CHECK(std::abs(fades[2] - 2.0) < 1e-3);
	CHECK(fades[3] == 0.0);
}

// Follow-ups of #965 (#1183).
TEST_CASE("imported events of a file with the same Warps share its clip and keep the fades they play", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	// At 240 BPM in musical mode the clip's 48000 frames play for 96000 at the project's 120: room for a fade in of
	// 60000, longer than the clip.
	const Loop loop = addLoop(client, dir, clicks({1000, 25000}, 2 * g_quarter));
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"tempo", 240.0}});
	run(client, "audioEvent.setFades", {{"event", loop.event}, {"fadeIn", {{"length", 60000}}}});
	run(client, "audioEvent.add",
		{{"track", loop.track}, {"clip", loop.clip}, {"position", 8 * g_ticksPerQuarter}, {"offset", 0},
			{"length", 2 * g_quarter}});
	const std::string file = (dir.path() / "warp.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = (dir.path() / "other.dawproject").u8string();
	test::writeZip(other, entries);
	run(client, "project.load", {{"path", other}});

	const Json project = run(client, "project.get");
	REQUIRE(project.at("audioEvents").size() == 2);
	REQUIRE(project.at("clips").size() == 1);
	const Json& clip = project.at("clips")[0];
	CHECK(clip.at("warp").at("musical") == true);
	CHECK(std::abs(clip.at("warp").at("tempo").get<double>() - 240.0) < 0.01);
	for (const Json& event : project.at("audioEvents"))
	{
		CHECK(event.at("clip") == clip.at("id"));
		if (event.at("position") == 0)
			CHECK(std::abs(event.at("fadeIn").at("length").get<int64_t>() - 60000) <= 1);
	}
}

TEST_CASE("the disk thread keeps up with several warped events on the quality preset", "[integration][realtime]")
{
#ifdef GNUBASE_SANITIZED
	SKIP("sanitizer builds are too slow to keep up in real time");
#endif
	const test::TempDir dir;
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 6}});
	// Four tracks, each with an event of a loop at 90 BPM that musical mode stretches to the project's 120: a Debug
	// build keeps up with them on a busy machine, though not with 8 (docs/features/warp.md).
	const Loop loop = addLoop(client, dir, sine(int64_t{4} * 48000));
	for (int i = 1; i < 4; ++i)
	{
		const Json track = run(client, "track.add", {{"type", "audio"}, {"channels", 1}}).at("track").at("id");
		run(client, "audioEvent.add",
			{{"track", track}, {"clip", loop.clip}, {"position", 0}, {"offset", 0}, {"length", 4 * 48000}});
	}
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"musical", true}});
	run(client, "clip.setWarp", {{"clip", loop.clip}, {"tempo", 90.0}});
	CHECK(warpOf(client, loop.clip).at("preset") == "quality");
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.start");
	constexpr int64_t frames = int64_t{2} * 48000;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (
		run(client, "audio.get").at("position").get<int64_t>() < frames && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	run(client, "audio.stop");
	const Json audio = run(client, "audio.get");
	CHECK(audio.at("position").get<int64_t>() >= frames);
	CHECK(audio.at("playbackDropouts") == 0);
}
