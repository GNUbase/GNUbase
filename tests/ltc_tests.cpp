// SPDX-License-Identifier: GPL-3.0-or-later
// Following linear timecode (#197, docs/features/sync.md): LTC that the tests make as audio, read by LtcReader,
// followed by SyncFollower and coming in at an audio input of the dummy device.
#include "engine/audio/ltcreader.h"
#include "engine/audio/syncinput.h"
#include "engine/engine.h"
#include "engine/time/timecode.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	// The 80 bits of a frame of LTC (SMPTE 12M): binary coded decimals between the user bits, which are set here where
	// the frame number is odd, and the sync word.
	std::array<bool, 80> ltcBits(const time::Timecode& timecode, bool drop)
	{
		std::array<bool, 80> bits{};
		const auto put = [&bits](size_t from, size_t count, int value)
		{
			for (size_t i = 0; i < count; ++i)
				bits.at(from + i) = ((value >> i) & 1) != 0;
		};
		put(0, 4, timecode.frames % 10);
		put(8, 2, timecode.frames / 10);
		put(10, 1, drop ? 1 : 0);
		put(16, 4, timecode.seconds % 10);
		put(24, 3, timecode.seconds / 10);
		put(32, 4, timecode.minutes % 10);
		put(40, 3, timecode.minutes / 10);
		put(48, 4, timecode.hours % 10);
		put(56, 2, timecode.hours / 10);
		if (timecode.frames % 2 != 0)
			for (size_t user = 4; user < 64; user += 8)
				put(user, 4, 0xF);
		put(64, 16, 0xBFFC);
		return bits;
	}

	// count frames of LTC from the frame number first on, in biphase mark code: the level changes where each bit
	// starts, and in the middle of a 1. speed is the tape's.
	std::vector<float> ltc(int64_t first, int count, time::FrameRate rate, double sampleRate, double speed = 1.0)
	{
		const double bitLength = sampleRate / (time::realRate(rate) * speed * 80.0);
		std::vector<float> samples;
		bool high = false;
		double at = 0.0;
		const auto fill = [&](double until)
		{
			while (static_cast<double>(samples.size()) < until)
				samples.push_back(high ? 0.5F : -0.5F);
		};
		for (int frame = 0; frame < count; ++frame)
			for (const bool bit : ltcBits(time::fromFrameNumber(first + frame, rate), rate.dropFrame))
			{
				high = !high;
				if (bit)
				{
					fill(at + (bitLength / 2.0));
					high = !high;
				}
				at += bitLength;
				fill(at);
			}
		high = !high; // the transition that ends the last bit
		samples.push_back(high ? 0.5F : -0.5F);
		return samples;
	}

	struct Read
	{
		time::Timecode timecode;
		int code = -1;
		int64_t end = 0; // the sample the frame ended at
	};

	std::vector<Read> read(const std::vector<float>& samples, double sampleRate)
	{
		LtcReader reader;
		std::vector<Read> frames;
		for (size_t i = 0; i < samples.size(); ++i)
			if (reader.push(samples[i], sampleRate))
				frames.push_back({reader.timecode(), reader.code(), static_cast<int64_t>(i) - reader.age()});
		return frames;
	}

	// White noise from -0.5 to 0.5, the same in every run (a linear congruential generator).
	struct Noise
	{
		uint32_t state = 1;

		float next()
		{
			state = (state * 1664525U) + 1013904223U;
			return static_cast<float>((static_cast<double>(state) / 4294967296.0) - 0.5);
		}
	};

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}
}

TEST_CASE("LTC is read at every frame rate, with the sample each frame ends at", "[unit]")
{
	const auto [rate, code] =
		GENERATE(std::pair{time::g_fps24PullDown, 0}, std::pair{time::g_fps24, 0}, std::pair{time::g_fps25, 1},
			std::pair{time::g_fps30PullDownDrop, 2}, std::pair{time::g_fps30PullDown, 3}, std::pair{time::g_fps30, 3});
	const double sampleRate = GENERATE(44100.0, 48000.0, 96000.0, 192000.0);
	CAPTURE(time::frameRateName(rate), sampleRate);
	// Over a minute's and an hour's end, where drop-frame timecode leaves numbers out.
	const int64_t first = time::toFrameNumber({false, 9, 59, 59, 10}, rate);
	const std::vector<Read> frames = read(ltc(first, 40, rate, sampleRate), sampleRate);
	// The first frame only finds where the second one starts.
	REQUIRE(frames.size() == 39);
	const double length = sampleRate / time::realRate(rate);
	for (size_t i = 0; i < frames.size(); ++i)
	{
		CHECK(time::toFrameNumber(frames[i].timecode, rate) == first + 1 + static_cast<int64_t>(i));
		CHECK(frames[i].code == code);
		CHECK(std::abs(static_cast<double>(frames[i].end) - (static_cast<double>(i + 2) * length)) < 1.001);
	}
}

TEST_CASE("LTC is read from a tape: noisy, rounded, quiet, upside down and off speed", "[unit]")
{
	const double speed = GENERATE(0.985, 1.0, 1.015);
	const float gain = GENERATE(1.8F, -0.02F);
	CAPTURE(speed, gain);
	std::vector<float> samples = ltc(1000, 50, time::g_fps25, 48000.0, speed);
	Noise noise;
	float last = 0.0F;
	for (float& sample : samples)
	{
		last += (sample - last) * 0.4F;
		sample = (last + (0.1F * noise.next())) * gain;
	}
	const std::vector<Read> frames = read(samples, 48000.0);
	REQUIRE(frames.size() >= 48);
	for (const Read& frame : frames)
		CHECK(frame.code == 1);
	CHECK(time::toFrameNumber(frames.back().timecode, time::g_fps25) -
			time::toFrameNumber(frames.front().timecode, time::g_fps25) ==
		static_cast<int64_t>(frames.size()) - 1);
}

TEST_CASE("what isn't LTC is no timecode, and LTC is read again after a gap", "[unit]")
{
	Noise noise;
	std::vector<float> samples(48000);
	for (float& sample : samples)
		sample = noise.next();
	CHECK(read(samples, 48000.0).empty());
	samples.assign(48000, 0.0F);
	CHECK(read(samples, 48000.0).empty());

	// Ten frames, one of them cut in the middle, and ten more: the frames around the cut are lost, none is wrong.
	samples = ltc(100, 10, time::g_fps25, 48000.0);
	samples.resize(samples.size() - 1000);
	const std::vector<float> more = ltc(500, 10, time::g_fps25, 48000.0);
	samples.insert(samples.end(), more.begin(), more.end());
	std::vector<int64_t> numbers;
	for (const Read& frame : read(samples, 48000.0))
		numbers.push_back(time::toFrameNumber(frame.timecode, time::g_fps25));
	CHECK(numbers ==
		std::vector<int64_t>{101, 102, 103, 104, 105, 106, 107, 108, 501, 502, 503, 504, 505, 506, 507, 508, 509});
}

TEST_CASE("the follower locks to LTC where the tape is heard, and stops when it ends", "[unit]")
{
	// The tape starts at 01:00:10:00, the project at 01:00:00:00, and the device takes 300 frames in and 500 out.
	const uint32_t block = GENERATE(512U, 2048U);
	constexpr uint32_t in = 300;
	constexpr uint32_t out = 500;
	// At 29.97 fps a frame is 1601.6 samples long, and a slow tape falls behind the audio clock: both are off the
	// blocks that the start waits for its cue in.
	const auto [rate, speed] =
		GENERATE(std::pair{time::g_fps25, 1.0}, std::pair{time::g_fps30PullDown, 1.0}, std::pair{time::g_fps25, 0.999});
	const int start = GENERATE(range(0, 20)); // where its frames end in the blocks
	const int64_t first = time::toFrameNumber({false, 1, 0, 10, 0}, rate) + start;
	const int64_t lead = int64_t{97} * start;
	CAPTURE(block, time::frameRateName(rate), speed, first);
	std::vector<float> tape = ltc(first, 100, rate, 48000.0, speed);
	tape.insert(tape.begin(), static_cast<size_t>(lead), 0.0F);
	const double frame = 48000.0 / time::realRate(rate);
	SyncFollower follower;
	FollowOptions options;
	options.dropOutFrames = 5;
	bool playing = false;
	int64_t position = 0;
	int64_t lockedAt = -1;
	int64_t stoppedAt = -1;
	for (int64_t at = 0; at < static_cast<int64_t>(tape.size()) + 48000; at += block)
	{
		std::vector<float> samples(block, 0.0F);
		for (size_t i = 0; i < block && static_cast<size_t>(at) + i < tape.size(); ++i)
			samples[i] = tape[static_cast<size_t>(at) + i];
		const int64_t to = follower.followLtc(
			samples.data(), 48000.0, at, block, in, out, playing, position, 48000.0, rate, 3600.0, options);
		if (to >= 0)
		{
			CHECK(lockedAt == -1); // it runs with the tape from then on, without another move
			lockedAt = at;
			playing = true;
			position = to;
			// A slow tape drifts on over the half second that the cue takes.
			const double heard = ((static_cast<double>(first) * frame) - (3600.0 * 48000.0)) +
				(static_cast<double>(at + in + out - lead) * speed);
			CHECK(std::abs(static_cast<double>(position) - heard) <= 2.0 + ((1.0 - speed) * (24000 + (2 * block))));
			CHECK(follower.lockedCode() == (rate == time::g_fps25 ? 1 : 3));
		}
		else if (to == SyncFollower::g_stop)
		{
			CHECK(stoppedAt == -1);
			stoppedAt = at;
			playing = false;
		}
		if (playing)
			position += block;
		if (const auto [target, sequence] = follower.chase().target(); sequence != 0)
			follower.chase().acknowledge(sequence, target);
	}
	REQUIRE(lockedAt >= 0);
	CHECK(lockedAt < 48000);
	REQUIRE(stoppedAt >= 0);
	const auto silence = static_cast<double>(stoppedAt - static_cast<int64_t>(tape.size()));
	CHECK(silence > 4.0 * frame);
	CHECK(silence <= (5.0 * frame) + (2.0 * block));
	CHECK(!follower.locked());
}

TEST_CASE("a tape that ended before playback started doesn't start it", "[unit]")
{
	// It ends a second before the project starts, or while the start in the project waits for its cue.
	const auto [first, count] = GENERATE(std::pair{int64_t{3598} * 25, 25}, std::pair{int64_t{3610} * 25, 8});
	CAPTURE(first, count);
	constexpr uint32_t block = 512;
	const std::vector<float> tape = ltc(first, count, time::g_fps25, 48000.0);
	SyncFollower follower;
	FollowOptions options;
	options.dropOutFrames = 5;
	bool published = false;
	for (int64_t at = 0; at < int64_t{4} * 48000; at += block)
	{
		std::vector<float> samples(block, 0.0F);
		for (size_t i = 0; i < block && static_cast<size_t>(at) + i < tape.size(); ++i)
			samples[i] = tape[static_cast<size_t>(at) + i];
		REQUIRE(follower.followLtc(samples.data(), 48000.0, at, block, 0, 0, false, 0, 48000.0, time::g_fps25, 3600.0,
					options) == SyncFollower::g_keep);
		if (const auto [target, sequence] = follower.chase().target(); sequence != 0)
		{
			published = true;
			follower.chase().acknowledge(sequence, target);
		}
	}
	CHECK(published == (count == 8));
	CHECK(follower.chase().target().second == 0); // nothing waits any more
}

TEST_CASE("external sync follows LTC that comes in at an audio input", "[integration]")
{
	const gnubase::test::TempDir dir;
	gnubase::test::Audio tape;
	tape.channels = 2;
	tape.sampleRate = 48000;
	for (const float sample : ltc(int64_t{10} * 25, 100, time::g_fps25, 48000.0))
	{
		tape.samples.push_back(0.0F); // at the second input only
		tape.samples.push_back(sample);
	}
	const std::filesystem::path file = dir.path() / "tape.wav";
	gnubase::test::writeWav(file, tape);

	// What the outputs play comes back at the inputs: the tape is a file that is auditioned.
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice",
		{{"blockSize", 256}, {"inputLatency", 200}, {"outputLatency", 312}, {"loopback", true}});
	CHECK_THAT(client.call("sync.set", {{"sources", {{"timecode", "tape"}}}}).error, ContainsSubstring("timecode"));
	const Json ports = run(client, "audio.ports").at("inputs");
	REQUIRE(ports.size() == 2);
	const std::string port = GENERATE("", "second", "missing");
	const Json set = run(client, "sync.set",
		{{"sources",
			{{"externalSync", true}, {"timecode", "ltc"},
				{"ltcInput", port == "second" ? ports[1].at("name").get<std::string>() : port}}}});
	CHECK(set.at("sources").at("timecode") == "ltc");
	run(client, "audio.render", {{"frames", 256}}); // the settings reach the audio thread
	const auto frames = static_cast<int64_t>(tape.samples.size() / 2);
	run(client, "audition.start", {{"file", file.u8string()}, {"position", 0}, {"end", frames}});
	run(client, "audio.render", {{"frames", 96000}});
	if (port != "second") // the first input is silent, and one that isn't there has nothing
	{
		CHECK(run(client, "transport.get").at("playing") == false);
		return;
	}
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", true}, {"frameRate", "25"}});
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("playing") == true);
	// The project plays what the tape plays at the same time, from 10 s on.
	CHECK(std::abs(transport.at("position").get<int64_t>() - (480000 + 96000)) <= 1);
	// The tape ends after four seconds, and playback stops.
	run(client, "audio.render", {{"frames", 144000}});
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", false}, {"frameRate", nullptr}});
	CHECK(run(client, "transport.get").at("playing") == false);
}

TEST_CASE("LTC is read at the device's sample rate where the project has another", "[integration]")
{
	const int deviceRate = GENERATE(44100, 96000);
	CAPTURE(deviceRate);
	const gnubase::test::TempDir dir;
	gnubase::test::Audio tape;
	tape.channels = 1;
	tape.sampleRate = 48000; // the project's, so that the audition plays the samples as they are
	tape.samples = ltc(int64_t{10} * 24, 72, time::g_fps24, deviceRate);
	const std::filesystem::path file = dir.path() / "tape.wav";
	gnubase::test::writeWav(file, tape);

	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice",
		{{"blockSize", 256}, {"sampleRate", deviceRate}, {"outputLatency", 256}, {"loopback", true}});
	REQUIRE(run(client, "project.get").at("sampleRate") == 48000);
	REQUIRE(run(client, "audio.get").at("device").at("sampleRate") == deviceRate);
	run(client, "sync.set", {{"sources", {{"externalSync", true}, {"timecode", "ltc"}}}});
	run(client, "audio.render", {{"frames", 256}}); // the settings reach the audio thread
	run(client, "audition.start",
		{{"file", file.u8string()}, {"position", 0}, {"end", static_cast<int64_t>(tape.samples.size())}});
	run(client, "audio.render", {{"frames", 2 * deviceRate}});
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", true}, {"frameRate", "24"}});
}
