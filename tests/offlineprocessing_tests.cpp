// SPDX-License-Identifier: GPL-3.0-or-later
// Non-destructive offline processing (#141, docs/features/offline-processing.md): a clip's stack of processes renders
// into a new file, and removing them plays the original again, bit for bit.
#include "engine/analysis/analysis.h"
#include "engine/document/serialize.h"
#include "engine/dsp/warp.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "testutils/heldjob.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int g_frames = 9600;

	test::Audio ramp(int channels = 1)
	{
		test::Audio audio;
		audio.channels = channels;
		for (int i = 0; i < g_frames; ++i)
			for (int c = 0; c < channels; ++c)
				audio.samples.push_back((static_cast<float>(i) / 10000.0F) + (static_cast<float>(c) * 0.01F));
		return audio;
	}

	test::Audio sine(int frames)
	{
		test::Audio audio;
		for (int i = 0; i < frames; ++i)
			audio.samples.push_back(0.5F * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 440.0 * i / 48000.0)));
		return audio;
	}

	struct Fixture
	{
		Fixture(const test::Audio& audio, const std::string& name = "take.wav")
		{
			path = dir.path() / name;
			test::writeWav(path, audio);
			call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
			track = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<int64_t>();
			const Json media = call("media.add",
				{{"path", path.u8string()}, {"sampleRate", audio.sampleRate}, {"channels", audio.channels},
					{"length", static_cast<int64_t>(audio.frames())}})
								   .at("media");
			original = media.at("id").get<int64_t>();
			clip = call("clip.add", {{"media", original}}).at("clip").at("id").get<int64_t>();
			event = call("audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", 48000}, {"offset", 0},
					{"length", static_cast<int64_t>(audio.frames())}})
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

		std::string fails(const std::string& command, const Json& parameters)
		{
			const engine::Result result = client.call(command, parameters);
			REQUIRE(!result.ok());
			return result.error;
		}

		// A command that starts a job: waits for it and returns its result.
		Json run(const std::string& command, const Json& parameters)
		{
			const Json job = call(command, parameters).at("job");
			const Json done = test::waitForJob(client, job.at("id").get<uint64_t>());
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
			return done.at("result");
		}

		Json add(const std::string& type, const Json& settings = Json::object(), const Json& more = Json::object())
		{
			Json parameters = {{"clip", clip}, {"type", type}, {"settings", settings}};
			parameters.update(more);
			return run("clip.addProcess", parameters);
		}

		// The project's item of a list, such as clips, with an ID.
		Json item(const std::string& list, int64_t id)
		{
			const Json project = call("project.get");
			for (const Json& each : project.at(list))
				if (each.at("id") == id)
					return each;
			FAIL("no item " << id << " in " << list);
		}

		Json clipJson() { return item("clips", clip); }
		int64_t clipOf(int64_t audioEvent) { return item("audioEvents", audioEvent).at("clip").get<int64_t>(); }

		// Another event that plays the clip.
		int64_t share()
		{
			return call("audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", 96000}, {"offset", 0}, {"length", g_frames}})
				.at("event")
				.at("id")
				.get<int64_t>();
		}

		// The audio a clip plays now.
		test::Audio playedBy(int64_t id)
		{
			const auto media = item("clips", id).at("media").get<int64_t>();
			return test::readWav(item("media", media).at("path").get<std::string>());
		}

		test::Audio played() { return playedBy(clip); }

		int64_t processId(size_t index) { return clipJson().at("processes").at(index).at("id").get<int64_t>(); }
		size_t steps() { return call("history.get").at("steps").size(); }

		test::TempDir dir;
		std::filesystem::path path;
		engine::Engine engine;
		engine::Client client{engine};
		int64_t track = 0;
		int64_t original = 0;
		int64_t clip = 0;
		int64_t event = 0;
	};

	test::Audio times(test::Audio audio, float gain)
	{
		for (float& sample : audio.samples)
			sample *= gain;
		return audio;
	}

	bool near(const test::Audio& actual, const test::Audio& expected, float tolerance = 1e-6F)
	{
		const test::AudioDiff diff = test::compareAudio(actual, expected, tolerance);
		INFO(diff.report);
		return diff.equal;
	}

	std::vector<engine::dsp::WarpPoint> warpPointsOf(const Json& warp, int64_t length)
	{
		std::vector<engine::dsp::WarpPoint> points{{0.0, 0.0}};
		for (const Json& marker : warp.at("markers"))
			points.push_back({marker.at("position").get<double>(), marker.at("target").get<double>()});
		points.push_back({static_cast<double>(length), static_cast<double>(length)});
		return points;
	}

	void checkSameWarp(const Json& warp, int64_t length, const Json& expected, int64_t expectedLength)
	{
		CHECK(warp.at("tempo") == Catch::Approx(expected.at("tempo").get<double>()));
		CHECK(warp.at("gridStart") == expected.at("gridStart"));
		CHECK(warp.at("beats") == expected.at("beats"));
		const auto actual = warpPointsOf(warp, length);
		const auto before = warpPointsOf(expected, expectedLength);
		for (int i = 1; i < 8; ++i)
		{
			const double frame = static_cast<double>(expectedLength) * static_cast<double>(i) / 8.0;
			CHECK(std::abs(engine::dsp::warpTarget(actual, frame) - engine::dsp::warpTarget(before, frame)) <= 1.0);
		}
	}
}

TEST_CASE("a process renders into a new file and leaves the original alone", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	const std::string before = test::readText(f.path);
	const size_t steps = f.steps();

	const Json result = f.add("gain", {{"gain", -6.0}});
	CHECK(f.steps() == steps + 1);
	const Json clip = f.clipJson();
	CHECK(clip.at("sourceMedia") == f.original);
	CHECK(clip.at("media") != f.original);
	CHECK(result.at("media") == clip.at("media"));
	REQUIRE(clip.at("processes").size() == 1);
	CHECK(clip.at("processes").at(0).at("type") == "gain");
	CHECK(clip.at("processes").at(0).at("start") == 0);
	CHECK(clip.at("processes").at(0).at("end") == g_frames);
	CHECK(near(f.played(), times(audio, static_cast<float>(std::pow(10.0, -6.0 / 20.0)))));
	CHECK(test::readText(f.path) == before);
}

TEST_CASE("removing the processes restores the original audio bit for bit", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	const std::string before = test::readText(f.path);
	f.add("gain", {{"gain", -6.0}});
	f.add("reverse");
	const Json stacked = f.clipJson();
	REQUIRE(stacked.at("processes").size() == 2);

	// One process less plays what the rest makes.
	f.run("clip.removeProcess", {{"clip", f.clip}, {"process", f.processId(1)}});
	CHECK(f.clipJson().at("processes").size() == 1);
	CHECK(near(f.played(), times(audio, static_cast<float>(std::pow(10.0, -6.0 / 20.0)))));

	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	const Json restored = f.clipJson();
	CHECK(restored.at("media") == f.original);
	CHECK(restored.at("sourceMedia") == 0);
	CHECK(restored.at("processes").empty());
	CHECK(f.played().samples == audio.samples);
	CHECK(test::readText(f.path) == before);

	// Undo brings the processes back, redo takes them away again.
	f.call("history.undo");
	CHECK(f.clipJson().at("processes").size() == 1);
	f.call("history.undo");
	CHECK(f.clipJson() != restored);
	f.call("history.redo");
	f.call("history.redo");
	CHECK(f.clipJson() == restored);
}

TEST_CASE("processes run in their order, which can change at any time", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.add("reverse");
	f.add("fadeIn", {{"shape", "linear"}});
	test::Audio reversedThenFaded = audio;
	std::reverse(reversedThenFaded.samples.begin(), reversedThenFaded.samples.end());
	for (size_t i = 0; i < reversedThenFaded.samples.size(); ++i)
		reversedThenFaded.samples[i] *= static_cast<float>(i) / static_cast<float>(g_frames);
	CHECK(near(f.played(), reversedThenFaded));

	f.run("clip.moveProcess", {{"clip", f.clip}, {"process", f.processId(1)}, {"index", 0}});
	CHECK(f.clipJson().at("processes").at(0).at("type") == "fadeIn");
	test::Audio fadedThenReversed = audio;
	for (size_t i = 0; i < fadedThenReversed.samples.size(); ++i)
		fadedThenReversed.samples[i] *= static_cast<float>(i) / static_cast<float>(g_frames);
	std::reverse(fadedThenReversed.samples.begin(), fadedThenReversed.samples.end());
	CHECK(near(f.played(), fadedThenReversed));

	// A process inserted at an index runs there.
	CHECK(f.played().samples.at(9550) != 0.0F);
	f.add("silence", Json::object(), {{"index", 0}, {"start", 0}, {"end", 100}});
	CHECK(f.clipJson().at("processes").at(0).at("type") == "silence");
	CHECK(f.played().samples.at(9550) == 0.0F); // the first frames, reversed to the end
}

TEST_CASE("a bypassed process plays the audio without it, and changing one renders again", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.add("gain", {{"gain", -6.0}});
	const int64_t id = f.processId(0);

	f.run("clip.setProcess", {{"clip", f.clip}, {"process", id}, {"bypass", true}});
	Json clip = f.clipJson();
	CHECK(clip.at("media") == f.original);
	CHECK(clip.at("sourceMedia") == f.original);
	CHECK(clip.at("processes").at(0).at("bypass") == true);
	CHECK(f.played().samples == audio.samples);

	f.run("clip.setProcess", {{"clip", f.clip}, {"process", id}, {"bypass", false}, {"settings", {{"gain", -12.0}}}});
	clip = f.clipJson();
	CHECK(clip.at("media") != f.original);
	CHECK(clip.at("processes").at(0).at("settings").at("gain") == -12.0);
	CHECK(near(f.played(), times(audio, static_cast<float>(std::pow(10.0, -12.0 / 20.0)))));

	// A section of the clip.
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", id}, {"start", 1000}, {"end", 2000}});
	const test::Audio sectioned = f.played();
	CHECK(sectioned.samples.at(999) == audio.samples.at(999));
	CHECK(sectioned.samples.at(1500) == Catch::Approx(audio.samples.at(1500) * std::pow(10.0, -12.0 / 20.0)));
	CHECK(sectioned.samples.at(2000) == audio.samples.at(2000));
}

TEST_CASE("the built-in processes", "[integration]")
{
	SECTION("normalize to a peak level")
	{
		Fixture f(ramp());
		f.add("normalize", {{"mode", "peak"}, {"level", -6.0}});
		const test::Audio out = f.played();
		const float peak = *std::max_element(out.samples.begin(), out.samples.end());
		CHECK(peak == Catch::Approx(std::pow(10.0, -6.0 / 20.0)).margin(1e-6));
	}
	SECTION("loudness normalization leaves audio shorter than 0.4 s as it is")
	{
		const test::Audio audio = ramp();
		Fixture f(audio);
		f.add("normalize", {{"mode", "loudness"}, {"level", -23.0}});
		CHECK(f.played().samples == audio.samples);
	}
	SECTION("loudness normalization of longer audio reaches the level")
	{
		test::Audio audio = sine(96000);
		for (float& sample : audio.samples)
			sample *= 0.2F;
		Fixture f(audio);
		f.add("normalize", {{"mode", "loudness"}, {"level", -20.0}});
		const auto measured = engine::analysis::integratedLoudness({f.played().samples}, 48000.0);
		REQUIRE(measured.has_value());
		CHECK(measured.value_or(0.0) == Catch::Approx(-20.0).margin(0.01));
	}
	SECTION("silence of a section")
	{
		const test::Audio audio = ramp();
		Fixture f(audio);
		f.add("silence", Json::object(), {{"start", 100}, {"end", 300}});
		const test::Audio out = f.played();
		CHECK(out.samples.at(99) == audio.samples.at(99));
		CHECK(out.samples.at(100) == 0.0F);
		CHECK(out.samples.at(299) == 0.0F);
		CHECK(out.samples.at(300) == audio.samples.at(300));
	}
	SECTION("fades")
	{
		const test::Audio audio = ramp();
		Fixture f(audio);
		f.add("fadeOut", {{"shape", "linear"}}, {{"start", 0}, {"end", 1000}});
		const test::Audio out = f.played();
		CHECK(out.samples.at(0) == Catch::Approx(audio.samples.at(0) * (1.0 - (1.0 / 1000.0))).margin(1e-6));
		CHECK(out.samples.at(999) == 0.0F);
		CHECK(out.samples.at(1000) == audio.samples.at(1000));
	}
	SECTION("fade curves drawn with points and interpolation")
	{
		const test::Audio audio = ramp();
		const Json points = {{{"position", 0.5}, {"gain", 0.25}}};
		{
			Fixture f(audio);
			f.add("fadeIn", {{"shape", "linear"}, {"points", points}, {"interpolation", "linear"}});
			const test::Audio out = f.played();
			CHECK(out.samples.at(2400) == Catch::Approx(audio.samples.at(2400) * 0.125).margin(1e-6));
			CHECK(out.samples.at(7200) == Catch::Approx(audio.samples.at(7200) * 0.625).margin(1e-6));
		}
		{
			// A fade out plays its points backwards.
			Fixture f(audio);
			f.add("fadeOut", {{"shape", "linear"}, {"points", points}, {"interpolation", "linear"}});
			const test::Audio out = f.played();
			CHECK(out.samples.at(0) == Catch::Approx(audio.samples.at(0)).margin(0.01));
			CHECK(out.samples.at(4800) == Catch::Approx(audio.samples.at(4800) * 0.25).margin(0.01));
			CHECK(out.samples.at(9599) == 0.0F);
		}
		{
			// The default interpolation is a spline through the points, which bends between them.
			Fixture f(audio);
			f.add("fadeIn", {{"points", {{{"position", 0.25}, {"gain", 0.5}}, {{"position", 0.75}, {"gain", 0.5}}}}});
			const test::Audio out = f.played();
			CHECK(out.samples.at(3600) == Catch::Approx(audio.samples.at(3600) * 0.53125).margin(1e-5));
		}
	}
	SECTION("invert phase of the left channel")
	{
		const test::Audio audio = ramp(2);
		Fixture f(audio);
		f.add("invertPhase", {{"channels", "left"}});
		const test::Audio out = f.played();
		CHECK(out.samples.at(200) == -audio.samples.at(200));
		CHECK(out.samples.at(201) == audio.samples.at(201));
	}
	SECTION("remove DC offset")
	{
		test::Audio audio = ramp();
		for (float& sample : audio.samples)
			sample += 0.25F;
		Fixture f(audio);
		f.add("dcOffset");
		const test::Audio out = f.played();
		double sum = 0.0;
		for (const float sample : out.samples)
			sum += static_cast<double>(sample);
		CHECK(std::fabs(sum / static_cast<double>(out.samples.size())) < 1e-6);
		CHECK(out.samples.at(100) - out.samples.at(0) == Catch::Approx(audio.samples.at(100) - audio.samples.at(0)));
	}
	SECTION("an envelope")
	{
		const test::Audio audio = ramp();
		Fixture f(audio);
		f.add("envelope",
			{{"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", g_frames}, {"volume", -144.0}}}}});
		const test::Audio out = f.played();
		CHECK(out.samples.at(4800) == Catch::Approx(audio.samples.at(4800) * 0.5).margin(1e-5));
	}
	SECTION("envelope curve types")
	{
		const test::Audio audio = ramp();
		// 0 dB at the ends and 0.25 gain half way: linear goes straight to it, a spline bends its slope.
		const Json points = {{{"position", 0}, {"volume", 0.0}},
			{{"position", g_frames / 2}, {"volume", -12.041199826559248}}, {{"position", g_frames}, {"volume", 0.0}}};
		{
			Fixture f(audio);
			f.add("envelope", {{"points", points}, {"interpolation", "linear"}});
			const test::Audio out = f.played();
			CHECK(out.samples.at(2400) == Catch::Approx(audio.samples.at(2400) * 0.625).margin(1e-5));
		}
		for (const char* interpolation : {"spline", "dampedSpline"})
		{
			CAPTURE(interpolation);
			Fixture f(audio);
			f.add("envelope", {{"points", points}, {"interpolation", interpolation}});
			const test::Audio out = f.played();
			CHECK(out.samples.at(2400) == Catch::Approx(audio.samples.at(2400) * 0.53125).margin(1e-5));
			CHECK(out.samples.at(4800) == Catch::Approx(audio.samples.at(4800) * 0.25).margin(1e-5));
		}
	}
	SECTION("stereo flip")
	{
		test::Audio audio;
		audio.channels = 2;
		audio.samples = {0.25F, 0.75F, 0.25F, 0.75F};
		for (const std::string mode : {"flipLeftRight", "leftToStereo", "rightToStereo", "merge", "subtract"})
		{
			CAPTURE(mode);
			Fixture f(audio);
			f.add("stereoFlip", {{"mode", mode}});
			// Left 0.25, right 0.75.
			std::vector<float> expected = {0.25F, 0.25F}; // leftToStereo and subtract
			if (mode == "flipLeftRight")
				expected = {0.75F, 0.25F};
			else if (mode == "rightToStereo")
				expected = {0.75F, 0.75F};
			else if (mode == "merge")
				expected = {0.5F, 0.5F};
			const test::Audio out = f.played();
			CHECK(out.samples.at(0) == expected.at(0));
			CHECK(out.samples.at(1) == expected.at(1));
		}
	}
	SECTION("pitch shift with time correction keeps the length")
	{
		const test::Audio audio = sine(48000);
		Fixture f(audio);
		f.add("pitchShift", {{"semitones", 12}});
		const test::Audio out = f.played();
		REQUIRE(out.frames() == audio.frames());
		const auto crossings = [](const test::Audio& a)
		{
			int count = 0;
			for (size_t i = 1; i < a.samples.size(); ++i)
				count += (a.samples[i - 1] < 0.0F) != (a.samples[i] < 0.0F) ? 1 : 0;
			return count;
		};
		const double ratio = static_cast<double>(crossings(out)) / static_cast<double>(crossings(audio));
		CHECK(ratio > 1.8);
		CHECK(ratio < 2.2);
	}
	SECTION("a pitch shift takes the spectral presets and their parameters")
	{
		// Two octaves up, the envelope gives the quiet partial at 2 kHz the level of the loud one at 500 Hz, which
		// goes.
		test::Audio audio;
		for (int i = 0; i < 48000; ++i)
		{
			const double turn = 2.0 * 3.14159265358979 * 500.0 * i / 48000.0;
			audio.samples.push_back(static_cast<float>((0.4 * std::sin(turn)) + (0.04 * std::sin(4.0 * turn))));
		}
		Fixture f(audio);
		f.add("pitchShift", {{"preset", "spectral"}, {"window", 50}, {"formantShift", 24}});
		const test::Audio out = f.played();
		REQUIRE(out.frames() == audio.frames());
		int crossings = 0;
		for (size_t i = 12001; i < 36000; ++i)
			crossings += (out.samples[i - 1] < 0.0F) != (out.samples[i] < 0.0F) ? 1 : 0;
		CHECK(std::abs(crossings - 2000) < 20); // half a second of 2 kHz
		for (const char* name : {"window", "smear", "formantShift"})
			CHECK_THAT(
				f.fails("clip.addProcess",
					{{"clip", f.clip}, {"type", "pitchShift"}, {"settings", {{"preset", "smear"}, {name, 1001}}}}),
				ContainsSubstring(name));
	}
}

TEST_CASE("offline processing refuses what doesn't fit", "[integration]")
{
	Fixture f(ramp());
	const Json gain = {{"clip", f.clip}, {"type", "gain"}};
	const auto with = [&](const Json& more)
	{
		Json parameters = gain;
		parameters.update(more);
		return parameters;
	};
	CHECK_THAT(f.fails("clip.addProcess", {{"clip", 999}, {"type", "gain"}}), ContainsSubstring("no clip 999"));
	CHECK_THAT(f.fails("clip.addProcess", with({{"settings", {{"gain", 30}}}})), ContainsSubstring("from -50"));
	CHECK_THAT(f.fails("clip.addProcess", with({{"settings", {{"gain", 1}, {"volume", 2}}}})),
		ContainsSubstring("no setting volume"));
	CHECK_THAT(f.fails("clip.addProcess", with({{"start", 100}, {"end", 100}})), ContainsSubstring("start before end"));
	CHECK_THAT(f.fails("clip.addProcess", with({{"end", g_frames + 1}})), ContainsSubstring("0 to 9600"));
	CHECK_THAT(f.fails("clip.addProcess", with({{"index", 1}})), ContainsSubstring("index must be"));
	CHECK_THAT(f.fails("clip.addProcess", {{"clip", f.clip}, {"type", "stereoFlip"}}), ContainsSubstring("stereo"));
	CHECK_THAT(
		f.fails("clip.addProcess", {{"clip", f.clip}, {"type", "envelope"}, {"settings", {{"points", Json::array()}}}}),
		ContainsSubstring("needs points"));
	CHECK_THAT(
		f.fails("clip.addProcess",
			{{"clip", f.clip}, {"type", "fadeIn"}, {"settings", {{"points", {{{"position", 0.5}, {"gain", 2.0}}}}}}}),
		ContainsSubstring("gain"));
	CHECK_THAT(
		f.fails("clip.addProcess",
			{{"clip", f.clip}, {"type", "fadeOut"}, {"settings", {{"shape", "linear"}, {"interpolation", "cubic"}}}}),
		ContainsSubstring("interpolation"));
	CHECK_THAT(f.fails("clip.addProcess",
				   {{"clip", f.clip}, {"type", "envelope"},
					   {"settings", {{"points", {{{"position", 0}, {"volume", 0.0}}}}, {"interpolation", "cubic"}}}}),
		ContainsSubstring("interpolation"));
	CHECK_THAT(f.fails("clip.removeProcess", {{"clip", f.clip}}), ContainsSubstring("process to remove"));
	CHECK_THAT(
		f.fails("clip.removeProcess", {{"clip", f.clip}, {"process", 5}}), ContainsSubstring("has no process 5"));
	CHECK_THAT(f.fails("clip.makeProcessingPermanent", {{"clip", f.clip}}), ContainsSubstring("no offline processing"));
	const size_t steps = f.steps();
	CHECK_THAT(f.fails("clip.removeProcess", {{"clip", f.clip}, {"all", true}}), ContainsSubstring("no offline"));
	CHECK(f.steps() == steps);

	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	CHECK_THAT(f.fails("clip.addProcess", gain), ContainsSubstring("locked"));
	f.call("event.set", {{"events", {f.event}}, {"lock", false}});
	CHECK(f.clipJson().at("processes").empty());
}

TEST_CASE("sample editor edits are processes of the stack and removing them restores the original", "[integration]")
{
	const test::Audio audio = ramp(2);
	Fixture f(audio);
	f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
	f.add("gain", {{"gain", -6.0}});
	const Json processed = f.clipJson();
	const test::Audio gained = f.played();
	const Json edit = {{"event", f.event}, {"operation", "delete"}, {"start", 100}, {"end", 300}};
	const Json result = f.run("sampleEditor.process", edit);
	CHECK(result.at("clip") == f.clip);
	CHECK(result.at("length") == g_frames - 200);
	Json clip = f.clipJson();
	REQUIRE(clip.at("processes").size() == 2);
	CHECK(clip.at("processes").at(0).at("type") == "gain");
	CHECK(clip.at("processes").at(1).at("type") == "delete");
	CHECK(clip.at("sourceMedia") == f.original);
	CHECK(clip.at("processes").at(1).at("clipStart") == 100);
	CHECK(clip.at("processes").at(1).at("clipEnd") == 100);
	CHECK(clip.at("processes").at(1).at("inputLength") == 200);
	CHECK(clip.at("processes").at(1).at("outputLength") == 0);
	test::Audio deleted = gained;
	deleted.samples.erase(deleted.samples.begin() + 200, deleted.samples.begin() + 600);
	CHECK(near(f.played(), deleted, 0.0F));

	// Bypassed, the Delete process plays the Gain audio again; enabled, it deletes again.
	const auto remove = clip.at("processes").at(1).at("id");
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", remove}, {"bypass", true}});
	CHECK(near(f.played(), gained, 0.0F));
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", remove}, {"bypass", false}});
	CHECK(near(f.played(), deleted, 0.0F));

	// Removing the process restores the audio before it, and removing all the original bit for bit.
	f.run("clip.removeProcess", {{"clip", f.clip}, {"process", remove}});
	REQUIRE(f.clipJson().at("processes").size() == 1);
	CHECK(near(f.played(), gained, 0.0F));
	CHECK(processed.at("processes").size() == 1);
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.clipJson().at("processes").empty());
	CHECK(near(f.played(), audio, 0.0F));

	// Making the processing permanent keeps the rendered file, with undo.
	f.run("sampleEditor.process", edit);
	const test::Audio edited = f.played();
	const Json permanentBefore = f.clipJson();
	f.call("clip.makeProcessingPermanent", {{"clip", f.clip}});
	CHECK(f.clipJson().at("processes").empty());
	CHECK(f.clipJson().at("sourceMedia") == 0);
	CHECK(f.clipJson().at("media") == permanentBefore.at("media"));
	CHECK(near(f.played(), edited, 0.0F));
	f.call("history.undo");
	CHECK(f.clipJson().at("processes").size() == 1);
}

TEST_CASE("cut, insert silence, paste and draw are sample editor processes", "[integration]")
{
	const test::Audio audio = ramp(2);
	Fixture f(audio);
	f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
	f.add("gain", {{"gain", -6.0}});
	const test::Audio gained = f.played();

	SECTION("Cut")
	{
		const Json cut =
			f.run("sampleEditor.process", {{"event", f.event}, {"operation", "cut"}, {"start", 100}, {"end", 300}});
		CHECK(cut.at("length") == g_frames - 200);
		Json clip = f.clipJson();
		REQUIRE(clip.at("processes").size() == 2);
		CHECK(clip.at("processes").at(1).at("type") == "cut");
		test::Audio cutAudio = gained;
		cutAudio.samples.erase(cutAudio.samples.begin() + 200, cutAudio.samples.begin() + 600);
		CHECK(near(f.played(), cutAudio, 0.0F));

		// The cut frames are on the clipboard; pasting them over the same range replaces the audio there.
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "paste"}, {"start", 100}, {"end", 300}});
		CHECK(f.played().frames() == cutAudio.frames());
		test::Audio replaced = cutAudio;
		for (size_t i = 0; i < 400; ++i)
			replaced.samples.at(200 + i) = gained.samples.at(200 + i);
		CHECK(near(f.played(), replaced, 0.0F));
		f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
		CHECK(near(f.played(), audio, 0.0F));
	}

	SECTION("Insert Silence")
	{
		const Json inserted = f.run(
			"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}});
		CHECK(inserted.at("length") == g_frames + 150);
		Json clip = f.clipJson();
		REQUIRE(clip.at("processes").size() == 2);
		CHECK(clip.at("processes").at(1).at("type") == "insertSilence");
		test::Audio expected = gained;
		expected.samples.insert(expected.samples.begin() + 400, 300, 0.0F);
		CHECK(near(f.played(), expected, 0.0F));
		f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
		CHECK(near(f.played(), audio, 0.0F));
	}

	SECTION("Paste changes the length, is saved with the project and keeps its audio in the pool")
	{
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "copy"}, {"start", 700}, {"end", 1000}});
		const Json pasted =
			f.run("sampleEditor.process", {{"event", f.event}, {"operation", "paste"}, {"start", 100}, {"end", 300}});
		CHECK(pasted.at("length") == g_frames + 100);
		Json clip = f.clipJson();
		REQUIRE(clip.at("processes").size() == 2);
		CHECK(clip.at("processes").at(1).at("type") == "paste");
		const auto pasteMedia = clip.at("processes").at(1).at("settings").at("media").get<int64_t>();
		CHECK(pasteMedia != 0);
		test::Audio expected;
		expected.channels = audio.channels;
		expected.sampleRate = audio.sampleRate;
		expected.samples.insert(expected.samples.end(), gained.samples.begin(), gained.samples.begin() + 200);
		expected.samples.insert(expected.samples.end(), gained.samples.begin() + 1400, gained.samples.begin() + 2000);
		expected.samples.insert(expected.samples.end(), gained.samples.begin() + 600, gained.samples.end());
		CHECK(near(f.played(), expected, 0.0F));
		const test::Audio edited = f.played();

		f.call("pool.removeUnused");
		bool kept = false;
		const Json project = f.call("project.get");
		REQUIRE(project.is_object());
		for (const Json& media : project.at("media"))
			kept = kept || media.at("id") == pasteMedia;
		CHECK(kept);
		CHECK(near(f.played(), edited, 0.0F));

		const std::string file = (f.dir.path() / "pasted.dawproject").u8string();
		f.call("project.save", {{"path", file}});
		f.call("project.new");
		f.call("project.load", {{"path", file}});
		CHECK(near(f.played(), edited, 0.0F));
		REQUIRE(f.clipJson().at("processes").size() == 2);
		CHECK(f.clipJson().at("processes").at(1).at("type") == "paste");
		CHECK(f.clipJson().at("processes").at(1).at("settings").at("media") != 0);
		f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
		CHECK(near(f.played(), audio, 0.0F));
	}

	SECTION("Draw")
	{
		const Json drawn = f.run("sampleEditor.process",
			{{"event", f.event}, {"operation", "draw"}, {"start", 50}, {"end", 55}, {"channel", 1},
				{"samples", {0.5, 0.25, 0.0, -0.25, -0.5}}});
		CHECK(drawn.at("length") == g_frames);
		Json clip = f.clipJson();
		REQUIRE(clip.at("processes").size() == 2);
		CHECK(clip.at("processes").at(1).at("type") == "draw");
		const std::vector<float> values{0.5F, 0.25F, 0.0F, -0.25F, -0.5F};
		test::Audio expected = gained;
		for (size_t i = 0; i < values.size(); ++i)
			expected.samples.at(((50 + i) * 2) + 1) = values.at(i);
		CHECK(near(f.played(), expected, 0.0F));
		f.call("history.undo");
		CHECK(near(f.played(), gained, 0.0F));
		f.call("history.redo");
		CHECK(near(f.played(), expected, 0.0F));
		f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
		CHECK(near(f.played(), audio, 0.0F));
	}
}

TEST_CASE("insert silence and draw processes load with the project", "[integration]")
{
	const test::Audio audio = ramp(2);
	Fixture f(audio);
	f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
	f.run("sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}});
	f.run("sampleEditor.process",
		{{"event", f.event}, {"operation", "draw"}, {"start", 50}, {"end", 55}, {"channel", 1},
			{"samples", {0.5, 0.25, 0.0, -0.25, -0.5}}});
	const test::Audio edited = f.played();
	const std::string file = (f.dir.path() / "edited.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	const Json loaded = f.call("project.load", {{"path", file}});
	CHECK(loaded.at("warnings").empty());
	REQUIRE(f.clipJson().at("processes").size() == 2);
	CHECK(f.clipJson().at("processes").at(0).at("type") == "insertSilence");
	CHECK(f.clipJson().at("processes").at(1).at("type") == "draw");
	CHECK(near(f.played(), edited, 0.0F));
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(near(f.played(), audio, 0.0F));
}

TEST_CASE("edits inside and across inserted silence work on the silence", "[integration]")
{
	const test::Audio audio = ramp(2);
	const size_t channels = 2;
	auto insertFrames = [](test::Audio& target, size_t at, size_t count)
	{
		target.samples.insert(
			target.samples.begin() + static_cast<std::ptrdiff_t>(at * channels), count * channels, 0.0F);
	};
	auto appendFrames = [](test::Audio& target, const test::Audio& from, size_t start, size_t end)
	{
		target.samples.insert(target.samples.end(),
			from.samples.begin() + static_cast<std::ptrdiff_t>(start * channels),
			from.samples.begin() + static_cast<std::ptrdiff_t>(end * channels));
	};
	const auto fresh = [&](Fixture& f)
	{
		f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
		f.run(
			"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}});
	};

	SECTION("Draw inside the silence and across its end")
	{
		Fixture f(audio);
		fresh(f);
		REQUIRE(f.played().frames() == g_frames + 150);
		const std::vector<float> inside{0.5F, 0.25F, 0.0F, -0.25F, -0.5F};
		f.run("sampleEditor.process",
			{{"event", f.event}, {"operation", "draw"}, {"start", 250}, {"end", 255}, {"channel", 1},
				{"samples", inside}});
		test::Audio expected = audio;
		insertFrames(expected, 200, 150);
		for (size_t i = 0; i < inside.size(); ++i)
			expected.samples.at(((250 + i) * channels) + 1) = inside.at(i);
		CHECK(near(f.played(), expected, 0.0F));

		const std::vector<float> edge{0.5F, 0.375F, 0.25F, 0.125F, 0.0F, -0.125F, -0.25F, -0.375F, -0.5F, 0.625F};
		f.run("sampleEditor.process",
			{{"event", f.event}, {"operation", "draw"}, {"start", 345}, {"end", 355}, {"channel", 0},
				{"samples", edge}});
		for (size_t i = 0; i < edge.size(); ++i)
			expected.samples.at(((345 + i) * channels) + 0) = edge.at(i);
		CHECK(near(f.played(), expected, 0.0F));
		const std::string file = (f.dir.path() / "silence.dawproject").u8string();
		f.call("project.save", {{"path", file}});
		f.call("project.new");
		const Json loaded = f.call("project.load", {{"path", file}});
		CHECK(loaded.at("warnings").empty());
		CHECK(near(f.played(), expected, 0.0F));
		f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
		CHECK(near(f.played(), audio, 0.0F));
	}

	SECTION("A Delete process added to a section inside the silence")
	{
		Fixture f(audio);
		fresh(f);
		f.run("clip.addProcess", {{"clip", f.clip}, {"type", "delete"}, {"start", 250}, {"end", 300}});
		test::Audio expected;
		expected.channels = 2;
		expected.sampleRate = audio.sampleRate;
		appendFrames(expected, audio, 0, 200);
		insertFrames(expected, 200, 100);
		appendFrames(expected, audio, 200, g_frames);
		CHECK(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 0.0F));
	}

	SECTION("Delete inside the silence")
	{
		Fixture f(audio);
		fresh(f);
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "delete"}, {"start", 250}, {"end", 300}});
		test::Audio expected;
		expected.channels = 2;
		expected.sampleRate = audio.sampleRate;
		appendFrames(expected, audio, 0, 200);
		insertFrames(expected, 200, 100);
		appendFrames(expected, audio, 200, g_frames);
		CHECK(near(f.played(), expected, 0.0F));
	}

	SECTION("Delete across the edge of the silence")
	{
		Fixture f(audio);
		fresh(f);
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "delete"}, {"start", 300}, {"end", 400}});
		test::Audio expected;
		expected.channels = 2;
		expected.sampleRate = audio.sampleRate;
		appendFrames(expected, audio, 0, 200);
		insertFrames(expected, 200, 100);
		appendFrames(expected, audio, 250, g_frames);
		CHECK(near(f.played(), expected, 0.0F));
	}

	SECTION("Deleting just the silence removes its frames")
	{
		Fixture f(audio);
		fresh(f);
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "delete"}, {"start", 200}, {"end", 350}});
		CHECK(near(f.played(), audio, 0.0F));
	}

	SECTION("Paste inside the silence")
	{
		Fixture f(audio);
		f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "copy"}, {"start", 700}, {"end", 1000}});
		f.run(
			"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}});
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "paste"}, {"start", 250}, {"end", 300}});
		test::Audio expected;
		expected.channels = 2;
		expected.sampleRate = audio.sampleRate;
		appendFrames(expected, audio, 0, 200);
		insertFrames(expected, expected.frames(), 50);
		appendFrames(expected, audio, 700, 1000);
		insertFrames(expected, expected.frames(), 50);
		appendFrames(expected, audio, 200, g_frames);
		CHECK(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 0.0F));
	}

	SECTION("Paste across the edge of the silence")
	{
		Fixture f(audio);
		f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "copy"}, {"start", 700}, {"end", 1000}});
		f.run(
			"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}});
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "paste"}, {"start", 300}, {"end", 400}});
		test::Audio expected;
		expected.channels = 2;
		expected.sampleRate = audio.sampleRate;
		appendFrames(expected, audio, 0, 200);
		insertFrames(expected, expected.frames(), 100);
		appendFrames(expected, audio, 700, 1000);
		appendFrames(expected, audio, 250, g_frames);
		CHECK(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 0.0F));
	}

	SECTION("Insert silence and draw inside an inserted silence")
	{
		Fixture f(audio);
		fresh(f);
		f.run(
			"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 250}, {"end", 260}});
		const std::vector<float> inside{0.5F, 0.25F, 0.0F, -0.25F, -0.5F};
		f.run("sampleEditor.process",
			{{"event", f.event}, {"operation", "draw"}, {"start", 252}, {"end", 257}, {"channel", 1},
				{"samples", inside}});
		test::Audio expected = audio;
		insertFrames(expected, 200, 160);
		for (size_t i = 0; i < inside.size(); ++i)
			expected.samples.at(((252 + i) * channels) + 1) = inside.at(i);
		CHECK(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 0.0F));
	}
}

TEST_CASE("a section in inserted silence survives a new version for one event", "[integration]")
{
	const test::Audio audio = ramp(2);
	Fixture f(audio);
	f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
	const int64_t other = f.share();
	f.run("sampleEditor.process",
		{{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}, {"sharedCopies", "all"}});
	const Json drawn = f.run("sampleEditor.process",
		{{"event", other}, {"operation", "draw"}, {"start", 250}, {"end", 255}, {"channel", 1},
			{"samples", {0.5, 0.25, 0.0, -0.25, -0.5}}, {"sharedCopies", "newVersion"}});
	const auto version = drawn.at("clip").get<int64_t>();
	REQUIRE(version != f.clip);
	const test::Audio created = f.playedBy(version);
	REQUIRE(created.frames() == g_frames + 150);
	CHECK(created.samples.at((250 * 2) + 1) == 0.5F);
	CHECK(created.samples.at((254 * 2) + 1) == -0.5F);
	const test::Audio shared = f.playedBy(f.clip);
	REQUIRE(shared.frames() == g_frames + 150);
	CHECK(shared.samples.at((250 * 2) + 1) == 0.0F);
}

TEST_CASE("a section that an earlier process took away does nothing", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.add("gain", {{"gain", -6.0}}, {{"start", 100}, {"end", 300}});
	f.add("delete", Json::object(), {{"start", 100}, {"end", 300}});
	f.run("clip.moveProcess", {{"clip", f.clip}, {"process", f.processId(1)}, {"index", 0}});
	REQUIRE(f.clipJson().at("processes").at(0).at("type") == "delete");
	test::Audio expected = audio;
	expected.samples.erase(expected.samples.begin() + 100, expected.samples.begin() + 300);
	CHECK(f.played().frames() == expected.frames());
	CHECK(near(f.played(), expected, 0.0F));
}

TEST_CASE("processes next to inserted silence keep their source part when the silence goes", "[integration]")
{
	const test::Audio audio = ramp();
	const auto insertFrames = [](test::Audio& target, size_t at, size_t count)
	{ target.samples.insert(target.samples.begin() + static_cast<std::ptrdiff_t>(at), count, 0.0F); };
	const auto setUp = [](Fixture& f)
	{
		f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
		f.run(
			"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}});
	};
	const std::string how = GENERATE(std::string("bypassed"), std::string("removed"), std::string("moved behind"));
	const auto silenceGone = [how](Fixture& f)
	{
		const int64_t silence = f.processId(0);
		if (how == "bypassed")
			f.run("clip.setProcess", {{"clip", f.clip}, {"process", silence}, {"bypass", true}});
		else if (how == "removed")
			f.run("clip.removeProcess", {{"clip", f.clip}, {"process", silence}});
		else
			f.run("clip.moveProcess", {{"clip", f.clip}, {"process", silence}, {"index", 1}});
	};
	const bool staysInFront = how == "moved behind";

	SECTION("a Fade Out ending where the silence begins")
	{
		Fixture f(audio);
		setUp(f);
		f.run("clip.addProcess",
			{{"clip", f.clip}, {"type", "fadeOut"}, {"settings", {{"shape", "linear"}}}, {"start", 100}, {"end", 200}});
		silenceGone(f);
		test::Audio expected = audio;
		for (size_t i = 100; i < 200; ++i)
			expected.samples.at(i) *= static_cast<float>(1.0 - (static_cast<double>(i - 100 + 1) / 100.0));
		if (staysInFront)
			insertFrames(expected, 200, 150);
		REQUIRE(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 1e-6F));
	}

	SECTION("a Gain across the edge of the silence")
	{
		Fixture f(audio);
		setUp(f);
		f.run("clip.addProcess",
			{{"clip", f.clip}, {"type", "gain"}, {"settings", {{"gain", -6.0}}}, {"start", 150}, {"end", 250}});
		silenceGone(f);
		test::Audio expected = audio;
		const auto gain = static_cast<float>(std::pow(10.0, -6.0 / 20.0));
		for (size_t i = 150; i < 200; ++i)
			expected.samples.at(i) *= gain;
		if (staysInFront)
			insertFrames(expected, 200, 150);
		REQUIRE(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 1e-6F));
	}

	SECTION("a section only inside the silence does nothing")
	{
		Fixture f(audio);
		setUp(f);
		f.run("clip.addProcess",
			{{"clip", f.clip}, {"type", "gain"}, {"settings", {{"gain", -6.0}}}, {"start", 250}, {"end", 300}});
		silenceGone(f);
		test::Audio expected = audio;
		if (staysInFront)
			insertFrames(expected, 200, 150);
		REQUIRE(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 0.0F));
	}
}

TEST_CASE("an envelope point inside inserted silence stays in the silence", "[integration]")
{
	const test::Audio audio = ramp();
	const auto insertFrames = [](test::Audio& target, size_t at, size_t count, int channels)
	{
		target.samples.insert(
			target.samples.begin() + static_cast<std::ptrdiff_t>(at * channels), count * channels, 0.0F);
	};
	const auto setUp = [](Fixture& f)
	{
		f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
		f.run(
			"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}});
	};

	SECTION("the stored position, the rendered curve, saving and loading")
	{
		Fixture f(audio);
		setUp(f);
		const int64_t silence = f.processId(0);
		f.run("clip.addProcess",
			{{"clip", f.clip}, {"type", "envelope"},
				{"settings",
					{{"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", 275}, {"volume", -144.0}}}}}}});
		const Json clip = f.clipJson();
		REQUIRE(clip.at("processes").size() == 2);
		const Json& points = clip.at("processes").at(1).at("settings").at("points");
		REQUIRE(points.size() == 2);
		CHECK(points.at(0).at("position") == 0);
		CHECK(points.at(1).at("position") == 200);
		CHECK(points.at(1).at("positionSilence").at("process") == silence);
		CHECK(points.at(1).at("positionSilence").at("offset") == 75);
		test::Audio expected = audio;
		insertFrames(expected, 200, 150, expected.channels);
		for (size_t frame = 0; frame < expected.frames(); ++frame)
			for (int c = 0; c < expected.channels; ++c)
				expected.samples.at((frame * static_cast<size_t>(expected.channels)) + static_cast<size_t>(c)) *=
					frame < 275 ? static_cast<float>(1.0 - (static_cast<double>(frame) / 275.0)) : 0.0F;
		REQUIRE(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 1e-6F));
		// Frame 100 is halfway along the 275-frame ramp, not along a 350-frame one.
		CHECK(f.played().samples.at(100) ==
			Catch::Approx(static_cast<double>(audio.samples.at(100)) * (1.0 - (100.0 / 275.0))).margin(1e-6));

		const std::string file = (f.dir.path() / "envelope.dawproject").u8string();
		f.call("project.save", {{"path", file}});
		f.call("project.new");
		const Json loaded = f.call("project.load", {{"path", file}});
		CHECK(loaded.at("warnings").empty());
		const Json savedClip = f.clipJson();
		const Json& saved = savedClip.at("processes").at(1).at("settings").at("points");
		REQUIRE(saved.size() == 2);
		CHECK(saved.at(1).at("position") == 200);
		CHECK(saved.at(1).at("positionSilence").at("process") == silence);
		CHECK(saved.at(1).at("positionSilence").at("offset") == 75);
		CHECK(near(f.played(), expected, 0.0F));
	}

	SECTION("a point in audio pasted into the silence")
	{
		const test::Audio stereo = ramp(2);
		Fixture f(stereo);
		f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "copy"}, {"start", 700}, {"end", 1000}});
		f.run(
			"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 200}, {"end", 350}});
		f.run("sampleEditor.process", {{"event", f.event}, {"operation", "paste"}, {"start", 250}, {"end", 300}});
		const test::Audio before = f.played();
		f.run("clip.addProcess",
			{{"clip", f.clip}, {"type", "envelope"},
				{"settings",
					{{"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", 275}, {"volume", -144.0}}}}}}});
		const Json clip = f.clipJson();
		REQUIRE(clip.at("processes").size() == 3);
		const Json& point = clip.at("processes").at(2).at("settings").at("points").at(1);
		CHECK(point.at("position") == 200);
		CHECK(point.at("positionSilence").at("process") == f.processId(0));
		CHECK(point.at("positionSilence").at("offset").get<double>() ==
			Catch::Approx(50.0 + (25.0 * 50.0 / 300.0)).margin(1e-9));
		test::Audio expected = before;
		for (size_t frame = 0; frame < expected.frames(); ++frame)
			for (int c = 0; c < expected.channels; ++c)
				expected.samples.at((frame * static_cast<size_t>(expected.channels)) + static_cast<size_t>(c)) *=
					frame < 275 ? static_cast<float>(1.0 - (static_cast<double>(frame) / 275.0)) : 0.0F;
		REQUIRE(f.played().frames() == expected.frames());
		CHECK(near(f.played(), expected, 1e-6F));
	}
}

TEST_CASE("conforming scales envelope points inside inserted silence", "[integration]")
{
	test::Audio audio = ramp();
	audio.sampleRate = 44100;
	audio.samples.resize(8820);
	Fixture f(audio);
	f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
	f.run("sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 2000}, {"end", 2200}});
	const int64_t silence = f.processId(0);
	f.run("clip.addProcess",
		{{"clip", f.clip}, {"type", "envelope"},
			{"settings",
				{{"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", 2100}, {"volume", -144.0}}}}}}});
	const Json beforeClip = f.clipJson();
	const Json& beforePoints = beforeClip.at("processes").at(1).at("settings").at("points");
	REQUIRE(beforePoints.size() == 2);
	CHECK(beforePoints.at(1).at("position") == 2000);
	CHECK(beforePoints.at(1).at("positionSilence").at("offset") == 100);

	f.run("media.conform", Json::object());
	const Json afterClip = f.clipJson();
	const Json& points = afterClip.at("processes").at(1).at("settings").at("points");
	REQUIRE(points.size() == 2);
	const double ratio = 9600.0 / 8820.0;
	CHECK(points.at(1).at("position").get<double>() == Catch::Approx(2000.0 * ratio).margin(1e-9));
	CHECK(points.at(1).at("positionSilence").at("offset").get<double>() == Catch::Approx(100.0 * ratio).margin(1e-9));
	CHECK(points.at(1).at("positionSilence").at("process") == silence);
}

TEST_CASE("deleting a whole clip or a section with events", "[integration]")
{
	SECTION("a stack that leaves no audio is refused")
	{
		Fixture f(ramp());
		CHECK_THAT(
			f.fails("clip.addProcess", {{"clip", f.clip}, {"type", "delete"}}), ContainsSubstring("leaves no audio"));
		CHECK_THAT(
			f.fails("clip.addProcess", {{"clip", f.clip}, {"type", "cut"}}), ContainsSubstring("leaves no audio"));
		CHECK(f.clipJson().at("processes").empty());
		CHECK(f.played().frames() == g_frames);
	}

	SECTION("an event inside a deleted section goes away")
	{
		const test::Audio audio = ramp();
		Fixture f(audio);
		const int64_t inside =
			f.call("audioEvent.add",
				 {{"track", f.track}, {"clip", f.clip}, {"position", 96000}, {"offset", 150}, {"length", 50}})
				.at("event")
				.at("id")
				.get<int64_t>();
		f.add("delete", Json::object(), {{"start", 100}, {"end", 300}});
		const Json project = f.call("project.get");
		bool found = false;
		for (const Json& event : project.at("audioEvents"))
		{
			found = found || event.at("id") == inside;
			if (event.at("id") == f.event)
				CHECK(event.at("length") == g_frames - 200);
		}
		CHECK(!found);
	}

	SECTION("an event inside a bypassed Delete goes away when it is enabled")
	{
		const test::Audio audio = ramp();
		Fixture f(audio);
		f.add("delete", Json::object(), {{"start", 100}, {"end", 300}});
		f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"bypass", true}});
		REQUIRE(f.clipJson().at("media") == f.original);
		const int64_t inside =
			f.call("audioEvent.add",
				 {{"track", f.track}, {"clip", f.clip}, {"position", 96000}, {"offset", 150}, {"length", 50}})
				.at("event")
				.at("id")
				.get<int64_t>();
		f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"bypass", false}});
		const Json project = f.call("project.get");
		bool found = false;
		for (const Json& event : project.at("audioEvents"))
		{
			found = found || event.at("id") == inside;
			if (event.at("id") == f.event)
				CHECK(event.at("length") == g_frames - 200);
		}
		CHECK(!found);
	}
}

TEST_CASE("a paste's media file stays with the clip, and media.remove refuses it", "[integration]")
{
	const test::Audio audio = ramp(2);
	Fixture f(audio);
	f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
	f.run("sampleEditor.process", {{"event", f.event}, {"operation", "copy"}, {"start", 700}, {"end", 1000}});
	f.run("sampleEditor.process", {{"event", f.event}, {"operation", "paste"}, {"start", 100}, {"end", 300}});
	const Json clip = f.clipJson();
	REQUIRE(clip.at("processes").size() == 1);
	const int64_t pasteMedia = clip.at("processes").at(0).at("settings").at("media").get<int64_t>();
	const test::Audio edited = f.played();

	CHECK_THAT(f.fails("media.remove", {{"media", pasteMedia}}), ContainsSubstring("used by clip"));
	CHECK(f.clipJson().at("processes").size() == 1);

	// Another clip that plays the pasted file can go; the paste keeps it in the pool.
	const int64_t player = f.call("clip.add", {{"media", pasteMedia}}).at("clip").at("id").get<int64_t>();
	f.call("pool.remove", {{"clips", {player}}});
	bool kept = false;
	const Json project = f.call("project.get");
	REQUIRE(project.is_object());
	for (const Json& media : project.at("media"))
		kept = kept || media.at("id") == pasteMedia;
	CHECK(kept);
	CHECK(f.clipJson().at("processes").size() == 1);
	CHECK(near(f.played(), edited, 0.0F));
}

namespace
{
	// The rendered files in the project's media folder.
	size_t renderedFiles(const Fixture& f)
	{
		size_t count = 0;
		std::error_code error;
		for (std::filesystem::directory_iterator it(f.dir.path() / "Audio", error);
			!error && it != std::filesystem::directory_iterator(); it.increment(error))
			count += it->path().extension() == ".wav" ? 1 : 0;
		return count;
	}
}

TEST_CASE("a processing job that the project changed under fails and leaves nothing behind", "[integration]")
{
	Fixture f(ramp());
	const Json before = f.call("project.get");
	test::HeldJob held(f.engine, "clip.process");
	const Json started = f.call("clip.addProcess", {{"clip", f.clip}, {"type", "gain"}, {"settings", {{"gain", -6}}}});
	const uint64_t job = started.at("job").at("id").get<uint64_t>();
	REQUIRE(held.waitUntilHeld());
	f.call("track.add", {{"type", "audio"}});
	REQUIRE(held.release());

	const Json done = test::waitForJob(f.client, job);
	CHECK(done.at("state") == "failed");
	CHECK_THAT(done.at("error").get<std::string>(), ContainsSubstring("project changed meanwhile"));
	const Json clip = f.clipJson();
	CHECK(clip.at("media") == f.original);
	CHECK(clip.at("processes").empty());
	CHECK(renderedFiles(f) == 0);
	CHECK(f.call("project.get").at("media") == before.at("media"));
}

TEST_CASE("a cancelled processing job leaves the clip as it was", "[integration]")
{
	Fixture f(ramp());
	f.add("gain", {{"gain", -6.0}});
	const Json before = f.call("project.get");
	const size_t files = renderedFiles(f);
	const size_t steps = f.steps();

	test::HeldJob held(f.engine, "clip.process");
	const Json started = f.call("clip.addProcess", {{"clip", f.clip}, {"type", "reverse"}});
	const uint64_t job = started.at("job").at("id").get<uint64_t>();
	REQUIRE(held.waitUntilHeld());
	CHECK(f.call("job.cancel", {{"job", job}}).at("job").at("state") == "running");
	REQUIRE(held.release());

	CHECK(test::waitForJob(f.client, job).at("state") == "cancelled");
	CHECK(f.call("project.get") == before);
	CHECK(renderedFiles(f) == files);
	CHECK(f.steps() == steps);
}

TEST_CASE("processes made permanent come back with an undo", "[integration]")
{
	Fixture f(ramp());
	f.add("gain", {{"gain", -6.0}});
	const Json processed = f.clipJson();
	f.call("clip.makeProcessingPermanent", {{"clip", f.clip}});
	REQUIRE(f.clipJson().at("processes").empty());

	f.call("history.undo");
	CHECK(f.clipJson() == processed);
	CHECK(f.clipJson().at("sourceMedia") == f.original);
	f.call("history.redo");
	CHECK(f.clipJson().at("processes").empty());
	CHECK(f.clipJson().at("sourceMedia") == 0);
}

TEST_CASE("processes are saved with the project and the source stays in the pool", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.add("gain", {{"gain", -6.0}});
	f.add("reverse");
	const Json before = f.clipJson();

	f.call("pool.removeUnused");
	bool kept = false;
	const Json project = f.call("project.get");
	for (const Json& media : project.at("media"))
		kept = kept || media.at("id") == f.original;
	CHECK(kept);

	const std::string file = (f.dir.path() / "processed.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(f.clipJson() == before);
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.played().samples == audio.samples);
}

TEST_CASE("a project loads without processes that don't fit the clip, with warnings", "[integration]")
{
	Fixture f(ramp());
	f.add("gain", {{"gain", -6.0}});
	const std::string file = (f.dir.path() / "edited.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& clips = extension.at("project").at("clips");
	Json* edited = nullptr;
	for (Json& clip : clips)
		if (clip.at("id") == f.clip)
			edited = &clip;
	REQUIRE(edited != nullptr);
	(*edited)["processes"] = Json::array({
		{{"id", 0}, {"type", "gain"}, {"settings", {{"gain", -6.0}}}},
		{{"id", 0}, {"type", "stereoFlip"}, {"settings", {{"mode", "merge"}}}},
		{{"id", 0}, {"type", "envelope"}, {"settings", Json::object()}},
		{{"id", 0}, {"type", "voodoo"}, {"settings", Json::object()}},
		{{"id", 0}, {"type", "gain"}, {"settings", {{"gain", "loud"}}}},
		{{"id", 0}, {"type", "gain"}, {"start", 5000}, {"end", 20000}},
		{{"id", 1000000}, {"type", "gain"}, {"settings", {{"gain", 0.0}}}},
	});
	extension["project"].erase("nextId");
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);

	f.call("project.new");
	const Json loaded = f.call("project.load", {{"path", file}});
	const Json& warnings = loaded.at("warnings");
	REQUIRE(warnings.size() == 5);
	const auto warned = [&warnings](const std::string& text)
	{
		return std::any_of(warnings.begin(), warnings.end(),
			[&text](const Json& warning) { return warning.get<std::string>().find(text) != std::string::npos; });
	};
	CHECK(warned("Stereo Flip"));
	CHECK(warned("needs points"));
	CHECK(warned("voodoo"));
	CHECK(warned("gain must be a number"));
	CHECK(warned("section"));

	const Json clip = f.clipJson();
	CHECK(clip.at("sourceMedia") == f.original);
	const Json& processes = clip.at("processes");
	REQUIRE(processes.size() == 2);
	CHECK(processes.at(0).at("settings").at("gain") == -6.0);
	CHECK(processes.at(1).at("id") == 1000000);
	CHECK(processes.at(1).at("settings").at("gain") == 0.0);
	CHECK(processes.at(0).at("id") != 0);
	CHECK(processes.at(0).at("id") != processes.at(1).at("id"));
	CHECK(processes.at(0).at("id") > 1000000);

	// New processes get ids after the loaded ones, and the stack renders without the left-out processes.
	f.add("gain", {{"gain", -3.0}});
	const Json after = f.clipJson();
	REQUIRE(after.at("processes").size() == 3);
	CHECK(after.at("processes").at(2).at("id") > 1000000);
	CHECK(after.at("processes").at(2).at("id") != after.at("processes").at(0).at("id"));
}

TEST_CASE("conforming files moves process sections and envelope points", "[integration]")
{
	test::Audio audio = ramp();
	audio.sampleRate = 44100;
	audio.samples.resize(8820);
	Fixture f(audio);
	f.add("gain", {{"gain", -6.0}}, {{"start", 1000}, {"end", 5000}});
	f.add("envelope", {{"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", 8820}, {"volume", 0.0}}}}});

	const Json conformed = f.run("media.conform", Json::object());
	CHECK(conformed.at("media").size() == 3);
	const Json clip = f.clipJson();
	REQUIRE(clip.at("processes").size() == 2);
	const double ratio = 9600.0 / 8820.0;
	CHECK(clip.at("processes").at(0).at("start").get<double>() == Catch::Approx(1000.0 * ratio).margin(1e-9));
	CHECK(clip.at("processes").at(0).at("end").get<double>() == Catch::Approx(5000.0 * ratio).margin(1e-9));
	const Json& points = clip.at("processes").at(1).at("settings").at("points");
	REQUIRE(points.size() == 2);
	CHECK(points.at(0).at("position") == 0);
	CHECK(points.at(1).at("position") == 9600);

	// The next change renders from the conformed source, with the process at the moved section.
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"bypass", false}});
	const Json project = f.call("project.get");
	const int64_t sourceId = f.clipJson().at("sourceMedia").get<int64_t>();
	std::string sourcePath;
	for (const Json& media : project.at("media"))
		if (media.at("id") == sourceId)
			sourcePath = media.at("path").get<std::string>();
	REQUIRE(!sourcePath.empty());
	const test::Audio source = test::readWav(sourcePath);
	const test::Audio out = f.played();
	REQUIRE(out.frames() == 9600);
	const auto gain = static_cast<float>(std::pow(10.0, -6.0 / 20.0));
	CHECK(out.samples.at(1087) == Catch::Approx(source.samples.at(1087)).margin(1e-6));
	CHECK(out.samples.at(1088) == Catch::Approx(source.samples.at(1088) * gain).margin(1e-6));
}

TEST_CASE("conforming scales a section inside pasted or stretched audio without rounding", "[integration]")
{
	test::Audio audio = ramp();
	audio.sampleRate = 44100;
	audio.samples.resize(8820);
	Fixture f(audio);
	f.add("timeStretch", {{"ratio", 1000.0}, {"preset", "efficient"}}, {{"start", 100}, {"end", 200}});
	f.add("gain", {{"gain", -6.0}}, {{"start", 601}, {"end", 651}});
	const double before = f.clipJson().at("processes").at(1).at("start").get<double>();
	REQUIRE(before != std::floor(before));
	f.run("media.conform", Json::object());
	const double after = f.clipJson().at("processes").at(1).at("start").get<double>();
	CHECK(after == Catch::Approx(before * (9600.0 / 8820.0)).margin(1e-9));
}

TEST_CASE("relinking a processed clip's source to another length is refused, and its files rescale its processes",
	"[integration]")
{
	Fixture f(ramp());
	f.add("gain", {{"gain", -6.0}}, {{"start", 1000}, {"end", 5000}});
	const Json before = f.call("project.get");
	const size_t steps = f.steps();

	test::Audio shorter = ramp();
	shorter.samples.resize(4000);
	const std::filesystem::path other = f.dir.path() / "other.wav";
	test::writeWav(other, shorter);
	CHECK_THAT(f.fails("media.relink", {{"files", Json::array({{{"media", f.original}, {"path", other.u8string()}}})}}),
		ContainsSubstring("source"));
	CHECK(f.call("project.get") == before);
	CHECK(f.steps() == steps);

	// Both files of the processed clip relinked to a shorter file keep the processes within its new length.
	test::Audio shortFile = ramp();
	shortFile.samples.resize(3000);
	const std::filesystem::path replacement = f.dir.path() / "replacement.wav";
	test::writeWav(replacement, shortFile);
	const Json& clip = f.clipJson();
	const int64_t rendered = clip.at("media").get<int64_t>();
	f.call("media.relinkResampled",
		{{"files",
			Json::array({{{"media", f.original}, {"path", replacement.u8string()}},
				{{"media", rendered}, {"path", replacement.u8string()}}})}});
	const Json moved = f.clipJson();
	REQUIRE(moved.at("processes").size() == 1);
	CHECK(moved.at("processes").at(0).at("start") == 1000);
	CHECK(moved.at("processes").at(0).at("end") == 3000);
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"bypass", false}});
	CHECK(f.played().frames() == 3000);
}

TEST_CASE("media.removeMissing removes a processed clip whose source file is missing", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.add("gain", {{"gain", -6.0}});
	const int64_t rendered = f.clipJson().at("media").get<int64_t>();
	REQUIRE(rendered != f.original);
	test::settlePeaks(f.client);
	std::filesystem::remove(f.path);

	const Json removed = f.call("media.removeMissing");
	CHECK(removed.at("media") == Json::array({f.original}));
	CHECK(removed.at("clips") == Json::array({f.clip}));
	CHECK(removed.at("events") == Json::array({f.event}));
	const Json project = f.call("project.get");
	CHECK(project.at("clips").empty());
	CHECK(project.at("audioEvents").empty());
	bool renderedKept = false;
	for (const Json& media : project.at("media"))
		renderedKept = renderedKept || media.at("id") == rendered;
	CHECK(renderedKept);
	f.call("history.undo");
	const Json restored = f.clipJson();
	CHECK(restored.at("sourceMedia") == f.original);
	CHECK(restored.at("processes").size() == 1);
}

TEST_CASE("a saved project has a processed clip's source and last rendering, none before (#2831)", "[integration]")
{
	Fixture f(ramp());
	const std::string song = (f.dir.path() / "song.dawproject").u8string();
	const auto saved = [&f, &song]
	{
		f.call("project.save");
		size_t files = 0;
		for (const auto& [name, bytes] : test::readZip(song))
			files += name.rfind("audio/", 0) == 0 ? 1 : 0;
		CHECK(Json::parse(test::readZip(song).at("gnubase.json")).at("project").at("media").size() == files);
		return files;
	};

	f.add("gain", {{"gain", -6.0}});
	f.add("reverse");
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"settings", {{"gain", -12.0}}}});
	const test::Audio processed = f.played();
	CHECK(saved() == 2); // the source and the rendering the clip plays

	// Undo still has the renderings in between, and a save then keeps the one the clip plays again.
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.played().frames() == g_frames);
	CHECK(saved() == 2);
	f.call("history.redo");
	f.call("history.redo");
	CHECK(test::compareAudio(f.played(), processed, 0.0F).equal);

	// Without processes the clip plays its source alone, and made permanent its rendering alone.
	f.call("clip.makeProcessingPermanent", {{"clip", f.clip}});
	CHECK(saved() == 1);
	f.call("history.undo");
	CHECK(saved() == 2);
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(saved() == 1);
	CHECK(test::compareAudio(f.played(), ramp(), 0.0F).equal);
}

TEST_CASE("a loaded project leaves out the source of processing made permanent (#2831)", "[integration]")
{
	Fixture f(ramp());
	const std::string song = (f.dir.path() / "song.dawproject").u8string();
	f.add("reverse");
	f.call("project.save");
	f.call("project.load", {{"path", song}});
	f.call("clip.makeProcessingPermanent", {{"clip", f.clip}});
	f.call("project.save");
	f.call("project.load", {{"path", song}});
	CHECK(f.call("project.get").at("media").size() == 1);
}

TEST_CASE("a backup has a processed clip's source and last rendering, none before (#2831)", "[integration]")
{
	Fixture f(ramp());
	f.add("gain", {{"gain", -6.0}});
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"settings", {{"gain", -12.0}}}});
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"settings", {{"gain", -18.0}}}});
	const test::Audio processed = f.played();

	const auto folder = f.dir.path() / "backup";
	const Json result = f.run("project.backup", {{"folder", folder.u8string()}});
	size_t files = 0; // the audio files, not the peak files beside them
	for (const auto& entry : std::filesystem::directory_iterator(folder / "Audio"))
		files += entry.path().extension() == ".wav" ? 1 : 0;
	CHECK(files == 2);

	f.call("project.load", {{"path", result.at("file")}});
	CHECK(f.call("project.get").at("media").size() == 2);
	CHECK(test::compareAudio(f.played(), processed, 0.0F).equal);
}

TEST_CASE("a process for one event of a shared clip gives it a new version, or changes all copies", "[integration]")
{
	const test::Audio audio = ramp();
	test::Audio reversed = audio;
	std::reverse(reversed.samples.begin(), reversed.samples.end());
	Fixture f(audio);
	const int64_t other = f.share();
	f.call("clip.addRegion", {{"clip", f.clip}, {"start", 100}, {"end", 200}});
	const Json before = f.call("project.get");
	const size_t steps = f.steps();
	Json parameters = {{"event", f.event}, {"type", "reverse"}};
	CHECK(f.fails("clip.addProcess", parameters) == "choose sharedCopies: newVersion or all");

	SECTION("newVersion")
	{
		parameters["sharedCopies"] = "newVersion";
		const Json result = f.run("clip.addProcess", parameters);
		const int64_t version = f.clipOf(f.event);
		CHECK(version != f.clip);
		CHECK(result.at("clip") == version);
		CHECK(f.playedBy(version).samples == reversed.samples);
		CHECK(f.item("clips", version).at("sourceMedia") == f.original);
		// The other event plays the clip as it was, whose region the new version has a copy of.
		CHECK(f.clipOf(other) == f.clip);
		CHECK(f.clipJson() == before.at("clips").at(0));
		CHECK(f.played().samples == audio.samples);
		const Json region = f.item("clips", version).at("regions").at(0);
		CHECK(region.at("start") == 100);
		CHECK(region.at("id") != f.clipJson().at("regions").at(0).at("id"));
	}
	SECTION("all")
	{
		parameters["sharedCopies"] = "all";
		CHECK(f.run("clip.addProcess", parameters).at("clip") == f.clip);
		CHECK(f.clipOf(f.event) == f.clip);
		CHECK(f.clipOf(other) == f.clip);
		CHECK(f.played().samples == reversed.samples);
	}

	CHECK(f.steps() == steps + 1);
	const Json after = f.call("project.get");
	f.call("history.undo");
	CHECK(f.call("project.get").at("clips") == before.at("clips"));
	CHECK(f.call("project.get").at("audioEvents") == before.at("audioEvents"));
	f.call("history.redo");
	CHECK(f.call("project.get").at("clips") == after.at("clips"));
	CHECK(f.call("project.get").at("audioEvents") == after.at("audioEvents"));
}

TEST_CASE("one event's processes change in a new version, while the other copies keep theirs", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	const int64_t other = f.share();
	f.add("gain", {{"gain", -6.0}});
	f.add("reverse");
	const Json before = f.clipJson();
	const std::vector<float> processed = f.played().samples;
	const Json newVersion = {{"event", f.event}, {"sharedCopies", "newVersion"}};
	const auto with = [&](const Json& more)
	{
		Json parameters = newVersion;
		parameters.update(more);
		return parameters;
	};

	SECTION("remove")
	{
		f.run("clip.removeProcess", with({{"all", true}}));
		CHECK(f.playedBy(f.clipOf(f.event)).samples == audio.samples);
	}
	SECTION("change")
	{
		const Json result =
			f.run("clip.setProcess", with({{"process", f.processId(1)}, {"bypass", true}})).at("processes");
		CHECK(near(f.playedBy(f.clipOf(f.event)), times(audio, static_cast<float>(std::pow(10.0, -6.0 / 20.0)))));
		// The new version's processes have IDs of their own, which its next edit takes.
		CHECK(result.at(0).at("id") != f.processId(0));
		CHECK(result.at(1).at("id") != f.processId(1));
		f.run("clip.removeProcess", {{"event", f.event}, {"process", result.at(0).at("id")}});
		CHECK(f.playedBy(f.clipOf(f.event)).samples == audio.samples);
	}
	SECTION("move")
	{
		f.run("clip.moveProcess", with({{"process", f.processId(1)}, {"index", 0}}));
		CHECK(f.item("clips", f.clipOf(f.event)).at("processes").at(0).at("type") == "reverse");
	}

	CHECK(f.clipOf(f.event) != f.clip);
	CHECK(f.clipOf(other) == f.clip);
	CHECK(f.clipJson() == before);
	CHECK(f.played().samples == processed);
}

TEST_CASE("sampler tracks and drum pads count as users of a clip that an event's processing changes", "[integration]")
{
	Fixture f(ramp());
	SECTION("sampler track")
	{
		f.call("sampler.create", {{"clip", f.clip}});
	}
	SECTION("drum pad")
	{
		const Json drums = f.call("drum.create", {{"kit", false}}).at("track").at("id");
		f.call("drum.loadPad", {{"track", drums}, {"pad", 36}, {"clip", f.clip}});
	}
	const Json before = f.call("project.get");
	Json parameters = {{"event", f.event}, {"type", "reverse"}};
	CHECK_THAT(f.fails("clip.addProcess", parameters), ContainsSubstring("choose sharedCopies"));
	parameters["sharedCopies"] = "newVersion";
	f.run("clip.addProcess", parameters);
	CHECK(f.clipOf(f.event) != f.clip);
	CHECK(f.clipJson() == before.at("clips").at(0));
	CHECK(f.call("project.get").at("channels") == before.at("channels"));
}

TEST_CASE("processing by event: the only user needs no choice, and locks count for what changes", "[integration]")
{
	Fixture f(ramp());
	const Json byEvent = {{"event", f.event}, {"type", "reverse"}};
	CHECK(f.run("clip.addProcess", byEvent).at("clip") == f.clip);
	CHECK(f.clipOf(f.event) == f.clip);
	Json alone = byEvent; // nor does it need a new version
	alone["sharedCopies"] = "newVersion";
	CHECK(f.run("clip.addProcess", alone).at("clip") == f.clip);
	CHECK(f.clipOf(f.event) == f.clip);

	CHECK_THAT(f.fails("clip.addProcess", {{"type", "reverse"}}), ContainsSubstring("give a clip"));
	CHECK_THAT(f.fails("clip.addProcess", {{"clip", f.clip}, {"event", f.event}, {"type", "reverse"}}),
		ContainsSubstring("give a clip"));
	CHECK_THAT(f.fails("clip.addProcess", {{"event", 999}, {"type", "reverse"}}), ContainsSubstring("no audio event"));
	CHECK_THAT(f.fails("clip.addProcess", {{"clip", f.clip}, {"type", "reverse"}, {"sharedCopies", "newVersion"}}),
		ContainsSubstring("give the event"));

	// A locked copy keeps its audio when another event gets a new version, but not when all are processed.
	const int64_t other = f.share();
	f.call("event.set", {{"events", {other}}, {"lock", true}});
	Json parameters = byEvent;
	parameters["sharedCopies"] = "all";
	CHECK_THAT(f.fails("clip.addProcess", parameters), ContainsSubstring("locked"));
	parameters["sharedCopies"] = "newVersion";
	parameters["event"] = other;
	CHECK_THAT(f.fails("clip.addProcess", parameters), ContainsSubstring("locked"));
	parameters["event"] = f.event;
	f.run("clip.addProcess", parameters);
	CHECK(f.clipOf(f.event) != f.clip);
	CHECK(f.clipOf(other) == f.clip);
}

TEST_CASE(
	"a new version for an event in a shared audio part is its counterparts' too, not other events'", "[integration]")
{
	Fixture f(ramp());
	const int64_t outside = f.share();
	const Json part = f.call("event.toPart", {{"events", {f.event}}}).at("events").at(0);
	const Json copy =
		f.call("event.copy", {{"events", {part}}, {"delta", 192000}, {"shared", true}}).at("events").at(0);
	f.call("event.set", {{"events", {copy}}, {"lock", true}}); // only the event's own part can refuse
	Json parameters = {{"event", f.event}, {"type", "reverse"}, {"sharedCopies", "newVersion"}};
	f.run("clip.addProcess", parameters);
	const int64_t version = f.clipOf(f.event);
	CHECK(version != f.clip);
	const Json events = f.call("project.get").at("audioEvents");
	REQUIRE(events.size() == 3);
	for (const Json& event : events)
		CHECK(event.at("clip") == (event.at("id") == outside ? f.clip : version));
	const Json parts = f.call("project.get").at("audioParts");
	REQUIRE(parts.size() == 2);
	for (const Json& each : parts)
		CHECK(each.at("lock") == (each.at("id") == copy));
}

TEST_CASE("processes that change the length: the audio, the clip and its event get longer or shorter", "[integration]")
{
	const test::Audio audio = sine(g_frames);
	Fixture f(audio);
	const Json eventBefore = f.item("audioEvents", f.event);

	SECTION("resample to a higher rate plays slower and lower")
	{
		f.add("resample", {{"difference", 100.0}});
		const test::Audio out = f.played();
		REQUIRE(out.frames() == 2 * g_frames);
		// 440 Hz at half the speed: 220 Hz.
		for (int frame = 2000; frame < 2400; ++frame)
			CHECK(out.samples.at(static_cast<size_t>(frame)) ==
				Catch::Approx(0.5 * std::sin(2.0 * 3.14159265358979 * 220.0 * frame / 48000.0)).margin(0.001));
	}
	SECTION("time stretch keeps the pitch")
	{
		f.add("timeStretch", {{"ratio", 200.0}});
		const test::Audio out = f.played();
		REQUIRE(out.frames() == 2 * g_frames);
		int rising = 0;
		for (size_t i = 4801; i < 14401; ++i)
			rising += out.samples[i - 1] < 0.0F && out.samples[i] >= 0.0F ? 1 : 0;
		CHECK(rising == Catch::Approx(88).margin(2)); // 440 Hz over 0.2 s
	}
	SECTION("a pitch shift without time correction is a change of speed")
	{
		f.add("pitchShift", {{"semitones", 12}, {"timeCorrection", false}});
		const test::Audio out = f.played();
		REQUIRE(out.frames() == g_frames / 2);
		for (int frame = 2000; frame < 2200; ++frame)
			CHECK(out.samples.at(static_cast<size_t>(frame)) ==
				Catch::Approx(0.5 * std::sin(2.0 * 3.14159265358979 * 880.0 * frame / 48000.0)).margin(0.001));
	}

	const auto length = static_cast<int64_t>(f.played().frames());
	CHECK(f.item("media", f.clipJson().at("media").get<int64_t>()).at("length") == length);
	CHECK(f.item("audioEvents", f.event).at("offset") == 0);
	CHECK(f.item("audioEvents", f.event).at("length") == length);

	// Without the process, the audio is the original bit for bit and the event is as long as before.
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.clipJson().at("media") == f.original);
	CHECK(f.played().samples == audio.samples);
	CHECK(f.item("audioEvents", f.event) == eventBefore);
	f.call("history.undo");
	CHECK(f.item("audioEvents", f.event).at("length") == length);
	f.call("history.undo");
	CHECK(f.item("audioEvents", f.event) == eventBefore);
}

TEST_CASE("what lies on a clip follows a section that a process makes longer", "[integration]")
{
	Fixture f(ramp());
	const auto addEvent = [&f](int64_t offset, int64_t length)
	{
		return f
			.call("audioEvent.add",
				{{"track", f.track}, {"clip", f.clip}, {"position", 96000}, {"offset", offset}, {"length", length}})
			.at("event")
			.at("id")
			.get<int64_t>();
	};
	const int64_t before = addEvent(0, 1000);
	const int64_t section = addEvent(2000, 2000);
	const int64_t across = addEvent(3000, 2000);
	const int64_t after = addEvent(5000, 4600);
	f.call("audioEvent.setFades", {{"event", section}, {"fadeIn", {{"length", 500}}}, {"fadeOut", {{"length", 200}}}});
	f.call("audioEvent.setVolumeCurve",
		{{"event", across},
			{"points", {{{"position", 3500}, {"volume", -6.0}}, {{"position", 4500}, {"volume", 0.0}}}}});
	f.call("event.setSnapPoint", {{"events", {after}}, {"position", 97000}});
	for (const int64_t position : {1000, 3000, 6000})
		f.call("clip.addHitpoint", {{"clip", f.clip}, {"position", position}});
	f.call("clip.addRegion", {{"clip", f.clip}, {"start", 2500}, {"end", 6000}});
	f.call("clip.addWarpMarker", {{"clip", f.clip}, {"position", 5000}, {"target", 5000}});
	const Json clipBefore = f.clipJson();

	f.add("timeStretch", {{"ratio", 200.0}}, {{"start", 2000}, {"end", 4000}});
	REQUIRE(f.played().frames() == g_frames + 2000);
	const auto plays = [&f](int64_t id, int64_t offset, int64_t length)
	{
		const Json event = f.item("audioEvents", id);
		INFO(event.dump());
		CHECK(event.at("offset") == offset);
		CHECK(event.at("length") == length);
	};
	plays(before, 0, 1000);
	plays(section, 2000, 4000);
	plays(across, 4000, 3000);
	plays(after, 7000, 4600);
	const Json stretched = f.item("audioEvents", section);
	CHECK(stretched.at("fadeIn").at("length") == 1000);
	CHECK(stretched.at("fadeOut").at("length") == 400);
	const Json curve = f.item("audioEvents", across).at("volumeCurve");
	CHECK(curve.at(0).at("position") == 5000);
	CHECK(curve.at(1).at("position") == 6500);
	CHECK(f.item("audioEvents", after).at("snapPoint") == 8000);
	const Json clip = f.clipJson();
	CHECK(clip.at("hitpoints").at(0).at("position") == 1000);
	CHECK(clip.at("hitpoints").at(1).at("position") == 4000);
	CHECK(clip.at("hitpoints").at(2).at("position") == 8000);
	CHECK(clip.at("regions").at(0).at("start") == 3000);
	CHECK(clip.at("regions").at(0).at("end") == 8000);
	CHECK(clip.at("warp").at("markers").at(0).at("position") == 7000);
	CHECK(clip.at("warp").at("markers").at(0).at("target") == 7000);

	// Bypassing the process takes everything back, as it is the process that moved it.
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"bypass", true}});
	plays(section, 2000, 2000);
	plays(across, 3000, 2000);
	const Json bypassed = f.clipJson();
	CHECK(bypassed.at("hitpoints") == clipBefore.at("hitpoints"));
	CHECK(bypassed.at("regions") == clipBefore.at("regions"));
	CHECK(bypassed.at("warp") == clipBefore.at("warp"));
}

TEST_CASE("an event of a stretched clip that becomes tiny keeps a frame", "[integration]")
{
	Fixture f(ramp());
	const int64_t tiny = f.call("audioEvent.add",
							  {{"track", f.track}, {"clip", f.clip}, {"position", 0}, {"offset", 9598}, {"length", 2}})
							 .at("event")
							 .at("id")
							 .get<int64_t>();
	f.add("timeStretch", {{"ratio", 10.0}});
	REQUIRE(f.played().frames() == g_frames / 10);
	CHECK(f.item("audioEvents", tiny).at("offset") == 959);
	CHECK(f.item("audioEvents", tiny).at("length") == 1);
}

TEST_CASE(
	"a section on a stretched clip is of the audio that is there, whatever the stretch does later", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.add("resample", {{"difference", 100.0}}, {{"start", 0}, {"end", 1000}});
	// In the clip's frames as it plays now: once behind the longer section, once inside it, where a frame is half one
	// of the source.
	f.add("silence", Json::object(), {{"start", 3000}, {"end", 4000}});
	f.add("silence", Json::object(), {{"start", 501}, {"end", 504}});
	const Json clip = f.clipJson();
	CHECK(clip.at("processes").at(1).at("start") == 2000);
	CHECK(clip.at("processes").at(1).at("end") == 3000);
	CHECK(clip.at("processes").at(2).at("start") == 250.5);
	const auto silent = [](const test::Audio& out, size_t start, size_t end)
	{
		CHECK(out.samples.at(start - 1) != 0.0F);
		CHECK(std::all_of(out.samples.begin() + static_cast<std::ptrdiff_t>(start),
			out.samples.begin() + static_cast<std::ptrdiff_t>(end), [](float sample) { return sample == 0.0F; }));
		CHECK(out.samples.at(end) != 0.0F);
	};
	silent(f.played(), 3000, 4000);
	silent(f.played(), 501, 504);

	// The stretch goes, or comes after the others: they still work on the same audio.
	f.run("clip.moveProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"index", 2}});
	REQUIRE(f.played().frames() == g_frames + 1000);
	silent(f.played(), 3000, 4000);
	f.run("clip.removeProcess", {{"clip", f.clip}, {"process", f.processId(2)}});
	REQUIRE(f.played().frames() == g_frames);
	silent(f.played(), 2000, 3000);
}

TEST_CASE("a clip's definition grid follows a process that changes its length", "[integration]")
{
	const test::Audio audio = sine(96000); // 2 s: four beats at 120 BPM
	Fixture f(audio);
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}});

	// The whole clip: another tempo.
	f.add("timeStretch", {{"ratio", 50.0}});
	CHECK(f.clipJson().at("warp").at("tempo") == Catch::Approx(240.0));
	CHECK(f.clipJson().at("warp").at("beats").empty());
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.clipJson().at("warp").at("tempo") == Catch::Approx(120.0));

	// Its second beat: the beats around it are where the audio went, and the tempo goes on after them.
	f.add("resample", {{"difference", 50.0}}, {{"start", 24000}, {"end", 48000}});
	const Json warp = f.clipJson().at("warp");
	CHECK(warp.at("tempo") == Catch::Approx(120.0));
	REQUIRE(warp.at("beats").size() == 2);
	CHECK(warp.at("beats").at(0) == Json{{"beat", 1}, {"frame", 24000}});
	CHECK(warp.at("beats").at(1) == Json{{"beat", 2}, {"frame", 60000}});
}

TEST_CASE("a stretched clip is saved with its processes, and one event can get a stretched version", "[integration]")
{
	Fixture f(ramp());
	const int64_t other = f.share();
	const Json result = f.run("clip.addProcess",
		{{"event", other}, {"sharedCopies", "newVersion"}, {"type", "timeStretch"}, {"settings", {{"ratio", 150.0}}}});
	const auto version = result.at("clip").get<int64_t>();
	REQUIRE(version != f.clip);
	CHECK(f.playedBy(version).frames() == g_frames * 3 / 2);
	CHECK(f.item("audioEvents", other).at("length") == g_frames * 3 / 2);
	CHECK(f.item("audioEvents", f.event).at("length") == g_frames);
	CHECK(f.clipJson().at("processes").empty());

	const Json before = f.item("clips", version);
	const std::string file = (f.dir.path() / "stretched.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(f.item("clips", version) == before);
	f.run("clip.removeProcess", {{"clip", version}, {"all", true}});
	CHECK(f.playedBy(version).samples == ramp().samples);
	CHECK(f.item("audioEvents", other).at("length") == g_frames);
}

TEST_CASE("conforming a stretched clip keeps its stretch", "[integration]")
{
	test::Audio audio = ramp();
	audio.sampleRate = 44100;
	audio.samples.resize(8821);
	Fixture f(audio);
	f.add("timeStretch", {{"ratio", 33.0}}, {{"start", 1000}, {"end", 5000}});
	f.add("gain", {{"gain", -6.0}}, {{"start", 2320}, {"end", 6141}});
	f.run("media.conform", Json::object());
	const auto length = f.item("media", f.clipJson().at("media").get<int64_t>()).at("length").get<int64_t>();
	CHECK(f.item("audioEvents", f.event).at("length") == length);
	// The files are rounded to whole frames each: loading takes that frame of difference.
	const std::string file = (f.dir.path() / "conformed.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	f.call("project.new");
	const Json loaded = f.call("project.load", {{"path", file}});
	REQUIRE(f.clipJson().at("processes").size() == 2);
	CHECK(f.clipJson().at("processes").at(1).at("end") == 9601);
	f.run("clip.removeProcess", {{"clip", f.clip}, {"process", f.processId(0)}});
	CHECK(f.played().frames() == 9601);
	CHECK(f.item("audioEvents", f.event).at("length") == 9601);
}

TEST_CASE("stretching or shifting a few milliseconds of a clip keeps them audible", "[integration]")
{
	// #3188: the default preset made audio shorter than a hop silent.
	const std::string preset = GENERATE("quality", "efficient", "mix");
	CAPTURE(preset);
	Fixture f(sine(g_frames));
	const auto peak = [&f](size_t start, size_t frames)
	{
		const test::Audio audio = f.played();
		REQUIRE(audio.samples.size() >= start + frames);
		float most = 0.0F;
		for (size_t i = start; i < start + frames; ++i)
			most = std::max(most, std::abs(audio.samples[i]));
		return most;
	};
	f.add("timeStretch", {{"ratio", 200.0}, {"preset", preset}}, {{"start", 1000}, {"end", 1100}});
	CHECK(f.played().frames() == g_frames + 100);
	CHECK(peak(1000, 200) > 0.1F);
	f.add("pitchShift", {{"semitones", 12.0}, {"preset", preset}}, {{"start", 4000}, {"end", 4200}});
	CHECK(f.played().frames() == g_frames + 100);
	CHECK(peak(4000, 200) > 0.1F);
}

TEST_CASE("settings of the processes that change the length are checked", "[integration]")
{
	Fixture f(ramp());
	const auto refused = [&f](const std::string& type, const Json& settings)
	{ return f.fails("clip.addProcess", {{"clip", f.clip}, {"type", type}, {"settings", settings}}); };
	CHECK_THAT(refused("resample", {{"difference", -95}}), ContainsSubstring("difference must be a number"));
	CHECK_THAT(refused("timeStretch", {{"ratio", 1001}}), ContainsSubstring("ratio must be a number"));
	CHECK_THAT(refused("timeStretch", {{"preset", "best"}}), ContainsSubstring("preset must be one of"));
	CHECK_THAT(refused("resample", {{"ratio", 100}}), ContainsSubstring("resample has no setting ratio"));
}

TEST_CASE("clips stretched up to ten times survive conforming, loading and another process", "[integration]")
{
	struct Stretch
	{
		double ratio;
		int64_t start;
		int64_t end;
	};
	const auto stretch = GENERATE(Stretch{1000.0, 0, 8825}, Stretch{1000.0, 1001, 7004}, Stretch{400.0, 333, 8000},
		Stretch{200.0, 0, 8825}, Stretch{10.0, 0, 8825});
	INFO(stretch.ratio << " % from " << stretch.start << " to " << stretch.end);
	test::Audio audio = ramp();
	audio.sampleRate = 44100;
	audio.samples.resize(8825);
	Fixture f(audio);
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}});
	f.add("timeStretch", {{"ratio", stretch.ratio}, {"preset", "efficient"}},
		{{"start", stretch.start}, {"end", stretch.end}});
	const double tempo = f.clipJson().at("warp").at("tempo").get<double>();
	f.run("media.conform", Json::object());
	const std::string file = (f.dir.path() / "conformed.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	REQUIRE(f.clipJson().at("processes").size() == 1);

	// The new file can be some frames longer or shorter than the conformed one: the event ends with it.
	f.add("gain", {{"gain", -6.0}});
	const auto frames = static_cast<int64_t>(f.played().frames());
	CHECK(f.item("media", f.clipJson().at("media").get<int64_t>()).at("length") == frames);
	CHECK(f.item("audioEvents", f.event).at("offset") == 0);
	CHECK(f.item("audioEvents", f.event).at("length") == frames);
	CHECK(f.clipJson().at("warp").at("tempo") == Catch::Approx(tempo));
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.played().frames() == 9605);
	CHECK(f.item("audioEvents", f.event).at("length") == 9605);
}

TEST_CASE("a resampled section is as long as the next process expects", "[integration]")
{
	test::Audio audio = ramp();
	audio.sampleRate = 44100;
	audio.samples.resize(9005); // 70 % of it is 6303.5 frames
	Fixture f(audio);
	f.add("resample", {{"difference", -30.0}});
	const auto media = f.clipJson().at("media").get<int64_t>();
	CHECK(f.item("media", media).at("length") == static_cast<int64_t>(f.played().frames()));
	CHECK(f.item("audioEvents", f.event).at("length") == static_cast<int64_t>(f.played().frames()));
	CHECK(f.played().samples.back() > 0.3F); // no silent frame at its end
	f.add("gain", {{"gain", 0.0}});
	CHECK(f.item("audioEvents", f.event).at("length") == static_cast<int64_t>(f.played().frames()));
}

TEST_CASE("warp markers follow a section by where its audio is heard", "[integration]")
{
	Fixture f(ramp());
	const auto marker = [&f](int64_t position, int64_t target)
	{ f.call("clip.addWarpMarker", {{"clip", f.clip}, {"position", position}, {"target", target}}); };
	const auto stretched = [&f](int64_t start, int64_t end)
	{
		const Json before = f.clipJson().at("warp");
		f.add("resample", {{"difference", 100.0}}, {{"start", start}, {"end", end}});
		Json markers = f.clipJson().at("warp").at("markers");
		f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
		CHECK(f.clipJson().at("warp") == before);
		return markers;
	};
	const auto at = [](int64_t position, int64_t target) { return Json{{"position", position}, {"target", target}}; };

	SECTION("a marker at the section's start: the audio in front of it plays as before")
	{
		marker(2000, 2400);
		CHECK(stretched(2000, 4000) == Json::array({at(2000, 2400)}));
		CHECK(stretched(0, g_frames) == Json::array({at(4000, 4800)}));
	}
	SECTION("a section heard behind a marker's target doesn't move it, though its frames are before the target")
	{
		marker(2000, 4400);
		CHECK(stretched(2500, 3500) == Json::array({at(2000, 4400)}));
	}
	SECTION("a section heard in front of a marker's target moves it, though its frames are behind the target")
	{
		marker(5000, 2400); // the section's 1000 frames play for 480
		CHECK(stretched(3000, 4000) == Json::array({at(6000, 2880)}));
	}
}

TEST_CASE("a warped clip's definition grid stays on its audio when a section gets longer", "[integration]")
{
	Fixture f(sine(96000));
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}});
	// The hit at 20000 plays on the second beat.
	f.call("clip.addWarpMarker", {{"clip", f.clip}, {"position", 20000}, {"target", 24000}});
	const Json before = f.clipJson().at("warp");
	f.add("resample", {{"difference", 100.0}}, {{"start", 20000}, {"end", 40000}});
	const Json warp = f.clipJson().at("warp");
	CHECK(warp.at("markers") == Json::array({{{"position", 20000}, {"target", 24000}}}));
	CHECK(warp.at("gridStart") == 0);
	REQUIRE(!warp.at("beats").empty());
	CHECK(warp.at("beats").at(0) == Json{{"beat", 1}, {"frame", 24000}});
	// Beat 3 was heard at 72000, from frame 20000 + 48000 * 76 / 72 of the audio, which is 20000 frames later now.
	const double source = 20000.0 + (48000.0 * 76000.0 / 72000.0) + 20000.0;
	const double heard = 24000.0 + ((source - 20000.0) * 92000.0 / 96000.0);
	const Json last = warp.at("beats").back();
	const double beat = 60.0 * 48000.0 / warp.at("tempo").get<double>();
	CHECK(last.at("frame").get<double>() + ((3.0 - last.at("beat").get<double>()) * beat) ==
		Catch::Approx(heard).margin(2.0));

	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	const Json after = f.clipJson().at("warp");
	CHECK(after.at("tempo") == Catch::Approx(120.0));
	CHECK(after.at("beats").empty());
	CHECK(after.at("markers") == before.at("markers"));
}

TEST_CASE("a tempo that a process takes beyond 999 BPM comes back", "[integration]")
{
	Fixture f(sine(96000));
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}});
	f.add("resample", {{"difference", -90.0}});
	CHECK(f.clipJson().at("warp").at("tempo") == Catch::Approx(1200.0));
	const std::string file = (f.dir.path() / "fast.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(f.clipJson().at("warp").at("tempo") == Catch::Approx(1200.0));
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.clipJson().at("warp").at("tempo") == Catch::Approx(120.0));

	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 2.0}});
	f.add("resample", {{"difference", 900.0}});
	CHECK(f.clipJson().at("warp").at("tempo") == Catch::Approx(0.2));
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.clipJson().at("warp").at("tempo") == Catch::Approx(2.0));
}

TEST_CASE("a clip's processes say how long the audio is that they get and make", "[integration]")
{
	Fixture f(ramp());
	f.add("resample", {{"difference", 100.0}});
	f.add("resample", {{"difference", 50.0}}, {{"start", 1000}, {"end", 5000}});
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"bypass", true}});
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", f.processId(0)}, {"bypass", false}});
	const Json processes = f.clipJson().at("processes");
	CHECK(processes.at(0).at("inputLength") == g_frames);
	CHECK(processes.at(0).at("outputLength") == 2 * g_frames);
	CHECK(processes.at(1).at("inputLength") == 4000);
	CHECK(processes.at(1).at("outputLength") == 6000);
}

TEST_CASE("a plugin process renders its audio with its parameters and state", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	const Json result =
		f.add("plugin", {{"plugin", "builtin:gainPan"}, {"parameters", {{{"parameter", 0}, {"value", -6.0}}}}});
	CHECK(result.at("processes").at(0).at("type") == "plugin");
	const Json clip = f.clipJson();
	REQUIRE(clip.at("processes").size() == 1);
	const Json& process = clip.at("processes").at(0);
	CHECK(process.at("settings").at("plugin") == "builtin:gainPan");
	CHECK(process.at("settings").at("name") == "Gain and pan");
	CHECK(process.at("settings").at("tail") == 0.0);
	CHECK(process.at("start") == 0);
	CHECK(process.at("end") == g_frames);
	CHECK(process.at("inputLength") == g_frames);
	CHECK(process.at("outputLength") == g_frames);
	const auto minusSix = static_cast<float>(std::pow(10.0, -6.0 / 20.0));
	CHECK(near(f.played(), times(audio, minusSix), 1e-6F));

	// A state sets the plugin's values first, then the parameters on top of it.
	std::vector<uint8_t> state(2 * (sizeof(uint32_t) + sizeof(double)));
	const auto put = [&](size_t index, uint32_t id, double value)
	{
		const size_t at = index * (sizeof(uint32_t) + sizeof(double));
		std::memcpy(state.data() + at, &id, sizeof(id));
		std::memcpy(state.data() + at + sizeof(id), &value, sizeof(value));
	};
	put(0, 0, -12.0); // Gain, dB
	put(1, 1, 0.0);   // Pan
	f.run("clip.setProcess",
		{{"clip", f.clip}, {"process", process.at("id")},
			{"settings", {{"plugin", "builtin:gainPan"}, {"state", engine::toBase64(state)}}}});
	CHECK(near(f.played(), times(audio, static_cast<float>(std::pow(10.0, -12.0 / 20.0))), 1e-6F));
	f.run("clip.setProcess",
		{{"clip", f.clip}, {"process", process.at("id")},
			{"settings",
				{{"plugin", "builtin:gainPan"}, {"state", engine::toBase64(state)},
					{"parameters", {{{"parameter", 0}, {"value", 0.0}}}}}}});
	CHECK(near(f.played(), audio, 1e-6F));

	// The plugin's settings are saved and loaded with the project.
	const Json savedSettings = f.clipJson().at("processes").at(0).at("settings");
	const std::string file = (f.dir.path() / "plugin.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(f.clipJson().at("processes").at(0).at("settings") == savedSettings);
	CHECK(near(f.played(), audio, 1e-6F));

	// Removing the process brings the original audio back bit for bit.
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.played().samples == audio.samples);
}

TEST_CASE("a plugin process's tail extends the rendered clip and its events", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.add("plugin",
		{{"plugin", "builtin:delay"},
			{"parameters",
				{{{"parameter", 0}, {"value", 100.0}}, {{"parameter", 3}, {"value", 0.0}},
					{{"parameter", 4}, {"value", 100.0}}}},
			{"tail", 100.0}});
	const test::Audio out = f.played();
	const int tailFrames = 4800; // 100 ms at 48 kHz
	REQUIRE(out.frames() == g_frames + tailFrames);
	// The delay is 100 ms, wet only: silence first, then the input delayed by the delay, over the whole clip.
	for (int i = 0; i < tailFrames; i += 97)
		CHECK(std::fabs(out.samples.at(static_cast<size_t>(i))) < 1e-6F);
	for (int i = 0; i < g_frames; i += 97)
		CHECK(out.samples.at(static_cast<size_t>(tailFrames + i)) ==
			Catch::Approx(audio.samples.at(static_cast<size_t>(i))).margin(1e-5F));
	const Json process = f.clipJson().at("processes").at(0);
	CHECK(process.at("inputLength") == g_frames);
	CHECK(process.at("outputLength") == g_frames + tailFrames);
	CHECK(process.at("clipEnd") == g_frames + tailFrames);
	CHECK(f.item("audioEvents", f.event).at("length") == g_frames + tailFrames);

	// A tail starts after the event's section, mixes with the audio behind it, and leaves the audio in place.
	const test::Audio shortAudio = ramp();
	Fixture g(shortAudio);
	const int64_t other =
		g.call("audioEvent.add",
			 {{"track", g.track}, {"clip", g.clip}, {"position", 96000}, {"offset", 2000}, {"length", 1000}})
			.at("event")
			.at("id")
			.get<int64_t>();
	g.run("clip.addProcess",
		{{"event", other}, {"sharedCopies", "newVersion"}, {"type", "plugin"},
			{"settings",
				{{"plugin", "builtin:delay"},
					{"parameters",
						{{{"parameter", 0}, {"value", 10.0}}, {{"parameter", 3}, {"value", 0.0}},
							{{"parameter", 4}, {"value", 100.0}}}},
					{"tail", 50.0}}}});
	const int64_t version = g.clipOf(other);
	CHECK(g.item("clips", version).at("media") != g.original);
	const test::Audio versionAudio = g.playedBy(version);
	REQUIRE(versionAudio.frames() == g_frames); // the tail fits behind the section
	CHECK(g.item("audioEvents", other).at("length") == 1000);
	// The section is delayed by 10 ms (480 frames), wet only, without feedback.
	for (int i = 0; i < 480; i += 17)
		CHECK(std::fabs(versionAudio.samples.at(static_cast<size_t>(2000 + i))) < 1e-6F);
	for (int i = 480; i < 1000; i += 17)
		CHECK(versionAudio.samples.at(static_cast<size_t>(2000 + i)) ==
			Catch::Approx(shortAudio.samples.at(static_cast<size_t>(1520 + i))).margin(1e-5F));
	// The tail is added to the audio behind the section, which keeps its place, until the tail ends.
	for (int i = 0; i < 480; i += 17)
		CHECK(versionAudio.samples.at(static_cast<size_t>(3000 + i)) ==
			Catch::Approx(shortAudio.samples.at(static_cast<size_t>(3000 + i)) +
				shortAudio.samples.at(static_cast<size_t>(2520 + i)))
				.margin(1e-5F));
	for (int i = 480; i < 2400; i += 97)
		CHECK(versionAudio.samples.at(static_cast<size_t>(3000 + i)) ==
			Catch::Approx(shortAudio.samples.at(static_cast<size_t>(3000 + i))).margin(1e-6F));

	// A tail that goes past the clip's end grows the clip only by the frames past its end, and the event ending there.
	Fixture h(shortAudio);
	h.add("plugin", {{"plugin", "builtin:gainPan"}, {"tail", 50.0}},
		{{"start", g_frames - 2000}, {"end", g_frames - 1000}});
	const test::Audio grown = h.played();
	REQUIRE(grown.frames() == g_frames + 1400); // 2400 frames of tail, 1000 of them behind the section
	CHECK(h.item("audioEvents", h.event).at("length") == g_frames + 1400);
	CHECK(grown.samples.at(g_frames - 1000) == Catch::Approx(shortAudio.samples.at(g_frames - 1000)).margin(1e-6F));
	CHECK(grown.samples.at(g_frames - 1) == Catch::Approx(shortAudio.samples.at(g_frames - 1)).margin(1e-6F));
}

TEST_CASE("a plugin tail past the clip's end keeps the warp and grid in front of it", "[integration]")
{
	const test::Audio audio = sine(192000); // 4 s: eight beats at 120 BPM
	Fixture f(audio);
	const auto frames = static_cast<int64_t>(audio.frames());
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}, {"gridStart", 24000}});
	f.call("clip.addWarpMarker", {{"clip", f.clip}, {"position", 96000}, {"target", 100800}});
	f.call("clip.adjustGrid", {{"clip", f.clip}, {"mode", "beat"}, {"beat", 1}, {"frame", 48600}});
	const Json warpBefore = f.clipJson().at("warp");
	REQUIRE(!warpBefore.at("markers").empty());
	REQUIRE(!warpBefore.at("beats").empty());

	f.add("plugin", {{"plugin", "builtin:gainPan"}, {"tail", 2000.0}});
	const int64_t tail = 96000; // 2 s at 48 kHz
	const Json warp = f.clipJson().at("warp");
	CHECK(warp.at("tempo") == Catch::Approx(120.0));
	CHECK(warp.at("gridStart") == 24000);
	CHECK(warp.at("beats") == warpBefore.at("beats"));
	CHECK(warp.at("markers").at(0) == warpBefore.at("markers").at(0));
	CHECK(warp.at("markers").at(1) == Json{{"position", frames}, {"target", frames}});
	const test::Audio out = f.played();
	REQUIRE(out.frames() == static_cast<size_t>(frames + tail));
	for (int64_t i = 0; i < frames; i += 211)
		CHECK(out.samples.at(static_cast<size_t>(i)) ==
			Catch::Approx(audio.samples.at(static_cast<size_t>(i))).margin(1e-6F));
	CHECK(f.item("audioEvents", f.event).at("length") == frames + tail);

	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.clipJson().at("warp") == warpBefore);
}

TEST_CASE("a plugin tail after a time stretch keeps the warp and grid in front of it", "[integration]")
{
	const test::Audio audio = sine(528000); // 11 s at 48 kHz
	Fixture f(audio);
	f.add("timeStretch", {{"ratio", 95.0}});
	const auto stretched = static_cast<int64_t>(f.played().frames());
	REQUIRE(stretched == 501600);
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}, {"gridStart", 4800}});
	f.call("clip.addWarpMarker", {{"clip", f.clip}, {"position", 48000}, {"target", 50400}});
	const Json warpBefore = f.clipJson().at("warp");

	f.add("plugin", {{"plugin", "builtin:gainPan"}, {"tail", 2000.0}});
	const int64_t tail = 96000; // 2 s at 48 kHz
	const Json warp = f.clipJson().at("warp");
	CHECK(warp.at("tempo") == Catch::Approx(120.0));
	CHECK(warp.at("gridStart") == 4800);
	CHECK(warp.at("beats") == warpBefore.at("beats"));
	CHECK(warp.at("markers").at(0) == Json{{"position", 48000}, {"target", 50400}});
	CHECK(warp.at("markers").at(1) == Json{{"position", stretched}, {"target", stretched}});
	CHECK(f.item("audioEvents", f.event).at("length") == stretched + tail);
}

TEST_CASE("Insert Silence on a beat keeps the grid in front of it", "[integration]")
{
	const test::Audio audio = sine(192000); // 4 s: eight beats at 120 BPM
	Fixture f(audio);
	const auto frames = static_cast<int64_t>(audio.frames());
	f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}});
	const Json warpBefore = f.clipJson().at("warp");

	f.run(
		"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 48000}, {"end", 96000}});
	const int64_t silence = f.processId(0);
	const int64_t insertedLength = frames + 48000;
	REQUIRE(f.played().frames() == static_cast<size_t>(insertedLength));
	CHECK(f.clipJson().at("warp") == warpBefore);

	f.run("clip.setProcess", {{"clip", f.clip}, {"process", silence}, {"bypass", true}});
	CHECK(f.clipJson().at("warp") == warpBefore);
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", silence}, {"bypass", false}});
	const Json insertedWarp = f.clipJson().at("warp");
	CHECK(insertedWarp.at("tempo") == Catch::Approx(120.0));
	CHECK(insertedWarp.at("gridStart") == 0);
	CHECK(insertedWarp.at("beats") == Json::array({{{"beat", 1}, {"frame", 24000}}, {{"beat", 2}, {"frame", 96000}}}));
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", silence}, {"bypass", true}});
	checkSameWarp(f.clipJson().at("warp"), frames, warpBefore, frames);
	CHECK(f.clipJson().at("warp") == warpBefore);
}

TEST_CASE("bypassing and moving Insert Silence keeps the tempo and timing outside it", "[integration]")
{
	const test::Audio audio = sine(96000); // 2 s
	Fixture f(audio);
	const auto frames = static_cast<int64_t>(audio.frames());
	f.call("project.save", {{"path", (f.dir.path() / "song.dawproject").u8string()}});
	f.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}});
	f.call("clip.addWarpMarker", {{"clip", f.clip}, {"position", 20000}, {"target", 24000}});
	const Json warpBefore = f.clipJson().at("warp");

	f.run(
		"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 30000}, {"end", 30150}});
	const int64_t silence = f.processId(0);
	const int64_t insertedLength = frames + 150;
	REQUIRE(f.played().frames() == static_cast<size_t>(insertedLength));
	const Json insertedWarp = f.clipJson().at("warp");
	CHECK(insertedWarp.at("tempo") == Catch::Approx(120.0));
	CHECK(insertedWarp.at("gridStart") == 0);

	f.run("clip.setProcess", {{"clip", f.clip}, {"process", silence}, {"bypass", true}});
	{
		const Json warp = f.clipJson().at("warp");
		CHECK(warp.at("tempo") == Catch::Approx(120.0));
		CHECK(warp.at("gridStart") == 0);
		const auto before = warpPointsOf(warpBefore, frames);
		const auto bypassed = warpPointsOf(warp, frames);
		for (const double frame : {1000.0, 20000.0, 50000.0, 90000.0})
			CHECK(std::abs(engine::dsp::warpTarget(bypassed, frame) - engine::dsp::warpTarget(before, frame)) <= 1.0);
	}
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", silence}, {"bypass", false}});
	checkSameWarp(f.clipJson().at("warp"), insertedLength, insertedWarp, insertedLength);

	f.run(
		"sampleEditor.process", {{"event", f.event}, {"operation", "insertSilence"}, {"start", 60000}, {"end", 60100}});
	const Json beforeMove = f.clipJson().at("warp");
	const int64_t movedLength = frames + 250;
	f.run("clip.moveProcess", {{"clip", f.clip}, {"process", silence}, {"index", 1}});
	checkSameWarp(f.clipJson().at("warp"), movedLength, beforeMove, movedLength);
}

TEST_CASE("a process whose plug-in isn't installed can be bypassed, and another process added", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	const std::string file = (f.dir.path() / "unknown.dawproject").u8string();
	f.call("project.save", {{"path", file}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& clips = extension.at("project").at("clips");
	Json* edited = nullptr;
	for (Json& clip : clips)
		if (clip.at("id") == f.clip)
			edited = &clip;
	REQUIRE(edited != nullptr);
	(*edited)["sourceMedia"] = f.original;
	(*edited)["processes"] = Json::array({{{"id", 0}, {"type", "plugin"},
		{"settings",
			{{"plugin", "missing:plugin"}, {"name", "Missing"}, {"state", ""}, {"parameters", Json::array()},
				{"tail", 0.0}}}}});
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);

	f.call("project.new");
	const Json loaded = f.call("project.load", {{"path", file}});
	CHECK(loaded.at("warnings").empty());
	REQUIRE(f.clipJson().at("processes").size() == 1);
	const int64_t id = f.processId(0);
	CHECK_THAT(
		f.fails("clip.setProcess", {{"clip", f.clip}, {"process", id}, {"settings", {{"plugin", "missing:plugin"}}}}),
		ContainsSubstring("isn't installed"));
	f.run("clip.setProcess", {{"clip", f.clip}, {"process", id}, {"bypass", true}});
	CHECK(f.clipJson().at("processes").at(0).at("bypass") == true);
	CHECK(f.played().samples == audio.samples);
	f.add("gain", {{"gain", -6.0}});
	CHECK(f.clipJson().at("processes").size() == 2);
	CHECK(near(f.played(), times(audio, static_cast<float>(std::pow(10.0, -6.0 / 20.0)))));
}

TEST_CASE("a plugin process compensates its latency", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.add("plugin", {{"plugin", "builtin:limiter"}});
	// The limiter adds 1 ms of latency; with it compensated the ramp lines up from the first frame.
	CHECK(near(f.played(), audio, 1e-6F));
}

TEST_CASE("a process on an event takes the event's section, and extend widens it", "[integration]")
{
	const test::Audio audio = ramp();
	const auto addOther = [](Fixture& f, int64_t offset, int64_t length)
	{
		return f
			.call("audioEvent.add",
				{{"track", f.track}, {"clip", f.clip}, {"position", 96000}, {"offset", offset}, {"length", length}})
			.at("event")
			.at("id")
			.get<int64_t>();
	};
	const auto checkProcess = [](const Json& process, int64_t start, int64_t end)
	{
		CHECK(process.at("start") == start);
		CHECK(process.at("end") == end);
		CHECK(process.at("clipStart") == start);
		CHECK(process.at("clipEnd") == end);
		CHECK(process.at("inputLength") == end - start);
		CHECK(process.at("outputLength") == end - start);
	};
	const auto factor = static_cast<float>(std::pow(10.0, -6.0 / 20.0));

	SECTION("by default only the event's section is processed")
	{
		Fixture f(audio);
		const int64_t other = addOther(f, 2000, 1000);
		const Json result = f.run("clip.addProcess",
			{{"event", other}, {"sharedCopies", "newVersion"}, {"type", "gain"}, {"settings", {{"gain", -6.0}}}});
		const int64_t version = result.at("clip").get<int64_t>();
		checkProcess(result.at("processes").at(0), 2000, 3000);
		const test::Audio out = f.playedBy(version);
		CHECK(out.samples.at(1999) == audio.samples.at(1999));
		CHECK(out.samples.at(2000) == Catch::Approx(audio.samples.at(2000) * factor).margin(1e-6F));
		CHECK(out.samples.at(2999) == Catch::Approx(audio.samples.at(2999) * factor).margin(1e-6F));
		CHECK(out.samples.at(3000) == audio.samples.at(3000));
	}
	SECTION("extend widens the section on both sides, within the clip")
	{
		Fixture f(audio);
		const int64_t other = addOther(f, 2000, 1000);
		const Json result = f.run("clip.addProcess",
			{{"event", other}, {"sharedCopies", "newVersion"}, {"type", "gain"}, {"settings", {{"gain", -6.0}}},
				{"extend", 25.0}});
		const int64_t version = result.at("clip").get<int64_t>();
		checkProcess(result.at("processes").at(0), 800, 4200); // 25 ms = 1200 frames
		const test::Audio out = f.playedBy(version);
		CHECK(out.samples.at(799) == audio.samples.at(799));
		CHECK(out.samples.at(800) == Catch::Approx(audio.samples.at(800) * factor).margin(1e-6F));
		CHECK(out.samples.at(4199) == Catch::Approx(audio.samples.at(4199) * factor).margin(1e-6F));
		CHECK(out.samples.at(4200) == audio.samples.at(4200));
		// The event itself stays where it was.
		CHECK(f.item("audioEvents", other).at("offset") == 2000);
		CHECK(f.item("audioEvents", other).at("length") == 1000);
	}
	SECTION("extend stops at the clip's borders")
	{
		Fixture f(audio);
		const int64_t other = addOther(f, 100, 500);
		const Json result = f.run("clip.addProcess",
			{{"event", other}, {"sharedCopies", "newVersion"}, {"type", "gain"}, {"settings", {{"gain", -6.0}}},
				{"extend", 100.0}}); // 4800 frames
		checkProcess(result.at("processes").at(0), 0, 5400);
	}
}

TEST_CASE("plugin process settings and extend are checked", "[integration]")
{
	Fixture f(ramp());
	const auto add = [&](const Json& settings, const Json& more = Json::object())
	{
		Json parameters = {{"clip", f.clip}, {"type", "plugin"}, {"settings", settings}};
		parameters.update(more);
		return f.fails("clip.addProcess", parameters);
	};
	CHECK_THAT(add(Json::object()), ContainsSubstring("plugin"));
	CHECK_THAT(add({{"plugin", "missing:plugin"}}), ContainsSubstring("isn't installed"));
	CHECK_THAT(add({{"plugin", "builtin:testSynth"}}), ContainsSubstring("instrument"));
	CHECK_THAT(add({{"plugin", 5}}), ContainsSubstring("plugin"));
	CHECK_THAT(add({{"plugin", "builtin:gainPan"}, {"state", "not base64!"}}), ContainsSubstring("base64"));
	CHECK_THAT(add({{"plugin", "builtin:gainPan"}, {"tail", -1.0}}), ContainsSubstring("tail"));
	CHECK_THAT(add({{"plugin", "builtin:gainPan"}, {"tail", 700000.0}}), ContainsSubstring("tail"));
	CHECK_THAT(add({{"plugin", "builtin:gainPan"}, {"parameters", Json::object()}}), ContainsSubstring("parameters"));
	CHECK_THAT(add({{"plugin", "builtin:gainPan"}, {"parameters", {{{"parameter", 0}, {"value", "loud"}}}}}),
		ContainsSubstring("value"));
	CHECK_THAT(add({{"plugin", "builtin:gainPan"}, {"unknown", 1}}), ContainsSubstring("has no setting unknown"));
	// Tail is only a setting of a plugin process.
	CHECK_THAT(f.fails("clip.addProcess", {{"clip", f.clip}, {"type", "gain"}, {"settings", {{"tail", 100.0}}}}),
		ContainsSubstring("tail"));

	const Json byEvent = {{"event", f.event}, {"type", "gain"}};
	CHECK_THAT(
		f.fails("clip.addProcess", {{"clip", f.clip}, {"type", "gain"}, {"extend", 10.0}}), ContainsSubstring("event"));
	Json both = byEvent;
	both["extend"] = 10.0;
	both["start"] = 100;
	CHECK_THAT(f.fails("clip.addProcess", both), ContainsSubstring("start"));
	Json tailToo = byEvent;
	tailToo["type"] = "plugin";
	tailToo["settings"] = {{"plugin", "builtin:gainPan"}, {"tail", 50.0}};
	tailToo["extend"] = 10.0;
	tailToo["sharedCopies"] = "newVersion";
	CHECK_THAT(f.fails("clip.addProcess", tailToo), ContainsSubstring("tail"));
	CHECK(f.clipJson().at("processes").empty());
}

TEST_CASE("offline processing favorites are saved globally on banks, renamed and removed", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	const Json gain = {{"type", "gain"}, {"settings", {{"gain", -6.0}}}, {"sampleRate", 48000.0}};
	const Json reverse = {{"type", "reverse"}, {"settings", Json::object()}};
	const Json saved = f.call("clip.saveFavorite", {{"name", "Quiet"}, {"bank", 2}, {"processes", {gain}}});
	CHECK(saved.at("favorite").at("id") == 1);
	CHECK(saved.at("favorite").at("bank") == 2);
	const Json batch = f.call("clip.saveFavorite", {{"name", "Batch"}, {"bank", 0}, {"processes", {gain, reverse}}});
	CHECK(batch.at("favorite").at("id") == 2);
	Json listed = f.call("clip.favorites");
	REQUIRE(listed.at("favorites").size() == 2);
	CHECK(listed.at("favorites").at(0).at("name") == "Quiet");
	CHECK(listed.at("favorites").at(0).at("processes").at(0).at("settings").at("gain") == -6.0);
	CHECK(listed.at("favorites").at(1).at("processes").size() == 2);
	CHECK(f.call("settings.get", {{"key", "editing.offlineProcessingFavorites"}}).at("value").size() == 2);

	const Json renamed = f.call("clip.renameFavorite", {{"id", 1}, {"name", "Soft"}});
	CHECK(renamed.at("favorite").at("name") == "Soft");
	f.call("clip.removeFavorite", {{"id", 2}});
	listed = f.call("clip.favorites");
	REQUIRE(listed.at("favorites").size() == 1);
	CHECK(listed.at("favorites").at(0).at("name") == "Soft");
	CHECK_THAT(f.fails("clip.removeFavorite", {{"id", 2}}), ContainsSubstring("no favorite"));
	CHECK_THAT(f.fails("clip.renameFavorite", {{"id", 1}, {"name", ""}}), ContainsSubstring("name"));
	CHECK_THAT(
		f.fails("clip.saveFavorite", {{"name", "X"}, {"bank", 4}, {"processes", {gain}}}), ContainsSubstring("bank"));
	CHECK_THAT(
		f.fails("clip.saveFavorite", {{"name", "X"}, {"processes", Json::array()}}), ContainsSubstring("process"));
	CHECK_THAT(f.fails("clip.saveFavorite",
				   {{"name", "X"}, {"processes", {{{"type", "nope"}, {"settings", Json::object()}}}}}),
		ContainsSubstring("unknown offline process"));
	// The sample editor's edits can't be kept as favorites: their settings name this project's media files.
	for (const char* edit : {"cut", "delete", "insertSilence", "paste", "draw"})
	{
		CAPTURE(edit);
		CHECK_THAT(f.fails("clip.saveFavorite",
					   {{"name", "Edit"}, {"processes", {{{"type", edit}, {"settings", Json::object()}}}}}),
			ContainsSubstring(edit));
	}

	// A plug-in process stays in a favorite even when it isn't installed on this computer.
	const Json plugin = {{"type", "plugin"}, {"settings", {{"plugin", "missing:effect"}, {"name", "Missing"}}}};
	const Json withPlugin = f.call("clip.saveFavorite", {{"name", "Plug"}, {"processes", {plugin}}});
	CHECK(withPlugin.at("favorite").at("processes").at(0).at("type") == "plugin");

	// Up to 36 favorites.
	for (int i = 3; i <= 36; ++i)
		f.call("clip.saveFavorite", {{"name", "Favorite " + std::to_string(i)}, {"processes", {reverse}}});
	CHECK_THAT(f.fails("clip.saveFavorite", {{"name", "Too many"}, {"processes", {reverse}}}),
		ContainsSubstring("36 favorites"));
	CHECK(f.call("clip.favorites").at("favorites").size() == 36);
}

TEST_CASE("offline process curve presets are the user's, kept in the settings folder", "[integration]")
{
	const test::TempDir dir;
	const Json fade = {{"name", "Soft"}, {"type", "fade"},
		{"settings",
			{{"shape", "sCurve"}, {"points", {{{"position", 0.5}, {"gain", 0.25}}}}, {"interpolation", "linear"}}}};
	const Json envelope = {{"name", "Soft"}, {"type", "envelope"},
		{"settings",
			{{"points",
				 {{{"position", 0.25}, {"volume", -6.0}, {"curve", 0.0}},
					 {{"position", 0.75}, {"volume", -144.0}, {"curve", 0.0}}}},
				{"interpolation", "dampedSpline"}}}};
	const Json changed = {{"name", "Soft"}, {"type", "envelope"},
		{"settings",
			{{"points", {{{"position", 0.5}, {"volume", -12.0}, {"curve", 0.5}}}}, {"interpolation", "linear"}}}};
	{
		gnubase::engine::Engine engine(gnubase::audio::makeBackends(), dir.path());
		gnubase::engine::Client client{engine};
		const auto call = [&client](const std::string& command, const Json& parameters = Json::object())
		{ return client.call(command, parameters); };
		const auto reject = [&client](const std::string& command, const Json& parameters) -> std::string
		{
			const gnubase::engine::Result result = client.call(command, parameters);
			REQUIRE(!result.ok());
			return result.error;
		};
		CHECK(call("clip.processPresets").value.at("presets").empty());
		const gnubase::engine::Result saved = call("clip.saveProcessPreset", fade);
		INFO(saved.error);
		REQUIRE(saved.ok());
		CHECK(saved.value.at("preset") ==
			Json{{"name", "Soft"}, {"factory", false}, {"type", "fade"}, {"settings", fade.at("settings")}});
		const gnubase::engine::Result savedEnvelope = call("clip.saveProcessPreset", envelope);
		INFO(savedEnvelope.error);
		REQUIRE(savedEnvelope.ok());
		// A fade and an envelope of the same name stay apart, in the order they were saved.
		CHECK(savedEnvelope.value.at("preset") ==
			Json{{"name", "Soft"}, {"factory", false}, {"type", "envelope"}, {"settings", envelope.at("settings")}});
		CHECK(call("clip.processPresets").value.at("presets") ==
			Json::array({saved.value.at("preset"), savedEnvelope.value.at("preset")}));
		// Saving an envelope of that name replaces only the envelope.
		REQUIRE(call("clip.saveProcessPreset", changed).ok());
		CHECK(call("clip.processPresets").value.at("presets") ==
			Json::array({saved.value.at("preset"),
				{{"name", "Soft"}, {"factory", false}, {"type", "envelope"}, {"settings", changed.at("settings")}}}));
		// Removing the envelope leaves the fade.
		CHECK(call("clip.removeProcessPreset", {{"name", "Soft"}, {"type", "envelope"}}).ok());
		CHECK(call("clip.processPresets").value.at("presets") == Json::array({saved.value.at("preset")}));
		CHECK_THAT(reject("clip.removeProcessPreset", {{"name", "Soft"}, {"type", "envelope"}}),
			ContainsSubstring("no offline process preset"));
		CHECK_THAT(reject("clip.removeProcessPreset", {{"name", "Soft"}}), ContainsSubstring("type"));
		CHECK(call(
			"clip.saveProcessPreset", {{"name", "Dip"}, {"type", "envelope"}, {"settings", envelope.at("settings")}})
				.ok());
		CHECK_THAT(reject("clip.saveProcessPreset", {{"name", ""}, {"type", "fade"}, {"settings", Json::object()}}),
			ContainsSubstring("name"));
		CHECK_THAT(reject("clip.saveProcessPreset", {{"name", "X"}, {"type", "gain"}, {"settings", Json::object()}}),
			ContainsSubstring("type"));
		CHECK_THAT(reject("clip.saveProcessPreset",
					   {{"name", "X"}, {"type", "envelope"},
						   {"settings", {{"points", {{{"position", 2.0}, {"volume", 0.0}}}}}}}),
			ContainsSubstring("position"));
	}
	// They come back when Kuhbeat starts again.
	gnubase::engine::Engine engine(gnubase::audio::makeBackends(), dir.path());
	gnubase::engine::Client client{engine};
	const gnubase::engine::Result listed = client.call("clip.processPresets");
	REQUIRE(listed.ok());
	CHECK(listed.value.at("presets") ==
		Json::array({Json{{"name", "Soft"}, {"factory", false}, {"type", "fade"}, {"settings", fade.at("settings")}},
			{{"name", "Dip"}, {"factory", false}, {"type", "envelope"}, {"settings", envelope.at("settings")}}}));
}

TEST_CASE("On Processing Shared Clips is an editing preference with three choices", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	CHECK(f.call("settings.get", {{"key", "editing.onProcessingSharedClips"}}).at("value") == "openOptionsDialog");
	bool preference = false;
	const Json list = f.call("settings.list");
	for (const Json& entry : list.at("settings"))
		if (entry.value("key", std::string()) == "editing.onProcessingSharedClips")
			preference = entry.value("preference", false);
	CHECK(preference);
	f.call("settings.set", {{"key", "editing.onProcessingSharedClips"}, {"value", "createNewVersion"}});
	CHECK(f.call("settings.get", {{"key", "editing.onProcessingSharedClips"}}).at("value") == "createNewVersion");
	f.call("settings.set", {{"key", "editing.onProcessingSharedClips"}, {"value", "processExistingClip"}});
	CHECK(f.call("settings.get", {{"key", "editing.onProcessingSharedClips"}}).at("value") == "processExistingClip");
	f.fails("settings.set", {{"key", "editing.onProcessingSharedClips"}, {"value", "ask"}});
}

#ifndef GNUBASE_NO_TEST_PLUGINS
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

TEST_CASE("a plugin in a host process processes audio offline", "[integration]")
{
	const test::Audio audio = ramp();
	Fixture f(audio);
	f.engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	plugin::Descriptor descriptor;
	descriptor.id = "test:gain";
	descriptor.format = "test";
	descriptor.name = "Gain";
	descriptor.features = {"audio-effect"};
	f.engine.pluginManager().noteLoaded({"test:gain", "", "GNUbase"}, descriptor);
	const Json result = f.add("plugin",
		{{"plugin", "test:gain"}, {"name", "Test gain"}, {"parameters", {{{"parameter", 1}, {"value", -6.0}}}},
			{"tail", 10.0}});
	CHECK(result.at("processes").at(0).at("settings").at("name") == "Test gain");
	const test::Audio out = f.played();
	REQUIRE(out.frames() == g_frames + 480);
	const test::Audio gained = times(audio, static_cast<float>(std::pow(10.0, -6.0 / 20.0)));
	for (int i = 0; i < g_frames; i += 97)
		CHECK(out.samples.at(static_cast<size_t>(i)) ==
			Catch::Approx(gained.samples.at(static_cast<size_t>(i))).margin(1e-5F));
	for (int i = g_frames; i < g_frames + 480; i += 17)
		CHECK(std::fabs(out.samples.at(static_cast<size_t>(i))) < 1e-5F);
	f.run("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	CHECK(f.played().samples == audio.samples);
}
#endif
