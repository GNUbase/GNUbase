// SPDX-License-Identifier: GPL-3.0-or-later
// The audio of video files (#479, reference manual p. 363): PCM and MP3 in MOV, MP4 and AVI files, read and imported.
//
// The fixtures have 0.1 s of stereo audio next to five 16x16 pictures. Frame f of channel c is the 16-bit sample
// (7 f + 1000 c) mod 65536 - 32768, at 48 kHz (movie-lpcm.mov: 0.02 s at 96 kHz), encoded with FFmpeg:
//   ffmpeg -f lavfi -i testsrc=size=16x16:rate=50 -i src.wav -bitexact -fflags +bitexact -c:v mjpeg -q:v 31 -shortest
//          -c:a pcm_s16le movie-sowt.mov
// with pcm_s24le for movie-in24.mov, pcm_s16be for movie-twos.mov, pcm_s32le for movie-lpcm.mov (whose sound
// description has version 2), pcm_s16le for movie-pcm.avi, libmp3lame at 64 kbit/s for movie-mp3.avi and .mp4 and aac
// for movie-aac.mov.
#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace fs = std::filesystem;
using Catch::Matchers::ContainsSubstring;

namespace
{
	std::string dataFile(const std::string& name)
	{
		return (fs::path(GNUBASE_TEST_DATA_DIR) / name).u8string();
	}

	float sampleAt(int64_t frame, int channel)
	{
		return static_cast<float>((((frame * 7) + (int64_t{channel} * 1000)) % 65536) - 32768) / 32768.0F;
	}

	// How many of the samples from frame on aren't the fixtures' signal.
	int64_t wrongSamples(const std::vector<float>& samples, int64_t frame)
	{
		int64_t wrong = 0;
		for (size_t i = 0; i < samples.size(); ++i)
			if (samples[i] != sampleAt(frame + static_cast<int64_t>(i / 2), static_cast<int>(i % 2)))
				++wrong;
		return wrong;
	}

	// A copy of a fixture that change has edited.
	template <typename Change>
	std::string changedCopy(const test::TempDir& dir, const std::string& name, const Change& change)
	{
		std::ifstream in(fs::u8path(dataFile(name)), std::ios::binary);
		std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		change(bytes);
		const fs::path path = dir.path() / name;
		std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		return path.u8string();
	}
}

TEST_CASE("AudioFileReader reads the PCM audio of MOV and AVI files bit for bit", "[unit]")
{
	struct Fixture
	{
		const char* name;
		double sampleRate;
		int64_t frames;
		SampleFormat format;
	};
	const auto fixture = GENERATE(Fixture{"movie-sowt.mov", 48000.0, 4800, SampleFormat::Int16},
		Fixture{"movie-twos.mov", 48000.0, 4800, SampleFormat::Int16},
		Fixture{"movie-in24.mov", 48000.0, 4800, SampleFormat::Int24},
		Fixture{"movie-lpcm.mov", 96000.0, 1920, SampleFormat::Int32},
		Fixture{"movie-pcm.avi", 48000.0, 4800, SampleFormat::Int16});
	INFO(fixture.name);
	const auto reader = AudioFileReader::open(dataFile(fixture.name));
	CHECK(reader->info().movie);
	CHECK(reader->info().sampleRate == fixture.sampleRate);
	CHECK(reader->info().channels == 2);
	CHECK(reader->info().sampleFormat == fixture.format);
	REQUIRE(reader->info().frames == fixture.frames);

	std::vector<float> samples(static_cast<size_t>(fixture.frames + 10) * 2);
	REQUIRE(
		reader->read(samples.data(), static_cast<size_t>(fixture.frames + 10)) == static_cast<size_t>(fixture.frames));
	samples.resize(static_cast<size_t>(fixture.frames) * 2);
	CHECK(wrongSamples(samples, 0) == 0);

	// A seek lands in the middle of a piece, and the read goes on into the next ones.
	const int64_t middle = fixture.frames / 3;
	reader->seek(middle);
	samples.resize(static_cast<size_t>(fixture.frames / 2) * 2);
	REQUIRE(reader->read(samples.data(), static_cast<size_t>(fixture.frames / 2)) ==
		static_cast<size_t>(fixture.frames / 2));
	CHECK(wrongSamples(samples, middle) == 0);
}

TEST_CASE("AudioFileReader reads the MP3 and AAC audio of video files", "[unit]")
{
	const auto* name = GENERATE("movie-mp3.avi", "movie-mp3.mp4", "movie-aac.mov");
	INFO(name);
	const auto reader = AudioFileReader::open(dataFile(name));
	CHECK(reader->info().format == (std::string(name) == "movie-aac.mov" ? AudioFormat::Aac : AudioFormat::Mp3));
	CHECK(reader->info().sampleRate == 48000.0);
	CHECK(reader->info().channels == 2);
	CHECK(reader->info().frames >= 4800);
	std::vector<float> samples(static_cast<size_t>(reader->info().frames) * 2);
	REQUIRE(reader->read(samples.data(), samples.size() / 2) == samples.size() / 2);
	const auto loudest =
		std::max_element(samples.begin(), samples.end(), [](float a, float b) { return std::abs(a) < std::abs(b); });
	CHECK(std::abs(*loudest) > 0.3F);
	reader->seek(2000);
	std::vector<float> again(1000);
	REQUIRE(reader->read(again.data(), 500) == 500);
	const auto diff = test::compareAudio(
		{again, 2, 48000}, {std::vector<float>(samples.begin() + 4000, samples.begin() + 5000), 2, 48000}, 1e-4F);
	CHECK(diff.report.empty());
}

TEST_CASE("AudioFileReader says why it can't read the audio of a video file", "[unit]")
{
	const test::TempDir dir;
	const auto replace = [](const std::string& from, const std::string& to)
	{
		return [from, to](std::string& bytes)
		{
			const size_t at = bytes.find(from);
			REQUIRE(at != std::string::npos);
			bytes.replace(at, to.size(), to);
		};
	};
	CHECK_THROWS_WITH(AudioFileReader::open(changedCopy(dir, "movie-sowt.mov", replace("sowt", "ac-3"))),
		ContainsSubstring("'ac-3'"));
	CHECK_THROWS_WITH(AudioFileReader::open(changedCopy(dir, "movie-twos.mov", replace("soun", "text"))),
		ContainsSubstring("no audio"));
	CHECK_THROWS_WITH(AudioFileReader::open(changedCopy(dir, "movie-pcm.avi", replace("auds", "txts"))),
		ContainsSubstring("no audio"));
	CHECK_THROWS_WITH(AudioFileReader::open(changedCopy(dir, "movie-in24.mov",
						  [](std::string& bytes)
						  {
							  // The chunk offsets behind the file's end.
							  const size_t at = bytes.rfind("stco"); // the audio track, after the pictures
							  REQUIRE(at != std::string::npos);
							  bytes[at + 12] = 0x7f;
						  })),
		ContainsSubstring("cut off"));
	// An AVI recording that was cut off plays as far as it goes.
	const auto cut = AudioFileReader::open(
		changedCopy(dir, "movie-pcm.avi", [](std::string& bytes) { bytes.resize(bytes.size() * 2 / 3); }));
	CHECK(cut->info().frames > 960);
	CHECK(cut->info().frames < 4800);
}

TEST_CASE("audioFile.import extracts the audio of video files into the media folder", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client{engine};
	const auto run = [&client](const char* command, const Json& parameters)
	{
		const Result result = client.call(command, parameters);
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const Json started = run("audioFile.import",
		{{"files", {dataFile("movie-sowt.mov"), dataFile("movie-pcm.avi"), dataFile("movie-mp3.mp4")}},
			{"position", 48000}});
	const Json job = test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json project = run("project.get", Json::object());
	REQUIRE(project.at("audioEvents").size() == 3);
	REQUIRE(project.at("media").size() == 3);
	for (const char* name : {"movie-sowt.wav", "movie-pcm.wav", "movie-mp3.wav"})
		CHECK(fs::is_regular_file(dir.path() / "Audio" / name));
	const auto reader = AudioFileReader::open((dir.path() / "Audio" / "movie-sowt.wav").u8string());
	std::vector<float> samples(size_t{4800} * 2);
	REQUIRE(reader->read(samples.data(), 4800) == 4800);
	CHECK(wrongSamples(samples, 0) == 0);
}
