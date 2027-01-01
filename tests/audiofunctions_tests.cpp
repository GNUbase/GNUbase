// SPDX-License-Identifier: GPL-3.0-or-later
// The audio functions (#147, docs/features/audio-functions.md): Detect Silence, the spectrum and the statistics of
// reference signals whose values are known, and the commands that process events with them.
// tests/audiofunctions_ui_tests.cpp drives their dialogs in the app.
#include "engine/analysis/statistics.h"
#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr double g_pi = 3.14159265358979323846;
	constexpr int g_rate = 48000;

	// Audio of seconds at 48 kHz, each channel the value of signal(channel, seconds) at each frame.
	test::Audio make(double seconds, int channels, const std::function<double(int, double)>& signal)
	{
		test::Audio audio;
		audio.sampleRate = g_rate;
		audio.channels = channels;
		const auto frames = static_cast<size_t>(std::llround(seconds * g_rate));
		audio.samples.resize(frames * static_cast<size_t>(channels));
		for (size_t i = 0; i < frames; ++i)
			for (int c = 0; c < channels; ++c)
				audio.samples[(i * static_cast<size_t>(channels)) + static_cast<size_t>(c)] =
					static_cast<float>(signal(c, static_cast<double>(i) / g_rate));
		return audio;
	}

	double sine(double frequency, double amplitude, double t)
	{
		return amplitude * std::sin(2.0 * g_pi * frequency * t);
	}

	// A 1 kHz tone of amplitude 0.5 (-6 dBFS) from 0.5 to 1.5 seconds and one of 0.25 (-12 dBFS) from 2 to 2.5
	// seconds, in three seconds.
	test::Audio tones()
	{
		return make(3.0, 1,
			[](int, double t)
			{
				if (t >= 0.5 && t < 1.5)
					return sine(1000.0, 0.5, t - 0.5);
				if (t >= 2.0 && t < 2.5)
					return sine(1000.0, 0.25, t - 2.0);
				return 0.0;
			});
	}

	std::vector<engine::analysis::Section> sections(
		const test::Audio& audio, const engine::analysis::SilenceSettings& settings)
	{
		engine::analysis::SilenceDetector detector(audio.sampleRate, audio.channels, settings);
		// In blocks that don't divide the sections, as files are read.
		for (size_t frame = 0; frame < audio.frames(); frame += 1000)
			detector.feed(audio.samples.data() + (frame * static_cast<size_t>(audio.channels)),
				std::min<size_t>(1000, audio.frames() - frame));
		return detector.finish();
	}

	int64_t at(double seconds)
	{
		return std::llround(seconds * g_rate);
	}

	// Whether sections are those from and to, each within a millisecond.
	bool near(
		const std::vector<engine::analysis::Section>& found, const std::vector<std::pair<double, double>>& expected)
	{
		if (found.size() != expected.size())
			return false;
		for (size_t i = 0; i < found.size(); ++i)
			if (std::abs(found[i].start - at(expected[i].first)) > 48 ||
				std::abs(found[i].end - at(expected[i].second)) > 48)
				return false;
		return true;
	}

	struct Fixture
	{
		Json call(const std::string& command, const Json& parameters = Json::object(),
			std::chrono::milliseconds timeout = std::chrono::seconds(10))
		{
			const engine::Result result = client.call(command, parameters, timeout);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			if (command != "clip.statistics" && command != "clip.estimatePitch" && command != "clip.spectrum" &&
				command != "clip.detectSilence" && command != "event.stripSilence" &&
				command != "clip.addSilenceRegions")
				return result.value;
			const Json job = test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job);
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}

		std::string fails(const std::string& command, const Json& parameters)
		{
			const engine::Result result = client.call(command, parameters);
			if (!result.ok())
				return result.error;
			const Json job = test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			REQUIRE(job.at("state") == "failed");
			return job.at("error").get<std::string>();
		}

		// A clip of audio, and an event that plays all of it on a linear audio track from one second.
		int64_t add(const test::Audio& audio, const std::string& name)
		{
			const std::string file = (dir.path() / (name + ".wav")).u8string();
			test::writeWav(file, audio);
			const Json media = call("media.add",
				{{"path", file}, {"sampleRate", audio.sampleRate}, {"channels", audio.channels},
					{"length", static_cast<int64_t>(audio.frames())}})
								   .at("media");
			clip = call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
			if (track == 0)
				track =
					call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<int64_t>();
			event = call("audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", g_rate}, {"offset", 0},
					{"length", static_cast<int64_t>(audio.frames())}})
						.at("event")
						.at("id")
						.get<int64_t>();
			return clip;
		}

		Json statistics(const test::Audio& audio)
		{
			// The loudness test signals are long: under ThreadSanitizer, measuring one can outlast the usual limit.
			return call("clip.statistics", {{"clip", add(audio, "statistics")}}, std::chrono::minutes(2));
		}

		test::TempDir dir;
		engine::Engine engine;
		engine::Client client{engine};
		int64_t track = 0;
		int64_t clip = 0;
		int64_t event = 0;
	};

	// Makes the float WAV file at path, with channels channels, a WAVEFORMATEXTENSIBLE one with the speaker mask in its
	// fmt chunk, keeping its samples.
	void maskWave(const std::filesystem::path& path, uint32_t channels, uint32_t mask)
	{
		std::ifstream input(path, std::ios::binary);
		const std::string original((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
		input.close();
		const auto data = original.find("data");
		REQUIRE(data != std::string::npos);
		std::ofstream output(path, std::ios::binary | std::ios::trunc);
		const auto integer = [&output](uint32_t value, int bytes)
		{
			for (int i = 0; i < bytes; ++i)
				output.put(static_cast<char>((value >> (8 * i)) & 0xff));
		};
		output.write("RIFF", 4);
		integer(static_cast<uint32_t>(52 + original.size() - data), 4);
		output.write("WAVEfmt ", 8);
		integer(40, 4);
		integer(0xfffe, 2);
		integer(channels, 2);
		integer(g_rate, 4);
		integer(g_rate * channels * 4, 4);
		integer(channels * 4, 2);
		integer(32, 2);
		integer(22, 2);
		integer(32, 2);
		integer(mask, 4);
		integer(3, 4); // IEEE float subformat GUID
		integer(0x00100000, 4);
		integer(0xaa000080, 4);
		integer(0x719b3800, 4);
		output.write(original.data() + data, static_cast<std::streamsize>(original.size() - data));
		output.close();
	}

	double number(const Json& value)
	{
		REQUIRE(value.is_number());
		return value.get<double>();
	}
}

TEST_CASE("Strip Silence limits processing to the sample editor range", "[integration]")
{
	Fixture f;
	f.add(tones(), "range");
	const Json before = f.call("project.get");
	f.call("event.stripSilence", {{"events", {f.event}}, {"start", at(1.75)}, {"end", at(2.75)}, {"regions", true}});
	const Json after = f.call("project.get");
	CHECK(after.at("clips")[0].at("regions").size() == 1);
	bool prefix = false;
	bool suffix = false;
	for (const auto& event : after.at("audioEvents"))
	{
		prefix = prefix || (event.at("offset") == 0 && event.at("length") == at(1.75));
		suffix = suffix || (event.at("offset") == at(2.75) && event.at("length") == at(0.25));
	}
	CHECK(prefix);
	CHECK(suffix);
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
	CHECK(!f.client.call("event.stripSilence", {{"events", {f.event}}, {"start", at(2)}, {"end", at(1)}}).ok());
}

TEST_CASE("Strip Silence keeps sounding range edges joined and preserves outside fades", "[integration]")
{
	bool gap = false;
	SECTION("A continuous tone keeps its event and original outer fades")
	{
	}
	SECTION("A gap creates fades only at its two edges")
	{
		gap = true;
	}
	Fixture f;
	f.add(make(3.0, 1, [gap](int, double t)
			  { return gap && t >= 1.25 && t < 1.75 ? 0.0 : 0.5 * std::cos(2.0 * g_pi * 1000.0 * t); }),
		"range-tone");
	f.call("audioEvent.setFades", {{"event", f.event}, {"fadeIn", {{"length", 96}}}, {"fadeOut", {{"length", 144}}}});
	const Json before = f.call("project.get");
	f.call("event.stripSilence",
		{{"events", {f.event}}, {"start", at(0.5)}, {"end", at(2.5)}, {"minimumClosed", 0}, {"fades", 5},
			{"regions", true}});
	const Json after = f.call("project.get");
	const Json& events = after.at("audioEvents");
	REQUIRE(events.size() == (gap ? 2 : 1));
	if (!gap)
		CHECK(events == before.at("audioEvents"));
	else
		for (const auto& event : events)
		{
			const auto start = event.at("offset").get<int64_t>();
			const auto end = start + event.at("length").get<int64_t>();
			if (start == 0)
			{
				CHECK(std::abs(end - at(1.25)) <= 48);
				CHECK(event.at("fadeIn").at("length") == 96);
				CHECK(event.at("fadeOut").at("length") == 240);
			}
			else
			{
				CHECK(std::abs(start - at(1.75)) <= 48);
				CHECK(end == at(3.0));
				CHECK(event.at("fadeIn").at("length") == 240);
				CHECK(event.at("fadeOut").at("length") == 144);
			}
		}
	const Json& regions = after.at("clips")[0].at("regions");
	REQUIRE(regions.size() == (gap ? 2 : 1));
	CHECK(regions.front().at("start") == at(0.5));
	CHECK(regions.back().at("end") == at(2.5));
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
	f.call("history.redo");
	CHECK(f.call("project.get") == after);
}

TEST_CASE("Strip Silence fades original edges when processing the whole event", "[integration]")
{
	Fixture f;
	f.add(make(3.0, 1,
			  [](int, double t) { return t >= 1.25 && t < 1.75 ? 0.0 : 0.5 * std::cos(2.0 * g_pi * 1000.0 * t); }),
		"whole-tone");
	f.call("audioEvent.setFades", {{"event", f.event}, {"fadeIn", {{"length", 96}}}, {"fadeOut", {{"length", 144}}}});
	const Json before = f.call("project.get");
	f.call("event.stripSilence", {{"events", {f.event}}, {"minimumClosed", 0}, {"fades", 5}});
	const Json after = f.call("project.get");
	const Json& events = after.at("audioEvents");
	REQUIRE(events.size() == 2);
	CHECK(events.front().at("offset") == 0);
	CHECK(events.back().at("offset").get<int64_t>() + events.back().at("length").get<int64_t>() == at(3.0));
	for (const auto& event : events)
	{
		CHECK(event.at("fadeIn").at("length") == 240);
		CHECK(event.at("fadeOut").at("length") == 240);
	}
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
	f.call("history.redo");
	CHECK(f.call("project.get") == after);
}

TEST_CASE("Detect Silence finds the tones of a signal, with its thresholds, minimum times and rolls", "[unit]")
{
	engine::analysis::SilenceSettings settings;
	settings.minimumClosed = 0.0; // the tones' zero crossings don't close a section
	CHECK(near(sections(tones(), settings), {{0.5, 1.5}, {2.0, 2.5}}));

	// The quieter tone doesn't reach an open threshold of -10 dBFS.
	settings.openThreshold = -10.0;
	CHECK(near(sections(tones(), settings), {{0.5, 1.5}}));

	// Between the thresholds a sound keeps a section open that it doesn't open: a tone at -25 dBFS after a loud one.
	settings = {};
	const test::Audio tail = make(2.0, 1,
		[](int, double t)
		{
			if (t < 0.5)
				return sine(500.0, 0.5, t);
			if (t < 1.0)
				return sine(500.0, 0.056, t);
			if (t >= 1.5)
				return sine(500.0, 0.056, t);
			return 0.0;
		});
	CHECK(near(sections(tail, settings), {{0.0, 1.0}}));

	// A section stays open for at least the minimum time open, and nothing opens within the minimum time closed after
	// a section: the sound at 0.35 s opens 100 ms after the section that closed at 0.3 s, the click of 5 ms stays open
	// for 10 ms.
	const test::Audio gaps = make(1.0, 2,
		[](int channel, double t)
		{
			if (channel == 1 && t >= 0.1 && t < 0.3)
				return sine(440.0, 0.5, t); // the right channel opens as well
			if (channel == 0 && t >= 0.35 && t < 0.6)
				return sine(440.0, 0.5, t);
			if (channel == 0 && t >= 0.8 && t < 0.805)
				return 0.9; // a click of 5 ms
			return 0.0;
		});
	settings.minimumClosed = 0.1;
	settings.minimumOpen = 0.01;
	CHECK(near(sections(gaps, settings), {{0.1, 0.3}, {0.4, 0.6}, {0.8, 0.81}}));
	settings.minimumClosed = 0.03;
	settings.minimumOpen = 0.0;
	CHECK(near(sections(gaps, settings), {{0.1, 0.3}, {0.35, 0.6}, {0.8, 0.805}}));

	// Pre-roll and post-roll widen the sections, within the audio, and join those that then overlap.
	settings.minimumOpen = 0.01;
	settings.preRoll = 0.2;
	settings.postRoll = 0.1;
	CHECK(near(sections(gaps, settings), {{0.0, 0.91}}));

	// A sound within the minimum time open joins the section: a second click 35 ms after the first.
	const test::Audio clicks =
		make(1.0, 1, [](int, double t) { return (t >= 0.5 && t < 0.505) || (t >= 0.54 && t < 0.545) ? 0.9 : 0.0; });
	settings = {};
	settings.minimumOpen = 0.05;
	CHECK(near(sections(clicks, settings), {{0.5, 0.55}}));

	// Silence has no sections.
	CHECK(sections(make(1.0, 1, [](int, double) { return 0.0; }), {}).empty());
}

TEST_CASE(
	"clip.detectSilence and event.stripSilence split events at the sounds and add regions, as one undo step", "[unit]")
{
	Fixture f;
	const int64_t clip = f.add(tones(), "tones");
	const Json parameters = {{"clip", clip}, {"minimumClosed", 0}};
	Json found = f.call("clip.detectSilence", parameters);
	REQUIRE(found.at("sections").size() == 2);
	CHECK(std::abs(found.at("sections").at(1).at("end").get<int64_t>() - at(2.5)) <= 48);

	// Within a range of the clip, in its frames.
	Json range = parameters;
	range.update({{"start", at(1.0)}, {"end", at(2.2)}});
	found = f.call("clip.detectSilence", range).at("sections");
	REQUIRE(found.size() == 2);
	CHECK(std::abs(found.at(0).at("start").get<int64_t>() - at(1.0)) <= 48);
	CHECK(std::abs(found.at(0).at("end").get<int64_t>() - at(1.5)) <= 48);
	CHECK(std::abs(found.at(1).at("end").get<int64_t>() - at(2.2)) <= 48);

	CHECK_THAT(f.fails("clip.detectSilence", {{"clip", clip}, {"openThreshold", -40}, {"closeThreshold", -30}}),
		ContainsSubstring("closeThreshold must not be higher"));
	CHECK_THAT(f.fails("clip.detectSilence", {{"clip", clip}, {"start", 10}, {"end", 5}}),
		ContainsSubstring("start before end"));
	CHECK_THAT(f.fails("clip.detectSilence", {{"clip", clip}, {"preRoll", -1}}), ContainsSubstring("preRoll"));

	// Strip Silence, Add as Regions and Apply Fades.
	const Json processed = f.call("event.stripSilence",
		{{"events", {f.event}}, {"minimumClosed", 0}, {"regions", true}, {"regionName", "Take"}, {"autoNumberStart", 3},
			{"fades", 5}});
	CHECK(processed.at("sections") == 2);
	REQUIRE(processed.at("events").size() == 2);
	REQUIRE(processed.at("regions").size() == 2);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Detect silence");
	const Json project = f.call("project.get");
	REQUIRE(project.at("audioEvents").size() == 2);
	const Json first = project.at("audioEvents").at(0);
	CHECK(std::abs(first.at("offset").get<int64_t>() - at(0.5)) <= 48);
	CHECK(std::abs(first.at("length").get<int64_t>() - at(1.0)) <= 96);
	CHECK(first.at("fadeIn").at("length") == 240);
	CHECK(first.at("fadeOut").at("length") == 240);
	const Json regions = project.at("clips").at(0).at("regions");
	REQUIRE(regions.size() == 2);
	CHECK(regions.at(0).at("name") == "Take 3");
	CHECK(regions.at(1).at("name") == "Take 4");
	CHECK(regions.at(1).at("start") == project.at("audioEvents").at(1).at("offset"));

	f.call("history.undo");
	CHECK(f.call("project.get").at("audioEvents").size() == 1);
	CHECK(f.call("project.get").at("clips").at(0).at("regions").empty());

	// Regions alone leave the event as it is.
	const Json marked = f.call("event.stripSilence", {{"events", {f.event}}, {"strip", false}, {"regions", true}});
	CHECK(marked.at("events") == Json{f.event});
	CHECK(f.call("project.get").at("clips").at(0).at("regions").at(0).at("name") == "Region 1");
	CHECK(f.call("project.get").at("audioEvents").size() == 1);

	f.add(make(1.0, 1, [](int, double) { return 0.0; }), "silence");
	CHECK_THAT(f.fails("event.stripSilence", {{"events", {f.event}}}), ContainsSubstring("is silent"));
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	CHECK_THAT(f.fails("event.stripSilence", {{"events", {f.event}}}), ContainsSubstring("is locked"));
	CHECK_THAT(f.fails("event.stripSilence", {{"events", {999}}}), ContainsSubstring("no audio event 999"));
}

TEST_CASE("clip.statistics measures reference signals", "[unit]")
{
	Fixture f;

	SECTION("a sine: levels, RMS as AES17 has it, pitch and floating point samples")
	{
		const Json result = f.statistics(make(1.0, 1, [](int, double t) { return sine(1000.0, 0.5, t); }));
		CHECK(result.at("sampleRate") == g_rate);
		CHECK(result.at("frames") == g_rate);
		const Json channel = result.at("channels").at(0);
		CHECK(number(channel.at("maxSample")) == Approx(0.5).margin(1e-4));
		CHECK(number(channel.at("minSample")) == Approx(-0.5).margin(1e-4));
		CHECK(number(channel.at("peakDb")) == Approx(-6.02).margin(0.01));
		CHECK(number(channel.at("minSampleDb")) == Approx(-6.02).margin(0.01));
		CHECK(number(channel.at("truePeakDb")) == Approx(-6.02).margin(0.05));
		CHECK(number(channel.at("averageRms")) == Approx(-6.02).margin(0.01));
		CHECK(number(channel.at("maxRms")) == Approx(-6.02).margin(0.01));
		CHECK(number(result.at("maxRmsAllChannels")) == Approx(-6.02).margin(0.01));
		CHECK(number(channel.at("pitch")) == Approx(1000.0).margin(1.0));
		CHECK(std::abs(number(channel.at("dcOffset"))) < 1e-6);
		CHECK(channel.at("bitDepth") == 32);
	}

	SECTION("between the samples: a sine at a quarter of the sample rate, its samples 3 dB below its peak")
	{
		const Json channel = f.statistics(make(1.0, 1, [](int, double t)
											  { return std::sin((2.0 * g_pi * 12000.0 * t) + (g_pi / 4.0)); }))
								 .at("channels")
								 .at(0);
		CHECK(number(channel.at("peakDb")) == Approx(-3.01).margin(0.01));
		// Within the tolerance of EBU Tech 3341's true peak tests.
		CHECK(number(channel.at("truePeakDb")) >= -0.4);
		CHECK(number(channel.at("truePeakDb")) <= 0.2);
	}

	SECTION("DC offset, bit depth and maximum RMS")
	{
		// 16-bit samples with an offset of 0.1, and a louder 100 ms in the right channel.
		const Json result = f.statistics(make(1.0, 2,
			[](int channel, double t)
			{
				double value = 0.1 + sine(100.0, 0.2, t);
				if (channel == 1)
					value = t >= 0.5 && t < 0.6 ? sine(100.0, 0.8, t) : sine(100.0, 0.1, t);
				return std::round(value * 32768.0) / 32768.0;
			}));
		const Json left = result.at("channels").at(0);
		CHECK(number(left.at("dcOffset")) == Approx(0.1).margin(1e-4));
		CHECK(number(left.at("dcOffsetPercent")) == Approx(10.0).margin(0.01));
		CHECK(number(left.at("dcOffsetDb")) == Approx(-20.0).margin(0.01));
		CHECK(left.at("bitDepth") == 16);
		const Json right = result.at("channels").at(1);
		CHECK(number(right.at("maxRms")) == Approx(20.0 * std::log10(0.8)).margin(0.05));
		CHECK(number(result.at("maxRmsAllChannels")) == Approx(20.0 * std::log10(0.8)).margin(0.05));
		CHECK(number(right.at("averageRms")) < number(right.at("maxRms")) - 5.0);

		const Json eight =
			f.statistics(make(0.1, 1, [](int, double t) { return std::round(sine(50.0, 0.5, t) * 128.0) / 128.0; }));
		CHECK(eight.at("channels").at(0).at("bitDepth") == 8);
	}

	SECTION("loudness of EBU Tech 3341 and 3342's test signals: a stereo 1 kHz sine at -23 dBFS, and at -20 and then "
			"-30 dBFS")
	{
		const double level = std::pow(10.0, -23.0 / 20.0);
		Json loudness =
			f.statistics(make(10.0, 2, [level](int, double t) { return sine(1000.0, level, t); })).at("loudness");
		CHECK(number(loudness.at("integrated")) == Approx(-23.0).margin(0.1));
		CHECK(number(loudness.at("maxMomentary")) == Approx(-23.0).margin(0.1));
		CHECK(number(loudness.at("maxShortTerm")) == Approx(-23.0).margin(0.1));
		CHECK(number(loudness.at("range")) == Approx(0.0).margin(0.2));
		CHECK(number(loudness.at("maxTruePeak")) == Approx(-23.0).margin(0.05));

		const double loud = std::pow(10.0, -20.0 / 20.0);
		const double quiet = std::pow(10.0, -30.0 / 20.0);
		loudness = f.statistics(make(20.0, 2, [&](int, double t) { return sine(1000.0, t < 10.0 ? loud : quiet, t); }))
					   .at("loudness");
		CHECK(number(loudness.at("range")) == Approx(10.0).margin(1.0));
		CHECK(number(loudness.at("maxMomentary")) == Approx(-20.0).margin(0.1));
	}

	SECTION("silence and a range of the clip")
	{
		const Json result =
			f.statistics(make(1.0, 1, [](int, double t) { return t < 0.5 ? 0.0 : sine(1000.0, 0.5, t); }));
		const Json silent = f.call("clip.statistics", {{"clip", f.clip}, {"end", g_rate / 2}});
		CHECK(silent.at("frames") == g_rate / 2);
		const Json channel = silent.at("channels").at(0);
		for (const char* name :
			{"peakDb", "truePeakDb", "minSampleDb", "maxSampleDb", "dcOffsetDb", "pitch", "averageRms", "maxRms"})
		{
			INFO(name);
			CHECK(channel.at(name).is_null());
		}
		CHECK(channel.at("bitDepth") == 0);
		for (const auto& [name, value] : silent.at("loudness").items())
		{
			INFO(name);
			CHECK(value.is_null());
		}
		CHECK(number(result.at("channels").at(0).at("peakDb")) == Approx(-6.02).margin(0.01));
		CHECK_THAT(
			f.fails("clip.statistics", {{"clip", f.clip}, {"end", 2 * g_rate}}), ContainsSubstring("within the clip"));
		CHECK_THAT(f.fails("clip.statistics", {{"clip", 999}}), ContainsSubstring("no clip 999"));
	}
}

TEST_CASE("clip.statistics weights surround speakers and excludes LFE only from loudness", "[integration]")
{
	Fixture f;
	const Json mono = f.statistics(make(3.1, 1, [](int, double t) { return sine(1000.0, 0.25, t); }));
	const double reference = number(mono.at("loudness").at("integrated"));
	for (const int channels : {4, 5, 6, 8})
		for (int speaker = 0; speaker < channels; ++speaker)
		{
			INFO(channels << " channels, speaker " << speaker);
			const Json measured = f.statistics(make(3.1, channels,
				[&](int channel, double t) { return channel == speaker ? sine(1000.0, 0.25, t) : 0.0; }));
			const bool lfe = channels >= 6 && speaker == 3;
			const bool surround = speaker >= std::min(4, channels - 2);
			for (const char* value : {"integrated", "maxMomentary", "maxShortTerm"})
			{
				if (lfe)
					CHECK(measured.at("loudness").at(value).is_null());
				else
					CHECK(number(measured.at("loudness").at(value)) ==
						Approx(reference + (surround ? 10.0 * std::log10(1.41) : 0.0)).margin(0.05));
			}
			CHECK(number(measured.at("channels").at(speaker).at("truePeak")) == Approx(0.25).margin(0.002));
			CHECK(number(measured.at("loudness").at("maxTruePeak")) == Approx(-12.0412).margin(0.05));
		}
}

TEST_CASE("clip.statistics uses an extensible WAV speaker mask instead of the channel count", "[integration]")
{
	Fixture f;
	const double reference = number(f.statistics(make(1.0, 1, [](int, double t) { return sine(1000.0, 0.25, t); }))
			.at("loudness")
			.at("integrated"));
	// Four channels need not be quadro: L R C LFE, or L R C back-center. Invalid masks use the default.
	for (const uint32_t mask : {0x0fU, 0x107U, 0xc3U, 0U, 3U})
	{
		CAPTURE(mask);
		f.add(make(1.0, 4, [](int c, double t) { return c == 3 ? sine(1000.0, 0.25, t) : 0.0; }), "masked");
		const auto path = f.dir.path() / "masked.wav";
		maskWave(path, 4, mask);
		std::ifstream rendered(path, std::ios::binary);
		rendered.seekg(4);
		uint32_t riffSize = 0;
		for (int i = 0; i < 4; ++i)
			riffSize |= static_cast<uint32_t>(static_cast<unsigned char>(rendered.get())) << (8 * i);
		CHECK(riffSize == std::filesystem::file_size(path) - 8);
		CHECK(engine::AudioFileReader::open(path.u8string())->info().channelMask == mask);
		const Json measured = f.call("clip.statistics", {{"clip", f.clip}});
		if (mask == 0x0fU)
			CHECK(measured.at("loudness").at("integrated").is_null());
		else
			CHECK(number(measured.at("loudness").at("integrated")) ==
				Approx(reference + (mask == 0xc3U ? 0.0 : 10.0 * std::log10(1.41))).margin(0.05));
		CHECK(number(measured.at("channels")[3].at("truePeak")) == Approx(0.25).margin(0.002));
	}
}

TEST_CASE("clip.statistics uses the speaker mask of a WAV file with more than 8 channels", "[integration]")
{
	Fixture f;
	const double reference = number(f.statistics(make(1.0, 1, [](int, double t) { return sine(1000.0, 0.25, t); }))
			.at("loudness")
			.at("integrated"));
	// 7.1.4: L R C LFE Ls Rs Sl Sr and four top speakers. The tone plays on one of them.
	for (const int channel : {2, 3, 5, 7, 8, 11})
	{
		CAPTURE(channel);
		f.add(make(1.0, 12, [&](int c, double t) { return c == channel ? sine(1000.0, 0.25, t) : 0.0; }), "wide");
		maskWave(f.dir.path() / "wide.wav", 12, 0x2d63f);
		const Json measured = f.call("clip.statistics", {{"clip", f.clip}});
		const Json loudness = measured.at("loudness").at("integrated");
		if (channel == 3)
			CHECK(loudness.is_null());
		else
			CHECK(number(loudness) ==
				Approx(reference + (channel == 5 || channel == 7 ? 10.0 * std::log10(1.41) : 0.0)).margin(0.05));
		CHECK(number(measured.at("channels").at(static_cast<size_t>(channel)).at("truePeak")) ==
			Approx(0.25).margin(0.002));
	}
}

TEST_CASE("clip.statistics uses the default FLAC speaker layout without a mask tag", "[integration]")
{
	Fixture f;
	const auto path = f.dir.path() / "default-layout.flac";
	const test::Audio audio = make(1.0, 7, [](int c, double t) { return c == 3 ? sine(1000.0, 0.25, t) : 0.0; });
	engine::WriteOptions options;
	options.format = engine::AudioFormat::Flac;
	options.channels = 7;
	{
		const auto writer = engine::AudioFileWriter::create(path.u8string(), options);
		writer->write(audio.samples.data(), audio.frames());
	}
	const auto media = f.call("media.add", {{"path", path.u8string()}}).at("media").at("id");
	const auto clip = f.call("clip.add", {{"media", media}}).at("clip").at("id");
	const Json measured = f.call("clip.statistics", {{"clip", clip}});
	CHECK(measured.at("loudness").at("integrated").is_null());
	CHECK(number(measured.at("channels")[3].at("truePeak")) == Approx(0.25).margin(0.002));
}

TEST_CASE("clip.statistics leaves the LFE channel of a Vorbis file out of the loudness", "[integration]")
{
	Fixture f;
	const auto path = std::filesystem::path(GNUBASE_TEST_DATA_DIR) / "surround-lfe.ogg";
	const auto media = f.call("media.add", {{"path", path.u8string()}}).at("media").at("id");
	const auto clip = f.call("clip.add", {{"media", media}}).at("clip").at("id");
	const Json measured = f.call("clip.statistics", {{"clip", clip}});
	CHECK(measured.at("loudness").at("integrated").is_null());
	CHECK(number(measured.at("channels")[3].at("truePeak")) > 0.2); // L R C LFE Ls Rs, not Vorbis's order (#3117)
	CHECK(number(measured.at("channels")[5].at("peak")) == Approx(0.0).margin(1e-5));
}

TEST_CASE("clip.statistics weights the speakers of 5.1 Ogg Vorbis and AAC files as those of a WAV file (#3117)",
	"[integration]")
{
	Fixture f;
	const std::string name = GENERATE("surround-51.ogg", "aac-surround-51.m4a");
	CAPTURE(name);
	const auto statistics = [&f](const std::filesystem::path& path)
	{
		const auto media = f.call("media.add", {{"path", path.u8string()}}).at("media").at("id");
		const auto clip = f.call("clip.add", {{"media", media}}).at("clip").at("id");
		return f.call("clip.statistics", {{"clip", clip}});
	};
	const auto source = std::filesystem::path(GNUBASE_TEST_DATA_DIR) / name;
	const Json measured = statistics(source);
	// The LFE channel is by far the loudest, so that it would show in the loudness.
	CHECK(number(measured.at("channels")[3].at("peak")) > 0.38);

	// The amplitudes of L R C LFE Ls Rs in a WAV file, without LFE.
	constexpr std::array<double, 6> amplitudes{0.05, 0.1, 0.15, 0.0, 0.2, 0.25};
	const auto wave = f.dir.path() / "speakers.wav";
	test::writeWav(wave,
		make(1.0, 6, [&amplitudes](int c, double t) { return sine(60.0, amplitudes.at(static_cast<size_t>(c)), t); }));
	CHECK(number(measured.at("loudness").at("integrated")) ==
		Approx(number(statistics(wave).at("loudness").at("integrated"))).margin(0.2));
}

TEST_CASE("clip.statistics reads FLAC speaker masks from comments", "[integration]")
{
	Fixture f;
	const double reference = number(f.statistics(make(1.0, 1, [](int, double t) { return sine(1000.0, 0.25, t); }))
			.at("loudness")
			.at("integrated"));
	for (const std::string tag : {"0x0000000f", "0X0000000F", "0x00000107", "invalid", "0x3", "0x0"})
		for (const std::string key : {"WAVEFORMATEXTENSIBLE_CHANNEL_MASK=", "waveformatextensible_channel_mask="})
		{
			CAPTURE(tag);
			const auto path = f.dir.path() / "speakers.flac";
			const test::Audio audio =
				make(1.0, 4, [](int c, double t) { return c == 3 ? sine(1000.0, 0.25, t) : 0.0; });
			engine::WriteOptions options;
			options.format = engine::AudioFormat::Flac;
			options.channels = 4;
			{
				const auto writer = engine::AudioFileWriter::create(path.u8string(), options);
				writer->write(audio.samples.data(), audio.frames());
			}
			std::ifstream input(path, std::ios::binary);
			std::string original((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
			input.close();
			REQUIRE(original.size() > 42);
			std::string comment;
			const auto integer = [&comment](uint32_t value)
			{
				for (int i = 0; i < 4; ++i)
					comment.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
			};
			integer(0); // empty vendor
			integer(1);
			const std::string field = key + tag;
			integer(static_cast<uint32_t>(field.size()));
			comment += field;
			const char last = static_cast<char>((static_cast<unsigned char>(original[4]) & 0x80) | 4);
			original[4] = static_cast<char>(static_cast<unsigned char>(original[4]) & 0x7f);
			std::ofstream output(path, std::ios::binary | std::ios::trunc);
			output.write(original.data(), 42);
			output.put(last);
			output.put(0);
			output.put(0);
			output.put(static_cast<char>(comment.size()));
			output << comment;
			output.write(original.data() + 42, static_cast<std::streamsize>(original.size() - 42));
			output.close();
			const auto media = f.call("media.add", {{"path", path.u8string()}}).at("media").at("id");
			const auto clip = f.call("clip.add", {{"media", media}}).at("clip").at("id");
			const Json measured = f.call("clip.statistics", {{"clip", clip}});
			const bool lfe = tag == "0x0000000f" || tag == "0X0000000F";
			CHECK(measured.at("loudness").at("integrated").is_null() == lfe);
			if (!lfe)
				CHECK(number(measured.at("loudness").at("integrated")) ==
					Approx(reference + (tag == "invalid" || tag == "0x00000107" ? 10.0 * std::log10(1.41) : 0.0))
						.margin(0.05));
			CHECK(number(measured.at("channels")[3].at("truePeak")) == Approx(0.25).margin(0.002));
		}
}

TEST_CASE("clip.statistics reads AIFF speaker layouts from the CHAN chunk", "[integration]")
{
	Fixture f;
	const double reference = number(f.statistics(make(1.0, 1, [](int, double t) { return sine(1000.0, 0.25, t); }))
			.at("loudness")
			.at("integrated"));
	const double surround = 10.0 * std::log10(1.41);
	// A CHAN chunk: layout tag, bitmap and channel descriptions (labels L 1, R 2, C 3, LFE 4, Lc 7), big-endian.
	const auto layout = [](uint32_t tag, uint32_t bitmap, const std::vector<uint32_t>& labels)
	{
		std::string chunk;
		const auto integer = [&chunk](uint32_t value)
		{
			for (int i = 3; i >= 0; --i)
				chunk.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
		};
		integer(tag);
		integer(bitmap);
		integer(static_cast<uint32_t>(labels.size()));
		for (const uint32_t label : labels)
			for (const uint32_t value : {label, 0U, 0U, 0U, 0U}) // flags and coordinates
				integer(value);
		return chunk;
	};
	struct Case
	{
		std::string chunk;
		std::optional<double> loudness; // above the mono reference; none without (LFE)
		int channels = 4;               // the tone plays on the last one
	};
	const std::vector<Case> cases{
		{layout(0, 0, {1, 2, 3, 4}), std::nullopt},           // descriptions: the fourth is LFE
		{layout(0, 0, {1, 2, 3, 7}), 0.0},                    // left center, a front speaker
		{layout(0x10000, 0x0f, {}), std::nullopt},            // bitmap L R C LFE
		{layout(0x10000, 0x107, {}), surround},               // bitmap L R C back center
		{layout((108U << 16U) | 4U, 0, {}), surround},        // Quadraphonic: L R Ls Rs
		{layout((115U << 16U) | 4U, 0, {}), surround},        // 4.0: L R C Cs
		{layout((121U << 16U) | 6U, 0, {}), surround},        // 5.1 isn't four channels: the default quadro
		{layout(0, 0, {1, 2, 4}), surround},                  // nor are three descriptions
		{layout(0x10000, 0x3f, {}), surround},                // nor six bits
		{layout(0, 0, {1, 2, 3, 4}).substr(0, 40), surround}, // a chunk cut short
		{layout(0x10000, 0x63f, {}), 0.0, 10},                // 7.1 and two channels without a speaker
		{layout(0x10000, 0x2d63f, {}), 0.0, 12},              // 7.1.4
	};
	for (const Case& each : cases)
	{
		CAPTURE(each.loudness.has_value(), each.chunk.size());
		const auto path = f.dir.path() / "speakers.aiff";
		const int last = each.channels - 1;
		const test::Audio audio =
			make(1.0, each.channels, [&](int c, double t) { return c == last ? sine(1000.0, 0.25, t) : 0.0; });
		engine::WriteOptions options;
		options.format = engine::AudioFormat::Aiff;
		options.channels = each.channels;
		{
			const auto writer = engine::AudioFileWriter::create(path.u8string(), options);
			writer->write(audio.samples.data(), audio.frames());
		}
		// The chunk goes after the others, and the FORM chunk grows by it.
		std::ifstream input(path, std::ios::binary);
		std::string file((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
		input.close();
		REQUIRE(file.size() % 2 == 0);
		std::string chunk = "CHAN";
		for (int i = 3; i >= 0; --i)
			chunk.push_back(static_cast<char>((each.chunk.size() >> (8 * i)) & 0xff));
		chunk += each.chunk;
		file += chunk;
		const auto form = static_cast<uint32_t>(file.size() - 8);
		for (int i = 0; i < 4; ++i)
			file[4 + i] = static_cast<char>((form >> (8 * (3 - i))) & 0xff);
		std::ofstream(path, std::ios::binary | std::ios::trunc) << file;
		const auto media = f.call("media.add", {{"path", path.u8string()}}).at("media").at("id");
		const auto clip = f.call("clip.add", {{"media", media}}).at("clip").at("id");
		const Json measured = f.call("clip.statistics", {{"clip", clip}});
		if (!each.loudness)
			CHECK(measured.at("loudness").at("integrated").is_null());
		else
			CHECK(number(measured.at("loudness").at("integrated")) ==
				Approx(reference + each.loudness.value_or(0.0)).margin(0.05));
		CHECK(
			number(measured.at("channels").at(static_cast<size_t>(last)).at("truePeak")) == Approx(0.25).margin(0.002));
	}
}

TEST_CASE("clip.estimatePitch finds a fundamental beneath louder harmonics and measures a clip range", "[integration]")
{
	Fixture f;
	const auto clip = f.add(make(0.8, 2,
								[](int channel, double t)
								{
									const double firstPitch = channel == 0 ? 110.0 : 261.6256;
									const double hz = t < 0.4 ? firstPitch : 440.0;
									return sine(hz, 0.2, t) + sine(2.0 * hz, 0.6, t) + sine(3.0 * hz, 0.1, t);
								}),
		"harmonics");
	const Json before = f.call("project.get");
	const Json first = f.call("clip.estimatePitch", {{"clip", clip}, {"end", at(0.4)}});
	CHECK(first.at("clip") == clip);
	CHECK(first.at("frames") == at(0.4));
	REQUIRE(first.at("channels").size() == 2);
	CHECK(number(first.at("channels").at(0).at("pitch")) == Approx(110.0).epsilon(0.01));
	CHECK(number(first.at("channels").at(1).at("pitch")) == Approx(261.6256).epsilon(0.01));
	const Json second = f.call("clip.estimatePitch", {{"clip", clip}, {"start", at(0.4)}});
	CHECK(number(second.at("channels").at(0).at("pitch")) == Approx(440.0).epsilon(0.01));
	const Json statistics = f.call("clip.statistics", {{"clip", clip}, {"end", at(0.4)}});
	CHECK(number(statistics.at("channels").at(0).at("pitch")) == Approx(110.0).epsilon(0.01));
	CHECK(f.call("project.get") == before);
	CHECK_THAT(f.fails("clip.estimatePitch", {{"clip", clip}, {"start", -1}}), ContainsSubstring("within the clip"));
	CHECK_THAT(f.fails("clip.estimatePitch", {{"clip", -1}}), ContainsSubstring("no clip"));
}

TEST_CASE("clip.estimatePitch gives a chord's strongest fundamental and no pitch for noise", "[integration]")
{
	Fixture f;
	// Two chords, each with its root clearly the loudest: C4 (with E4 and G4) and A3 (with C#4 and E4).
	const auto clip =
		f.add(make(1.0, 2,
				  [](int channel, double t)
				  {
					  if (channel == 0)
						  return sine(261.6256, 0.5, t) + sine(329.6276, 0.2, t) + sine(391.9954, 0.15, t);
					  return sine(220.0, 0.4, t) + sine(277.1838, 0.25, t) + sine(329.6276, 0.2, t);
				  }),
			"chords");
	const Json result = f.call("clip.estimatePitch", {{"clip", clip}});
	REQUIRE(result.at("channels").size() == 2);
	CHECK(number(result.at("channels").at(0).at("pitch")) == Approx(261.6256).epsilon(0.01));
	CHECK(number(result.at("channels").at(1).at("pitch")) == Approx(220.0).epsilon(0.01));
	const Json statistics = f.call("clip.statistics", {{"clip", clip}});
	CHECK(number(statistics.at("channels").at(0).at("pitch")) == Approx(261.6256).epsilon(0.01));
	CHECK(number(statistics.at("channels").at(1).at("pitch")) == Approx(220.0).epsilon(0.01));

	// White noise has no pitch clear enough to estimate.
	uint32_t noise = 1;
	const auto noiseClip = f.add(make(0.4, 1,
									 [&](int, double)
									 {
										 noise = (noise * 1664525U) + 1013904223U;
										 return (static_cast<double>(noise >> 8U) / 16777216.0) - 0.5;
									 }),
		"noise");
	CHECK(f.call("clip.estimatePitch", {{"clip", noiseClip}}).at("channels").at(0).at("pitch").is_null());
}

TEST_CASE("pitch estimation rejects unpitched or unsupported audio", "[integration]")
{
	Fixture f;
	uint32_t noise = 1;
	for (const std::string signal : {"silence", "DC", "noise", "short", "high"})
	{
		INFO(signal);
		const auto clip = f.add(make(signal == "short" ? 0.001 : 0.4, 1,
									[&](int, double t)
									{
										noise = (noise * 1664525U) + 1013904223U;
										if (signal == "noise")
											return (static_cast<double>(noise >> 8U) / 16777216.0) - 0.5;
										if (signal == "high")
											return sine(3000.0, 0.5, t);
										if (signal == "DC")
											return 0.5;
										return signal == "short" ? sine(110.0, 0.5, t) : 0.0;
									}),
			signal);
		CHECK(f.call("clip.estimatePitch", {{"clip", clip}}).at("channels").at(0).at("pitch").is_null());
	}
}

TEST_CASE("clip.spectrum shows the levels of a signal's frequencies", "[unit]")
{
	Fixture f;
	const int64_t clip =
		f.add(make(1.0, 2, [](int channel, double t)
				  { return channel == 0 ? sine(1000.0, 0.5, t) + sine(5000.0, 0.1, t) : sine(250.0, 0.25, t); }),
			"spectrum");
	const Json result = f.call("clip.spectrum", {{"clip", clip}});
	const Json& frequencies = result.at("frequencies");
	REQUIRE(frequencies.size() > 200);
	CHECK(number(frequencies.at(0)) == Approx(20.0));
	CHECK(number(frequencies.back()) <= 24000.0);
	CHECK(number(frequencies.at(24)) == Approx(40.0)); // 1/24 octave apart
	REQUIRE(result.at("channels").size() == 2);

	// The highest level within 1/24 octave of a frequency: a sine shows at the point next to it.
	const auto levelAt = [&](size_t channel, double frequency)
	{
		double highest = -999.0;
		for (size_t i = 0; i < frequencies.size(); ++i)
		{
			const Json& level = result.at("channels").at(channel).at("levels").at(i);
			if (std::abs(std::log2(number(frequencies.at(i)) / frequency)) <= 1.0 / 24.0 && !level.is_null())
				highest = std::max(highest, level.get<double>());
		}
		return highest;
	};
	CHECK(levelAt(0, 1000.0) == Approx(-6.02).margin(1.0));
	CHECK(levelAt(0, 5000.0) == Approx(-20.0).margin(1.0));
	CHECK(levelAt(0, 2500.0) < -90.0);
	CHECK(levelAt(1, 250.0) == Approx(-12.04).margin(1.0));
	CHECK(levelAt(1, 1000.0) < -90.0);

	// A short range is one zero-padded window, and silence has no levels.
	const Json silent =
		f.call("clip.spectrum", {{"clip", f.add(make(0.05, 1, [](int, double) { return 0.0; }), "silent")}});
	for (const Json& level : silent.at("channels").at(0).at("levels"))
		CHECK(level.is_null());
}

TEST_CASE("audio function jobs keep commands available and report progress or cancellation", "[unit]")
{
	for (const std::string command : {"clip.statistics", "clip.estimatePitch", "clip.spectrum", "clip.detectSilence",
			 "event.stripSilence", "clip.addSilenceRegions"})
	{
		INFO(command);
		Fixture f;
		f.add(tones(), "jobs");
		Json parameters = Json{{"clip", f.clip}};
		if (command == "event.stripSilence")
			parameters = Json{{"events", {f.event}}};
		else if (command == "clip.addSilenceRegions")
			parameters = Json{{"clips", {f.clip}}};
		const Json before = f.call("project.get");
		std::vector<Json> progress;
		const Json cancelled = test::whileHeld(
			f.engine, f.client, command, parameters,
			[&](uint64_t job)
			{
				CHECK(f.call("project.get") == before);
				f.call("job.cancel", {{"job", job}});
			},
			&progress);
		CHECK(cancelled.at("state") == "cancelled");
		CHECK(f.call("project.get") == before);
		REQUIRE(!progress.empty());
		CHECK(progress.front().at("progress") == 0.0);
		const Json done = test::whileHeld(
			f.engine, f.client, command, parameters, [&](uint64_t) { CHECK(f.call("project.get") == before); },
			&progress);
		INFO(done);
		CHECK(done.at("state") == "done");
		CHECK(done.at("progress") == 1.0);
		CHECK(done.at("result").is_object());
	}
}

TEST_CASE("Strip Silence jobs never apply sections to a changed project", "[unit]")
{
	for (const std::string change : {"edit", "undo", "new project", "remove"})
	{
		INFO(change);
		Fixture f;
		f.add(tones(), "stale");
		Json changed;
		const Json done = test::whileHeld(f.engine, f.client, "event.stripSilence", {{"events", {f.event}}},
			[&](uint64_t)
			{
				if (change == "edit")
					f.call("event.set", {{"events", {f.event}}, {"lock", true}});
				else if (change == "undo")
					f.call("history.undo");
				else if (change == "new project")
					f.call("project.new");
				else
					f.call("event.remove", {{"events", {f.event}}});
				changed = f.call("project.get");
			});
		CHECK(done.at("state") == "failed");
		CHECK_THAT(done.at("error").get<std::string>(), ContainsSubstring("changed meanwhile"));
		CHECK(f.call("project.get") == changed);
	}
}

TEST_CASE("audio function jobs report unreadable files without changing the document", "[unit]")
{
	for (const std::string command : {"clip.statistics", "clip.estimatePitch", "clip.spectrum", "clip.detectSilence",
			 "event.stripSilence", "clip.addSilenceRegions"})
	{
		INFO(command);
		Fixture f;
		f.add(tones(), "missing");
		test::settlePeaks(f.client);
		const Json before = f.call("project.get");
		REQUIRE(std::filesystem::remove(f.dir.path() / "missing.wav"));
		Json parameters = Json{{"clip", f.clip}};
		if (command == "event.stripSilence")
			parameters = Json{{"events", {f.event}}};
		else if (command == "clip.addSilenceRegions")
			parameters = Json{{"clips", {f.clip}}};
		CHECK_THAT(f.fails(command, parameters), ContainsSubstring("can't read"));
		CHECK(f.call("project.get") == before);
	}
}

TEST_CASE("applying measured silence sections validates every range and needs no source file", "[unit]")
{
	Fixture f;
	f.add(tones(), "sections");
	test::settlePeaks(f.client);
	const Json before = f.call("project.get");
	Json parameters = {{"events", {f.event}}, {"revision", f.call("project.revision").at("revision")}};
	for (const Json& sections : {Json::array(), Json{{{{"start", -1}, {"end", 100}}}},
			 Json{{{{"start", 100}, {"end", 50}}}}, Json{{{{"start", 0}, {"end", 4 * g_rate}}}},
			 Json{{{{"start", 100}, {"end", 200}}, {{"start", 150}, {"end", 300}}}}})
	{
		parameters["sections"] = sections;
		CHECK(!f.fails("event.applySilenceSections", parameters).empty());
		CHECK(f.call("project.get") == before);
	}
	REQUIRE(std::filesystem::remove(f.dir.path() / "sections.wav"));
	parameters["sections"] = Json{{{{"start", at(0.5)}, {"end", at(1.5)}}}};
	CHECK(f.call("event.applySilenceSections", parameters).at("events").size() == 1);
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
}

TEST_CASE("clip.addSilenceRegions adds a region per non-silent section of whole clips, as one undo step", "[unit]")
{
	Fixture f;
	const int64_t clip = f.add(tones(), "tones");
	// A second, unused clip of the same media, as the pool lists it.
	const int64_t other =
		f.call("clip.add", {{"media", f.call("project.get").at("clips").at(0).at("media")}, {"name", "Other"}})
			.at("clip")
			.at("id")
			.get<int64_t>();

	// One clip: its two sounds become regions named from autoNumberStart, one undo step, the event untouched.
	const Json processed = f.call("clip.addSilenceRegions",
		{{"clips", {clip}}, {"minimumClosed", 0}, {"regionName", "Take"}, {"autoNumberStart", 3}});
	CHECK(processed.at("sections") == 2);
	CHECK(processed.at("clips") == Json::array({clip}));
	REQUIRE(processed.at("regions").size() == 2);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Detect silence");
	Json regions = f.call("project.get").at("clips").at(0).at("regions");
	REQUIRE(regions.size() == 2);
	CHECK(regions.at(0).at("name") == "Take 3");
	CHECK(regions.at(1).at("name") == "Take 4");
	CHECK(std::abs(regions.at(0).at("start").get<int64_t>() - at(0.5)) <= 48);
	CHECK(std::abs(regions.at(0).at("end").get<int64_t>() - at(1.5)) <= 48);
	CHECK(std::abs(regions.at(1).at("start").get<int64_t>() - at(2.0)) <= 48);
	CHECK(std::abs(regions.at(1).at("end").get<int64_t>() - at(2.5)) <= 48);
	CHECK(f.call("project.get").at("audioEvents").size() == 1);
	f.call("history.undo");
	CHECK(f.call("project.get").at("clips").at(0).at("regions").empty());

	// Several clips at once, as Process All Selected does: the region numbers run across them.
	const Json all = f.call("clip.addSilenceRegions", {{"clips", {clip, other}}, {"minimumClosed", 0}});
	CHECK(all.at("sections") == 4);
	REQUIRE(all.at("regions").size() == 4);
	CHECK(f.call("project.get").at("clips").at(0).at("regions").at(0).at("name") == "Region 1");
	CHECK(f.call("project.get").at("clips").at(1).at("regions").at(0).at("name") == "Region 3");
	CHECK(f.call("project.get").at("clips").at(1).at("regions").at(1).at("name") == "Region 4");
	f.call("history.undo");
	CHECK(f.call("project.get").at("clips").at(0).at("regions").empty());
	CHECK(f.call("project.get").at("clips").at(1).at("regions").empty());

	CHECK_THAT(f.fails("clip.addSilenceRegions", {{"clips", {999}}}), ContainsSubstring("no clip 999"));
	CHECK_THAT(f.fails("clip.addSilenceRegions", {{"clips", {clip, clip}}}), ContainsSubstring("duplicate clip"));
	CHECK_THAT(f.fails("clip.addSilenceRegions", {{"clips", Json::array()}}), ContainsSubstring("must not be empty"));
	CHECK_THAT(f.fails("clip.addSilenceRegions", {{"clips", {clip}}, {"openThreshold", -20}, {"closeThreshold", -10}}),
		ContainsSubstring("closeThreshold must not be higher"));
}

TEST_CASE("clip.applySilenceRegions takes measured sections without reading the file and validates them", "[unit]")
{
	Fixture f;
	const int64_t clip = f.add(tones(), "sections");
	test::settlePeaks(f.client);
	const Json before = f.call("project.get");
	Json parameters = {{"clips", {clip}}, {"revision", f.call("project.revision").at("revision")}};
	for (const Json& sections : {Json::array(), Json{{{{"start", -1}, {"end", 100}}}},
			 Json{{{{"start", 100}, {"end", 50}}}}, Json{{{{"start", 0}, {"end", 4 * g_rate}}}},
			 Json{{{{"start", 100}, {"end", 200}}, {{"start", 150}, {"end", 300}}}}})
	{
		parameters["sections"] = sections;
		CHECK(!f.fails("clip.applySilenceRegions", parameters).empty());
		CHECK(f.call("project.get") == before);
	}
	// A stale revision fails too.
	parameters["sections"] = Json{{{{"start", at(0.5)}, {"end", at(1.5)}}}};
	parameters["revision"] = parameters.at("revision").get<int64_t>() + 1;
	CHECK_THAT(f.fails("clip.applySilenceRegions", parameters), ContainsSubstring("changed meanwhile"));
	parameters["revision"] = f.call("project.revision").at("revision");
	// With the file gone, the measured sections still apply.
	REQUIRE(std::filesystem::remove(f.dir.path() / "sections.wav"));
	const Json applied = f.call("clip.applySilenceRegions", parameters);
	CHECK(applied.at("sections") == 1);
	REQUIRE(applied.at("regions").size() == 1);
	const Json regions = f.call("project.get").at("clips").at(0).at("regions");
	REQUIRE(regions.size() == 1);
	CHECK(regions.at(0).at("name") == "Region 1");
	CHECK(regions.at(0).at("start").get<int64_t>() == at(0.5));
	CHECK(regions.at(0).at("end").get<int64_t>() == at(1.5));
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
}

TEST_CASE("clip.addSilenceRegions jobs never apply sections to a changed project", "[unit]")
{
	for (const std::string change : {"edit", "undo", "new project", "remove"})
	{
		INFO(change);
		Fixture f;
		const int64_t clip = f.add(tones(), "stale");
		Json changed;
		const Json done = test::whileHeld(f.engine, f.client, "clip.addSilenceRegions", {{"clips", {clip}}},
			[&](uint64_t)
			{
				if (change == "edit")
					f.call("event.set", {{"events", {f.event}}, {"lock", true}});
				else if (change == "undo")
					f.call("history.undo");
				else if (change == "new project")
					f.call("project.new");
				else
					f.call("event.remove", {{"events", {f.event}}});
				changed = f.call("project.get");
			});
		CHECK(done.at("state") == "failed");
		CHECK_THAT(done.at("error").get<std::string>(), ContainsSubstring("changed meanwhile"));
		CHECK(f.call("project.get") == changed);
	}
}
