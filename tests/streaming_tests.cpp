// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/diskstream.h"
#include "engine/audiofile/resampler.h"
#include "engine/dsp/warp.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
namespace test = gnubase::test;
using namespace std::chrono_literals;

namespace
{
	constexpr double g_pi = 3.14159265358979323846;

	// A reader whose reads are counted and wait, so that a test can stop the disk threads while one is in progress.
	class GatedReader final : public AudioFileReader
	{
	public:
		struct State
		{
			std::atomic<int> reads{0};
			bool begun = false;
			bool release = false;
			std::mutex mutex;
			std::condition_variable wake;
		};

		explicit GatedReader(std::shared_ptr<State> state) : m_state(std::move(state))
		{
			m_info.channels = 1;
			m_info.sampleRate = 48000.0;
			m_info.frames = 1000000;
		}

		size_t read(float* buffer, size_t frames) override
		{
			const int number = ++m_state->reads;
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->begun = true;
			}
			m_state->wake.notify_all();
			if (number == 1)
			{
				std::unique_lock lock(m_state->mutex);
				m_state->wake.wait(lock, [this] { return m_state->release; });
				lock.unlock();
			}
			else
			{
				// Reads after the first take a few milliseconds, so a thread that hasn't seen the stop flag yet still
				// gets a moment to; one that has stops before the next block (#3228).
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			const auto count = static_cast<size_t>(std::min<gnubase::time::Samples>(
				static_cast<gnubase::time::Samples>(frames), m_info.frames - m_position));
			std::fill_n(buffer, count, 0.25f);
			m_position += static_cast<gnubase::time::Samples>(count);
			return count;
		}

	protected:
		bool seekTo(gnubase::time::Samples frame) override
		{
			m_position = frame;
			return true;
		}

	private:
		std::shared_ptr<State> m_state;
		gnubase::time::Samples m_position = 0;
	};

	// A made-up file whose every sample is known: a ramp per channel, the second channel inverted. Reading can be
	// slowed down to simulate a slow disk.
	class SignalReader final : public AudioFileReader
	{
	public:
		SignalReader(int channels, double sampleRate, gnubase::time::Samples frames,
			std::chrono::microseconds delayPerRead = 0us)
			: m_delay(delayPerRead)
		{
			m_info.channels = channels;
			m_info.sampleRate = sampleRate;
			m_info.frames = frames;
		}

		static float value(gnubase::time::Samples frame, int channel)
		{
			const float ramp = static_cast<float>((frame % 4096) - 2048) / 4096.0f;
			return channel == 0 ? ramp : -ramp;
		}

		// Seeks wait while hold is set, so a test can look at a stream whose disk thread hasn't refilled it yet.
		void holdSeeksWhile(const std::atomic<bool>* hold) { m_hold = hold; }

		// Reads wait until open is set, for at most 10 s; waitedOut() tells whether one gave up.
		void waitInReadsFor(const std::atomic<bool>* open) { m_waitFor = open; }
		bool waitedOut() const { return m_waitedOut.load(); }

		// The file can't be read beyond frame, though it is longer by its header.
		void endAt(gnubase::time::Samples frame) { m_end = frame; }

		// Reads set opens, which another reader can wait for.
		void openWhenRead(std::atomic<bool>* opens) { m_opens = opens; }

		// The first frame any read asked for so far, -1 before the first read.
		gnubase::time::Samples lowestRead() const { return m_lowestRead.load(); }

		// True if two threads read at once.
		bool overlapped() const { return m_overlapped.load(); }

		size_t read(float* buffer, size_t frames) override
		{
			if (++m_reading > 1)
				m_overlapped.store(true);
			if (const auto lowest = m_lowestRead.load(); lowest < 0 || m_position < lowest)
				m_lowestRead.store(m_position);
			if (m_opens != nullptr)
				m_opens->store(true);
			const auto deadline = std::chrono::steady_clock::now() + 10s;
			while (m_waitFor != nullptr && !m_waitFor->load() && !m_waitedOut.load())
			{
				m_waitedOut.store(std::chrono::steady_clock::now() > deadline);
				std::this_thread::sleep_for(1ms);
			}
			if (m_delay.count() > 0)
				std::this_thread::sleep_for(m_delay);
			const auto count =
				static_cast<size_t>(std::min<gnubase::time::Samples>(static_cast<gnubase::time::Samples>(frames),
					std::max<gnubase::time::Samples>(std::min(m_info.frames, m_end) - m_position, 0)));
			for (size_t i = 0; i < count; ++i)
				for (int channel = 0; channel < m_info.channels; ++channel)
					buffer[(i * static_cast<size_t>(m_info.channels)) + static_cast<size_t>(channel)] =
						value(m_position + static_cast<gnubase::time::Samples>(i), channel);
			m_position += static_cast<gnubase::time::Samples>(count);
			--m_reading;
			return count;
		}

	protected:
		bool seekTo(gnubase::time::Samples frame) override
		{
			while (m_hold != nullptr && m_hold->load())
				std::this_thread::sleep_for(1ms);
			m_position = frame;
			return true;
		}

	private:
		std::chrono::microseconds m_delay;
		gnubase::time::Samples m_position = 0;
		gnubase::time::Samples m_end = std::numeric_limits<gnubase::time::Samples>::max();
		const std::atomic<bool>* m_hold = nullptr;
		const std::atomic<bool>* m_waitFor = nullptr;
		std::atomic<bool>* m_opens = nullptr;
		std::atomic<bool> m_waitedOut{false};
		std::atomic<gnubase::time::Samples> m_lowestRead{-1};
		std::atomic<int> m_reading{0};
		std::atomic<bool> m_overlapped{false};
	};

	// Waits until the disk thread has filled the stream's buffer, as the transport will before playing.
	bool waitUntilReady(const DiskStream& stream)
	{
		const auto deadline = std::chrono::steady_clock::now() + 10s;
		while (!stream.ready())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(1ms);
		}
		return true;
	}

	// Reads the whole stream the way an audio thread does: blockFrames at a time, at the pace of real time if
	// realTime is set. It catches up on the scheduler's lateness (a sleep can overshoot by a 15.6 ms tick on
	// Windows, far more than a block), so it keeps real time on average. Like a device after an overrun, it doesn't
	// catch up after a stall: reading the late blocks all at once would empty the buffer faster than real time,
	// which no device does.
	std::vector<float> play(DiskStream& stream, gnubase::time::Samples frames, size_t blockFrames, bool realTime)
	{
		constexpr auto stall = std::chrono::milliseconds(50);
		using Clock = std::chrono::steady_clock;
		const auto channels = static_cast<size_t>(stream.channels());
		std::vector<float> output(static_cast<size_t>(frames) * channels);
		const auto period = std::chrono::duration<double>(static_cast<double>(blockFrames) / stream.sampleRate());
		auto start = Clock::now();
		size_t first = 0; // the block read at start
		size_t done = 0;
		for (size_t block = 0; done < static_cast<size_t>(frames); ++block)
		{
			if (realTime)
			{
				const auto due = start + std::chrono::duration_cast<Clock::duration>(period * (block - first));
				const auto now = Clock::now();
				if (now - due > stall)
				{
					start = now;
					first = block;
				}
				else
				{
					std::this_thread::sleep_until(due);
				}
			}
			const size_t count = std::min(blockFrames, static_cast<size_t>(frames) - done);
			stream.read(output.data() + (done * channels), count);
			done += count;
		}
		return output;
	}

	// The frames of output, from frame from on, that differ from the made-up file's samples from its frame first on:
	// silent ones, where the stream dropped out, and foreign ones, which hold samples that don't belong there, such
	// as audio from before a seek.
	struct Mismatches
	{
		size_t silent = 0;
		size_t foreign = 0;
	};

	Mismatches compare(const std::vector<float>& output, int channels, gnubase::time::Samples first, size_t from = 0)
	{
		Mismatches result;
		const auto count = output.size() / static_cast<size_t>(channels);
		for (size_t frame = from; frame < count; ++frame)
		{
			bool wrong = false;
			bool silent = true;
			for (int channel = 0; channel < channels; ++channel)
			{
				const float sample = output[(frame * static_cast<size_t>(channels)) + static_cast<size_t>(channel)];
				wrong = wrong ||
					sample != SignalReader::value(first + static_cast<gnubase::time::Samples>(frame - from), channel);
				silent = silent && sample == 0.0f;
			}
			if (wrong)
				++(silent ? result.silent : result.foreign);
		}
		return result;
	}

	// How many frames of output differ from the made-up file's samples.
	size_t mismatches(const std::vector<float>& output, int channels, gnubase::time::Samples first)
	{
		const Mismatches result = compare(output, channels, first);
		return result.silent + result.foreign;
	}

	std::vector<float> sine(double frequency, double sampleRate, size_t frames, double amplitude = 0.5)
	{
		std::vector<float> samples(frames);
		for (size_t i = 0; i < frames; ++i)
			samples[i] =
				static_cast<float>(amplitude * std::sin(2.0 * g_pi * frequency * static_cast<double>(i) / sampleRate));
		return samples;
	}

	std::vector<float> resampleAll(const std::vector<float>& input, double from, double to, int channels, size_t piece)
	{
		Resampler resampler(from, to, channels, piece);
		std::vector<float> output;
		const auto frames = input.size() / static_cast<size_t>(channels);
		for (size_t done = 0; done < frames; done += piece)
			resampler.process(
				input.data() + (done * static_cast<size_t>(channels)), std::min(piece, frames - done), output);
		resampler.finish(output);
		return output;
	}

	double rms(const std::vector<float>& samples, size_t first, size_t last)
	{
		double sum = 0.0;
		for (size_t i = first; i < last; ++i)
			sum += static_cast<double>(samples[i]) * samples[i];
		return std::sqrt(sum / static_cast<double>(last - first));
	}

	double frequency(const std::vector<float>& samples, double sampleRate, size_t first, size_t last)
	{
		int crossings = 0;
		for (size_t i = first + 1; i < last; ++i)
			if ((samples[i - 1] < 0.0f) != (samples[i] < 0.0f))
				++crossings;
		return crossings / 2.0 / (static_cast<double>(last - first) / sampleRate);
	}
}

TEST_CASE("resampling keeps pitch, level and timing", "[unit]")
{
	for (const double to : {48000.0, 96000.0, 22050.0})
	{
		INFO("44100 to " << to);
		std::vector<float> input = sine(1000.0, 44100.0, 44100);
		input[22050] = 1.0f; // a click at half a second
		const std::vector<float> output = resampleAll(input, 44100.0, to, 1, 1000);
		CHECK(output.size() == static_cast<size_t>(std::lround(to)));

		const auto at = [to](double seconds) { return static_cast<size_t>(seconds * to); };
		CHECK(std::abs(frequency(output, to, at(0.1), at(0.4)) - 1000.0) < 5.0);
		CHECK(std::abs(rms(output, at(0.1), at(0.4)) - (0.5 / std::sqrt(2.0))) < 0.002);
		// The click stands out from the sine where it was, half a second in.
		size_t peak = at(0.45);
		for (size_t i = at(0.45); i < at(0.55); ++i)
		{
			const double expected = 0.5 * std::sin(2.0 * g_pi * 1000.0 * static_cast<double>(i) / to);
			const double previous = 0.5 * std::sin(2.0 * g_pi * 1000.0 * static_cast<double>(peak) / to);
			if (std::abs(output[i] - expected) > std::abs(output[peak] - previous))
				peak = i;
		}
		CHECK(std::abs(static_cast<double>(peak) - (0.5 * to)) <= 1.0);
	}
}

TEST_CASE("resampling removes what lies above the new sample rate's limit", "[unit]")
{
	// 30 kHz can exist at 96 kHz, but not at 44.1 kHz, whose limit is 22.05 kHz.
	const std::vector<float> output = resampleAll(sine(30000.0, 96000.0, 96000), 96000.0, 44100.0, 1, 4096);
	CHECK(rms(output, 4410, 39690) < 1e-4); // more than 80 dB down
}

TEST_CASE("resampling in pieces gives what resampling at once gives", "[unit]")
{
	std::vector<float> stereo(size_t{2} * 20000);
	for (size_t i = 0; i < stereo.size(); ++i)
		stereo[i] = static_cast<float>(std::sin(static_cast<double>(i) * 0.013) * 0.7);
	const std::vector<float> whole = resampleAll(stereo, 48000.0, 44100.0, 2, 20000);
	const std::vector<float> pieces = resampleAll(stereo, 48000.0, 44100.0, 2, 77);
	REQUIRE(whole.size() == pieces.size());
	float worst = 0.0f;
	for (size_t i = 0; i < whole.size(); ++i)
		worst = std::max(worst, std::abs(whole[i] - pieces[i]));
	CHECK(worst < 1e-6f);
	CHECK(resampleAll(stereo, 48000.0, 48000.0, 2, 1000) == stereo); // equal rates pass through
}

TEST_CASE("a stream delivers its file to the audio thread, then silence", "[integration]")
{
	DiskStreamer streamer;
	const auto stream = streamer.open(std::make_unique<SignalReader>(2, 48000.0, 20000), 48000.0);
	CHECK(stream->channels() == 2);
	CHECK(stream->frames() == 20000);
	REQUIRE(waitUntilReady(*stream));
	const std::vector<float> output = play(*stream, 20000, 16, false);
	CHECK(mismatches(output, 2, 0) == 0);

	std::vector<float> after(64, 1.0f);
	CHECK(stream->read(after.data(), 32) == 0); // the end: silence, and no dropouts
	CHECK(std::all_of(after.begin(), after.end(), [](float value) { return value == 0.0f; }));
	CHECK(stream->dropouts() == 0);
}

TEST_CASE("a stream tells that it played silence for frames its file lacks", "[integration]")
{
	const double rate = GENERATE(48000.0, 44100.0);
	const bool warped = GENERATE(false, true);
	const bool complete = GENERATE(false, true);
	CAPTURE(rate, warped, complete);
	auto file = std::make_unique<SignalReader>(2, 48000.0, 60000);
	if (!complete)
		file->endAt(40000);
	std::unique_ptr<AudioFileReader> reader = std::move(file);
	if (warped)
		reader = std::make_unique<dsp::WarpReader>(
			std::move(reader), std::vector<dsp::WarpPoint>{{0.0, 0.0}, {60000.0, 60000.0}}, dsp::StretchAlgorithm{});
	DiskStreamer streamer;
	const auto stream = streamer.open(std::move(reader), rate);
	std::vector<float> output(size_t{64} * 2);
	const auto playNext = [&](gnubase::time::Samples frames)
	{
		for (gnubase::time::Samples done = 0; done < frames; done += 64)
		{
			while (!stream->full())
				std::this_thread::sleep_for(1ms);
			stream->read(output.data(), 64);
		}
	};
	playNext(20000); // the stream has read on past the end by then, but played nothing from there
	CHECK(!stream->takeLost());
	playNext(stream->frames() - 20000 + 128);
	CHECK(stream->takeLost() == !complete);
	CHECK(!stream->takeLost());
}

TEST_CASE("a stream's load counts every block the disk thread still has to fill", "[integration]")
{
	DiskStreamSettings settings;
	settings.blockFrames = 1024;
	settings.blocks = 8;

	// A new stream hasn't read anything yet: its whole buffer is still to fill.
	const DiskStream fresh(std::make_unique<SignalReader>(1, 48000.0, 100000), 48000.0, settings);
	CHECK(fresh.load() == 1.0);

	DiskStreamer streamer;
	auto reader = std::make_unique<SignalReader>(1, 48000.0, 100000);
	std::atomic<bool> hold{false};
	reader->holdSeeksWhile(&hold);
	const auto stream = streamer.open(std::move(reader), 48000.0, settings);
	REQUIRE(waitUntilReady(*stream));
	CHECK(stream->load() == 0.0);

	// After a seek every block holds audio from before it: the buffer is empty until the disk thread refills it,
	// whether it has taken the seek yet or not.
	hold = true;
	stream->seek(50000);
	CHECK(stream->load() == 1.0);
	std::this_thread::sleep_for(20ms); // the disk thread takes the old blocks back and waits in the seek
	CHECK(stream->load() == 1.0);
	hold = false;
	REQUIRE(waitUntilReady(*stream));
	CHECK(stream->load() == 0.0);
}

TEST_CASE("tiny buffers and a slow disk cause no dropouts", "[integration][slow]")
{
	// The disk takes 2 ms for each block of 1024 frames, about 21 ms of audio; the audio thread asks for 16 frames
	// at a time, in real time, for a second.
	DiskStreamer streamer;
	DiskStreamSettings settings;
	settings.blockFrames = 1024;
	settings.blocks = 16;
	const auto stream = streamer.open(std::make_unique<SignalReader>(2, 48000.0, 48000, 2000us), 48000.0, settings);
	REQUIRE(waitUntilReady(*stream));
	const std::vector<float> output = play(*stream, 48000, 16, true);
	CHECK(stream->dropouts() == 0);
	CHECK(mismatches(output, 2, 0) == 0);
}

TEST_CASE("a disk too slow for real time shows as dropouts, and the stream keeps its timing", "[integration][slow]")
{
	// 30 ms for 256 frames, about 5 ms of audio: the disk can't keep up.
	DiskStreamer streamer;
	DiskStreamSettings settings;
	settings.blockFrames = 256;
	settings.blocks = 4;
	const auto stream = streamer.open(std::make_unique<SignalReader>(1, 48000.0, 24000, 30000us), 48000.0, settings);
	REQUIRE(waitUntilReady(*stream));
	const std::vector<float> output = play(*stream, 24000, 64, true);
	CHECK(stream->dropouts() > 0);
	// Frames that arrived are where they belong; the others are silence.
	size_t wrong = 0;
	for (size_t frame = 0; frame < output.size(); ++frame)
		if (output[frame] != 0.0f && output[frame] != SignalReader::value(static_cast<int64_t>(frame), 0))
			++wrong;
	CHECK(wrong == 0);
}

TEST_CASE("after seeking, the stream continues at the new position", "[integration]")
{
	DiskStreamer streamer;
	// A buffer much smaller than the file, as with real files, of about 370 ms: enough for a busy test machine.
	DiskStreamSettings settings;
	settings.blockFrames = 1024;
	settings.blocks = 16;
	const auto stream = streamer.open(std::make_unique<SignalReader>(2, 44100.0, 100000), 44100.0, settings);
	REQUIRE(waitUntilReady(*stream));
	play(*stream, 5000, 128, true); // in real time: faster than that, a small buffer runs dry
	stream->seek(70000);
	REQUIRE(waitUntilReady(*stream));
	const std::vector<float> output = play(*stream, 20000, 128, true);

	// Nothing from before the seek, and every silent frame where the file belongs is a dropout the stream counted.
	const Mismatches wrong = compare(output, 2, 70000);
	CHECK(wrong.foreign == 0);
	CHECK(wrong.silent <= stream->dropouts());
	CHECK(stream->dropouts() == 0);
}

TEST_CASE("a stream opened at a frame reads nothing from before it", "[integration]")
{
	// #3145: a disk thread could read the file's beginning before the seek that followed opening the stream, or not,
	// by chance; a stretcher that kept something of it played differently then.
	DiskStreamer streamer;
	auto reader = std::make_unique<SignalReader>(2, 48000.0, 100000);
	const SignalReader& file = *reader; // the stream keeps it
	const auto stream = streamer.open(std::move(reader), 48000.0, {}, 70000);
	REQUIRE(waitUntilReady(*stream));
	CHECK(file.lowestRead() == 70000);
	const Mismatches wrong = compare(play(*stream, 5000, 128, false), 2, 70000);
	CHECK(wrong.foreign == 0);
	CHECK(wrong.silent == 0);
}

TEST_CASE("seeking during playback never plays audio from before the seek", "[integration]")
{
	// The audio thread keeps reading while the stream seeks, as it does when the transport locates.
	DiskStreamer streamer;
	DiskStreamSettings settings;
	settings.blockFrames = 1024;
	settings.blocks = 16;
	const auto stream = streamer.open(std::make_unique<SignalReader>(1, 48000.0, 100000), 48000.0, settings);
	REQUIRE(waitUntilReady(*stream));
	play(*stream, 2000, 64, false);
	const uint64_t dropoutsBefore = stream->dropouts();
	stream->seek(60000);
	const std::vector<float> output = play(*stream, 20000, 64, true);

	// Silence while the stream finds the new position, then the file from there on, without a gap.
	const auto first = static_cast<size_t>(
		std::find_if(output.begin(), output.end(), [](float value) { return value != 0.0f; }) - output.begin());
	REQUIRE(first < 10000);
	const Mismatches wrong = compare(output, 1, 60000, first);
	const uint64_t dropouts = stream->dropouts() - dropoutsBefore;
	CHECK(wrong.foreign == 0);
	CHECK(wrong.silent <= dropouts);
	CHECK(dropouts == 0);
}

TEST_CASE("the disk threads fill streams at once, and each stream from one thread at a time", "[integration]")
{
	// One disk thread can't run a stretcher for each of many shifted events in real time (#1735): with several,
	// a stream whose reads take long holds up only its own thread. Here the first stream's reads wait for the
	// second's: on a single disk thread they would wait in vain.
	DiskStreamer streamer(2);
	CHECK(streamer.threads() == 2);
	std::atomic<bool> secondRead{false};
	auto first = std::make_unique<SignalReader>(1, 48000.0, 20000);
	auto second = std::make_unique<SignalReader>(1, 48000.0, 20000);
	first->waitInReadsFor(&secondRead);
	second->openWhenRead(&secondRead);
	const SignalReader& waiting = *first;
	const auto a = streamer.open(std::move(first), 48000.0);
	const auto b = streamer.open(std::move(second), 48000.0);
	REQUIRE(waitUntilReady(*a));
	REQUIRE(waitUntilReady(*b));
	CHECK_FALSE(waiting.waitedOut());

	// Four threads and slow reads: no stream is ever read by two threads at once, and every one plays its file,
	// which fits into its buffer.
	DiskStreamer four(4);
	DiskStreamSettings settings;
	settings.blockFrames = 512;
	settings.blocks = 16;
	std::vector<const SignalReader*> readers;
	std::vector<std::shared_ptr<DiskStream>> streams;
	for (int i = 0; i < 8; ++i)
	{
		auto reader = std::make_unique<SignalReader>(1, 48000.0, 8192, 200us);
		readers.push_back(reader.get());
		streams.push_back(four.open(std::move(reader), 48000.0, settings));
	}
	for (size_t i = 0; i < streams.size(); ++i)
	{
		INFO("stream " << i);
		REQUIRE(waitUntilReady(*streams[i]));
		const std::vector<float> output = play(*streams[i], 8192, 64, false);
		CHECK(mismatches(output, 1, 0) == 0);
		CHECK_FALSE(readers[i]->overlapped());
	}
}

TEST_CASE("a disk thread stops after the read it is in when told to stop (#3228)", "[integration]")
{
	DiskStreamSettings settings;
	settings.blockFrames = 256;
	settings.blocks = 8;
	const std::shared_ptr<GatedReader::State> state = std::make_shared<GatedReader::State>();
	auto streamer = std::make_unique<DiskStreamer>(1);
	std::vector<std::shared_ptr<DiskStream>> streams;
	streams.reserve(4);
	for (int i = 0; i < 4; ++i)
		streams.push_back(streamer->open(std::make_unique<GatedReader>(state), 48000.0, settings));
	{
		std::unique_lock lock(state->mutex);
		REQUIRE(state->wake.wait_for(lock, std::chrono::seconds(30), [&state] { return state->begun; }));
	}
	// The test's own thread stops the streamer; a helper opens the gate after a moment, so the stop flag is set
	// before the read in progress returns without the test depending on that thread starting in time.
	std::thread gate(
		[state]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			{
				const std::scoped_lock lock(state->mutex);
				state->release = true;
			}
			state->wake.notify_all();
		});
	streamer.reset();
	gate.join();
	CHECK(state->reads.load() < 8);
}

TEST_CASE("streams play files at the output sample rate, and seeking stays exact", "[integration]")
{
	const auto source = [] { return std::make_unique<SignalReader>(2, 44100.0, 44100); };
	std::vector<float> file(size_t{2} * 44100);
	source()->read(file.data(), 44100);
	const std::vector<float> expected = resampleAll(file, 44100.0, 48000.0, 2, 4096);

	DiskStreamer streamer;
	const auto stream = streamer.open(source(), 48000.0);
	CHECK(stream->frames() == 48000);
	REQUIRE(waitUntilReady(*stream));
	const std::vector<float> output = play(*stream, 48000, 64, false);
	REQUIRE(output.size() == expected.size());
	float worst = 0.0f;
	for (size_t i = 0; i < output.size(); ++i)
		worst = std::max(worst, std::abs(output[i] - expected[i]));
	CHECK(worst < 1e-5f);

	for (const int64_t position : {int64_t{30001}, int64_t{17}, int64_t{47000}})
	{
		INFO("seek to " << position);
		stream->seek(position);
		REQUIRE(waitUntilReady(*stream));
		const std::vector<float> part = play(*stream, 500, 64, false);
		worst = 0.0f;
		for (size_t i = 0; i < part.size(); ++i)
			worst = std::max(worst, std::abs(part[i] - expected[(static_cast<size_t>(position) * 2) + i]));
		CHECK(worst < 1e-4f);
	}
	CHECK(stream->dropouts() == 0);
}

TEST_CASE("media.convert writes a copy at the project's sample rate", "[integration]")
{
	const test::TempDir dir;
	const std::string input = (dir.path() / "take.wav").u8string();
	const std::string output = (dir.path() / "take 48k.wav").u8string();
	{
		WriteOptions options;
		options.sampleRate = 44100.0;
		options.channels = 1;
		const auto writer = AudioFileWriter::create(input, options);
		const std::vector<float> samples = sine(440.0, 44100.0, 44100);
		writer->write(samples.data(), samples.size());
		writer->close();
	}
	Engine engine;
	Client client(engine);
	const Result added = client.call("media.add", {{"path", input}});
	REQUIRE(added.ok());
	const Result converted =
		client.call("media.convert", {{"media", added.value.at("media").at("id")}, {"path", output}});
	INFO(converted.error);
	REQUIRE(converted.ok());
	REQUIRE(converted.value.at("job").is_object());
	const Json job = test::waitForJob(client, converted.value.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json& media = job.at("result").at("media");
	CHECK(media.at("sampleRate").get<double>() == 48000.0);
	CHECK(media.at("length") == 48000);
	CHECK(media.at("path") == output);
	const auto reader = AudioFileReader::open(output);
	CHECK(reader->info().sampleRate == 48000.0);
	CHECK(reader->info().sampleFormat == SampleFormat::Float32);

	CHECK(!client.call("media.convert", {{"media", 999}, {"path", output}}).ok());
	// Never over a file of the project, such as the source: undo couldn't bring it back.
	CHECK(!client.call("media.convert", {{"media", added.value.at("media").at("id")}, {"path", input}}).ok());
	CHECK(AudioFileReader::open(input)->info().frames == 44100);

	// A cancelled conversion removes the file it wrote and adds no media file or undo step.
	const std::string cancelledPath = (dir.path() / "cancelled.wav").u8string();
	const Json cancelled = test::whileHeld(engine, client, "media.convert",
		{{"media", added.value.at("media").at("id")}, {"path", cancelledPath}},
		[&](uint64_t jobId)
		{
			const Result cancelledResult = client.call("job.cancel", {{"job", jobId}});
			REQUIRE(cancelledResult.ok());
		});
	CHECK(cancelled.at("state") == "cancelled");
	CHECK(!std::filesystem::exists(cancelledPath));
	CHECK(client.call("project.get").value.at("media").size() == 2); // the source and the converted copy

	// The cancelled conversion releases its path.
	const Result again =
		client.call("media.convert", {{"media", added.value.at("media").at("id")}, {"path", cancelledPath}});
	INFO(again.error);
	REQUIRE(again.ok());
	const Json againJob = test::waitForJob(client, again.value.at("job").at("id").get<uint64_t>());
	CHECK(againJob.at("state") == "done");
	CHECK(std::filesystem::exists(cancelledPath));
}

TEST_CASE("a failed media.convert leaves a file already at path alone", "[integration]")
{
	const test::TempDir dir;
	const std::string source = (dir.path() / "offline.wav").u8string();
	const std::string output = (dir.path() / "existing.wav").u8string();
	REQUIRE(std::ofstream(output, std::ios::binary) << "already here");
	Engine engine;
	Client client(engine);
	const Result added =
		client.call("media.add", {{"path", source}, {"sampleRate", 48000.0}, {"channels", 1}, {"length", 48000}});
	INFO(added.error);
	REQUIRE(added.ok());
	const ObjectId media = added.value.at("media").at("id").get<ObjectId>();
	const Result converted = client.call("media.convert", {{"media", media}, {"path", output}});
	INFO(converted.error);
	REQUIRE(converted.ok());
	const Json job = test::waitForJob(client, converted.value.at("job").at("id").get<uint64_t>());
	CHECK(job.at("state") == "failed");
	CHECK(std::filesystem::exists(output));
	CHECK(test::readText(output) == "already here");
	CHECK(client.call("project.get").value.at("media").size() == 1);

	// The failed conversion releases its path.
	const Result again = client.call("media.convert", {{"media", media}, {"path", output}});
	INFO(again.error);
	REQUIRE(again.ok());
	CHECK(test::waitForJob(client, again.value.at("job").at("id").get<uint64_t>()).at("state") == "failed");
	CHECK(test::readText(output) == "already here");
}

TEST_CASE("media.convert refuses a path a running conversion writes", "[integration]")
{
	const test::TempDir dir;
	const std::string input = (dir.path() / "take.wav").u8string();
	const std::string output = (dir.path() / "take 48k.wav").u8string();
	{
		WriteOptions options;
		options.sampleRate = 44100.0;
		options.channels = 1;
		const auto writer = AudioFileWriter::create(input, options);
		const std::vector<float> samples = sine(440.0, 44100.0, 44100);
		writer->write(samples.data(), samples.size());
		writer->close();
	}
	Engine engine;
	Client client(engine);
	const Result added = client.call("media.add", {{"path", input}});
	REQUIRE(added.ok());
	const ObjectId media = added.value.at("media").at("id").get<ObjectId>();
	const Json first = test::whileHeld(engine, client, "media.convert", {{"media", media}, {"path", output}},
		[&](uint64_t)
		{
			const Result second = client.call("media.convert", {{"media", media}, {"path", output}});
			CHECK_THAT(second.error, ContainsSubstring("being written"));
			CHECK(!second.ok());
		});
	INFO(first.dump());
	CHECK(first.at("state") == "done");
	CHECK(first.at("result").at("media").at("path") == output);
	CHECK(AudioFileReader::open(output)->info().frames == 48000);
	CHECK(client.call("project.get").value.at("media").size() == 2);
}
