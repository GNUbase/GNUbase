// SPDX-License-Identifier: GPL-3.0-or-later
// Video export (#198, reference manual pp. 1535-1542): Replace Audio in Video, which copies a video event's file
// with the stereo output bus's mixdown in place of its audio, rendered through the audio mixdown's render.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/videoinfo.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/moviefiles.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace gnubase;
using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
namespace fs = std::filesystem;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		INFO(command);
		const Result result = client.call(command, std::move(parameters), std::chrono::seconds(60));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		if (result.value.is_object() && result.value.contains("job") && result.value.at("job").is_object() &&
			result.value.at("job").contains("id"))
		{
			const Json job = test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		INFO(command);
		const Result result = client.call(command, std::move(parameters), std::chrono::seconds(60));
		if (result.ok() && result.value.is_object() && result.value.contains("job") &&
			result.value.at("job").is_object())
		{
			const Json job = test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "failed");
			return job.at("error").get<std::string>();
		}
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	std::string dataFile(const std::string& name)
	{
		return (fs::path(GNUBASE_TEST_DATA_DIR) / name).u8string();
	}

	// A stereo sine tone of the given frames, at the project's sample rate.
	std::vector<float> tone(int64_t frames, double sampleRate = 48000.0)
	{
		std::vector<float> samples(static_cast<size_t>(frames) * 2);
		for (int64_t frame = 0; frame < frames; ++frame)
		{
			const double phase = 2.0 * 3.141592653589793 * 440.0 * static_cast<double>(frame) / sampleRate;
			samples[static_cast<size_t>(frame) * 2] = static_cast<float>(0.25 * std::sin(phase));
			samples[(static_cast<size_t>(frame) * 2) + 1] = static_cast<float>(0.125 * std::sin(phase * 2.0));
		}
		return samples;
	}

	// An engine with a dummy audio device, a stereo tone on the main mix, an H.264 video event and its media.
	struct Fixture
	{
		Fixture()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			const fs::path wav = dir.path() / "tone.wav";
			test::writeWav(wav, {tone(48000), 2, 48000});
			const Json media = run(client, "media.add", {{"path", wav.u8string()}}).at("media");
			const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id");
			const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
			run(client, "audioEvent.add",
				{{"track", track.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"length", 48000}});
			mainMix = 0;
			const Json project = run(client, "project.get");
			for (const Json& bus : project.at("busses"))
				if (bus.value("mainMix", false))
					mainMix = bus.at("id").get<ObjectId>();
			REQUIRE(mainMix != 0);
		}

		// Adds the video file at path as a silent video media file and a video event on the project's video track.
		ObjectId addVideo(const fs::path& path, int64_t offset = 0, int64_t end = 48000)
		{
			const Json media = run(client, "media.add", {{"path", path.u8string()}}).at("media");
			if (videoTrack == 0)
				videoTrack = run(client, "track.add", {{"type", "video"}, {"timeBase", "linear"}})
								 .at("track")
								 .at("id")
								 .get<ObjectId>();
			const Json event = run(client, "videoEvent.add",
				{{"media", media.at("id")}, {"track", videoTrack}, {"position", 0}, {"end", end},
					{"offset",
						offset}}).at("event");
			return event.at("id").get<ObjectId>();
		}

		// The expected mixdown of the main mix over start to end, as output frames.
		std::vector<float> mixdown(int64_t start, int64_t end)
		{
			const Json result = run(client, "mixdown.export",
				{{"folder", (dir.path() / "expected").u8string()}, {"name", "mix"},
					{"channels", Json::array({mainMix})}, {"start", start}, {"end", end}, {"format", "wav"},
					{"sampleFormat", "float32"}, {"conflicts", "overwrite"}});
			const std::string path = result.at("files").at(0).at("path").get<std::string>();
			const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
			std::vector<float> samples(static_cast<size_t>(reader->info().frames) * 2);
			REQUIRE(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) ==
				static_cast<size_t>(reader->info().frames));
			return samples;
		}

		Engine engine;
		Client client{engine};
		test::TempDir dir;
		ObjectId mainMix = 0;
		ObjectId videoTrack = 0;
	};

	std::vector<float> readAudio(const std::string& path)
	{
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
		INFO(path);
		CHECK(reader->info().format == AudioFormat::Mp3);
		CHECK(reader->info().movie);
		CHECK(reader->info().channels == 2);
		std::vector<float> samples(static_cast<size_t>(reader->info().frames) * 2);
		REQUIRE(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) ==
			static_cast<size_t>(reader->info().frames));
		return samples;
	}
}

TEST_CASE("video.replaceAudio embeds a stereo bus mixdown in a copy of the H.264 video file", "[integration]")
{
	Fixture f;
	const fs::path movie = f.dir.path() / "clip.mp4";
	test::writeBytes(movie, test::makeH264Mp4(320, 240, 1000, 40, 50)); // 25 fps, 2 s
	const ObjectId event = f.addVideo(movie);
	const fs::path folder = f.dir.path() / "out";
	const Json result = run(f.client, "video.replaceAudio",
		{{"events", Json::array({event})}, {"folder", folder.u8string()}, {"fileSuffix", " - mixed"}});
	const Json& files = result.at("files");
	REQUIRE(files.size() == 1);
	CHECK(files.at(0).at("event") == event);
	CHECK(files.at(0).at("name") == "clip - mixed.mp4");
	CHECK(files.at(0).at("frames") == 48000);
	const fs::path output = folder / "clip - mixed.mp4";
	REQUIRE(fs::is_regular_file(output));
	CHECK(files.at(0).at("path") == fs::absolute(output).u8string());

	// The video stream is copied unchanged, and the audio is the main mix's 1 s mixdown.
	const std::optional<VideoStream> video = detail::readVideoStream(output.u8string());
	REQUIRE(video.has_value());
	const VideoStream stream = video.value_or(VideoStream{});
	CHECK(stream.width == 320);
	CHECK(stream.height == 240);
	CHECK(stream.frames == 50);
	CHECK(stream.framesPerSecond == 25.0);
	const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(output.u8string());
	CHECK(reader->info().format == AudioFormat::Mp3);
	CHECK(reader->info().movie);
	CHECK(reader->info().sampleRate == 48000.0);
	CHECK(reader->info().channels == 2);
	CHECK(reader->info().frames == 48000);
	const std::vector<float> actual = readAudio(output.u8string());
	const std::vector<float> expected = f.mixdown(0, 48000);
	const test::AudioDiff diff = test::compareAudio({actual, 2, 48000}, {expected, 2, 48000}, 0.05F);
	INFO(diff.report);
	CHECK(diff.report.empty());

	// An existing file is refused without overwrite, and replaced with it.
	CHECK_THAT(reject(f.client, "video.replaceAudio",
				   {{"events", Json::array({event})}, {"folder", folder.u8string()}, {"fileSuffix", " - mixed"}}),
		ContainsSubstring("exists already"));
	run(f.client, "video.replaceAudio",
		{{"events", Json::array({event})}, {"folder", folder.u8string()}, {"fileSuffix", " - mixed"},
			{"overwrite", true}});
	CHECK(fs::is_regular_file(output));
}

TEST_CASE("video.replaceAudio fits the audio to the video event's offset and the video's end", "[integration]")
{
	Fixture f;
	const fs::path movie = f.dir.path() / "short.mp4";
	test::writeBytes(movie, test::makeH264Mp4(160, 120, 1000, 40, 25)); // 25 fps, 1 s
	// The event starts 12 frames (0.48 s) into the video and lasts 1 s, but the video ends 0.52 s later, so the
	// audio track plays 0.52 s of the mixdown.
	const ObjectId event = f.addVideo(movie, 12, 48000);
	const Json result = run(f.client, "video.replaceAudio",
		{{"events", Json::array({event})}, {"folder", (f.dir.path() / "out").u8string()}});
	REQUIRE(result.at("files").size() == 1);
	const int64_t played = 48000 - (12 * 48000 / 25); // 0.52 s at 48 kHz
	CHECK(result.at("files").at(0).at("frames") == played);
	const fs::path output = f.dir.path() / "out" / "short.mp4";
	REQUIRE(fs::is_regular_file(output));
	CHECK(readAudio(output.u8string()).size() == static_cast<size_t>(played) * 2);
}

TEST_CASE("video.replaceAudio refuses a non-H.264 video, another container and a non-stereo bus", "[integration]")
{
	Fixture f;
	// The fixture's video is MJPEG, not H.264.
	const ObjectId mjpeg = f.addVideo(fs::path(dataFile("movie-sowt.mov")), 0, 4800);
	CHECK_THAT(reject(f.client, "video.replaceAudio",
				   {{"events", Json::array({mjpeg})}, {"folder", (f.dir.path() / "out").u8string()}}),
		ContainsSubstring("not H.264"));
	const ObjectId avi = f.addVideo(fs::path(dataFile("movie-pcm.avi")), 0, 4800);
	CHECK_THAT(reject(f.client, "video.replaceAudio",
				   {{"events", Json::array({avi})}, {"folder", (f.dir.path() / "out").u8string()}}),
		ContainsSubstring("AVI file"));

	const fs::path movie = f.dir.path() / "clip.mp4";
	test::writeBytes(movie, test::makeH264Mp4(320, 240, 1000, 40, 50));
	const ObjectId event = f.addVideo(movie);
	const ObjectId surround =
		run(f.client, "bus.add", {{"direction", "output"}, {"format", "5.1"}}).at("bus").at("id").get<ObjectId>();
	CHECK_THAT(
		reject(f.client, "video.replaceAudio",
			{{"events", Json::array({event})}, {"folder", (f.dir.path() / "out").u8string()}, {"channel", surround}}),
		ContainsSubstring("stereo output bus"));

	run(f.client, "project.set", {{"sampleRate", 96000.0}});
	CHECK_THAT(reject(f.client, "video.replaceAudio",
				   {{"events", Json::array({event})}, {"folder", (f.dir.path() / "out").u8string()}}),
		ContainsSubstring("44100 and 48000"));
}
