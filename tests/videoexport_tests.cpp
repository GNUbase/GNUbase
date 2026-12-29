// SPDX-License-Identifier: GPL-3.0-or-later
// Video export (#198, reference manual pp. 1535-1542): Replace Audio in Video, which copies a video event's file
// with the stereo output bus's mixdown in place of its audio, rendered through the audio mixdown's render.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/videoinfo.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/moviefiles.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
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

TEST_CASE("video.replaceAudio keeps the source movie time scale for a video over two minutes", "[integration]")
{
	Fixture f;
	test::H264Mp4Options options;
	options.width = 160;
	options.height = 120;
	options.timescale = 29970;
	options.frameDuration = 1001;
	options.frames = 3600; // 120.24 s
	options.movieScale = 29970;
	const fs::path movie = f.dir.path() / "long.mp4";
	test::writeBytes(movie, test::makeH264Mp4(options));
	const ObjectId event = f.addVideo(movie);
	const Json result = run(f.client, "video.replaceAudio",
		{{"events", Json::array({event})}, {"folder", (f.dir.path() / "out").u8string()}});
	REQUIRE(result.at("files").size() == 1);
	CHECK(result.at("files").at(0).at("frames") == 48000);
	const fs::path output = f.dir.path() / "out" / "long.mp4";
	REQUIRE(fs::is_regular_file(output));

	const std::optional<VideoStream> video = detail::readVideoStream(output.u8string());
	REQUIRE(video.has_value());
	const VideoStream stream = video.value_or(VideoStream{});
	CHECK(stream.width == 160);
	CHECK(stream.height == 120);
	CHECK(stream.frames == 3600);
	CHECK(stream.framesPerSecond == Catch::Approx(29970.0 / 1001.0).epsilon(0.001));
	const std::pair<uint32_t, uint64_t> times = test::movieHeaderTimes(test::readBytes(output));
	CHECK(times.first == 29970);
	CHECK(times.second == static_cast<uint64_t>(3600) * 1001);
	CHECK(readAudio(output.u8string()).size() == 48000 * 2);
}

TEST_CASE(
	"video.replaceAudio refuses to overwrite the source video through another spelling of its path", "[integration]")
{
	Fixture f;
	const fs::path movie = f.dir.path() / "clip.mp4";
	test::writeBytes(movie, test::makeH264Mp4(160, 120, 1000, 40, 50));
	const std::vector<uint8_t> original = test::readBytes(movie);
	const ObjectId event = f.addVideo(movie);
	const fs::path sub = f.dir.path() / "sub";
	fs::create_directories(sub);
	const fs::path spelled = sub / "..";
	CHECK_THAT(reject(f.client, "video.replaceAudio",
				   {{"events", Json::array({event})}, {"folder", spelled.u8string()}, {"overwrite", true}}),
		ContainsSubstring("source video file"));
	CHECK(test::readBytes(movie) == original);
	CHECK(!fs::exists(f.dir.path() / "clip.mp4.part"));
}

TEST_CASE("video.replaceAudio drops the old audio track and its samples and takes the length from the video track",
	"[integration]")
{
	Fixture f;
	test::H264Mp4Options options;
	options.width = 160;
	options.height = 120;
	options.timescale = 1000;
	options.frameDuration = 40;
	options.frames = 50; // 2 s of pictures
	options.movieScale = 1000;
	options.oldAudioSeconds = 8; // longer than the pictures, so the source movie box says 8 s
	options.timecodeReference = true;
	const fs::path movie = f.dir.path() / "old.mp4";
	test::writeBytes(movie, test::makeH264Mp4(options));
	REQUIRE(test::containsBytes(test::readBytes(movie), "OLDAUDIO"));
	REQUIRE(test::containsBytes(test::readBytes(movie), "tref"));
	// The project event lasts 5 s, longer than the 2 s of pictures, and the old audio is 8 s.
	const ObjectId event = f.addVideo(movie, 0, 240000);
	const Json result = run(f.client, "video.replaceAudio",
		{{"events", Json::array({event})}, {"folder", (f.dir.path() / "out").u8string()}});
	REQUIRE(result.at("files").size() == 1);
	CHECK(result.at("files").at(0).at("frames") == 96000);
	const fs::path output = f.dir.path() / "out" / "old.mp4";
	REQUIRE(fs::is_regular_file(output));

	const std::vector<uint8_t> bytes = test::readBytes(output);
	const std::vector<std::string> handlers = test::movieTrackHandlers(bytes);
	CHECK(handlers.size() == 2);
	CHECK(std::count(handlers.begin(), handlers.end(), "vide") == 1);
	CHECK(std::count(handlers.begin(), handlers.end(), "soun") == 1);
	CHECK(!test::containsBytes(bytes, "OLDAUDIO"));
	CHECK(!test::containsBytes(bytes, "tref"));
	CHECK(test::movieHeaderTimes(bytes).second == 2000);
	const std::optional<VideoStream> video = detail::readVideoStream(output.u8string());
	REQUIRE(video.has_value());
	CHECK(video.value_or(VideoStream{}).frames == 50);
	CHECK(readAudio(output.u8string()).size() == 96000 * 2);
}

TEST_CASE("video.replaceAudio writes an MP4 from a MOV without a file type box", "[integration]")
{
	Fixture f;
	test::H264Mp4Options options;
	options.width = 160;
	options.height = 120;
	options.timescale = 1000;
	options.frameDuration = 40;
	options.frames = 50;
	options.fileType = false;
	const fs::path movie = f.dir.path() / "clip.mov";
	test::writeBytes(movie, test::makeH264Mp4(options));
	const ObjectId event = f.addVideo(movie);
	const Json result = run(f.client, "video.replaceAudio",
		{{"events", Json::array({event})}, {"folder", (f.dir.path() / "out").u8string()}});
	REQUIRE(result.at("files").size() == 1);
	CHECK(result.at("files").at(0).at("frames") == 48000);
	const fs::path output = f.dir.path() / "out" / "clip.mp4";
	REQUIRE(fs::is_regular_file(output));
	const std::vector<uint8_t> bytes = test::readBytes(output);
	const std::vector<test::TestBox> tops = test::readBoxes(bytes, 0, bytes.size());
	REQUIRE(!tops.empty());
	CHECK(tops.front().type == test::boxType("ftyp"));
	const std::optional<VideoStream> video = detail::readVideoStream(output.u8string());
	REQUIRE(video.has_value());
	CHECK(video.value_or(VideoStream{}).frames == 50);
	CHECK(readAudio(output.u8string()).size() == 48000 * 2);
}

TEST_CASE("video.replaceAudio writes 64-bit headers for a movie with 64-bit times", "[integration]")
{
	Fixture f;
	test::H264Mp4Options options;
	options.width = 160;
	options.height = 120;
	options.timescale = 1000000000;
	options.frameDuration = 40000000; // 25 fps
	options.frames = 125;             // 5 s, more than 32 bits of ticks in both time scales
	options.movieScale = 1000000000;
	const fs::path movie = f.dir.path() / "wide.mp4";
	test::writeBytes(movie, test::makeH264Mp4(options));
	const ObjectId event = f.addVideo(movie, 0, 240000); // 5 s
	const Json result = run(f.client, "video.replaceAudio",
		{{"events", Json::array({event})}, {"folder", (f.dir.path() / "out").u8string()}});
	REQUIRE(result.at("files").size() == 1);
	CHECK(result.at("files").at(0).at("frames") == 240000);
	const fs::path output = f.dir.path() / "out" / "wide.mp4";
	REQUIRE(fs::is_regular_file(output));
	const std::vector<uint8_t> bytes = test::readBytes(output);
	const std::pair<uint32_t, uint64_t> times = test::movieHeaderTimes(bytes);
	CHECK(times.first == 1000000000U);
	CHECK(times.second == 5000000000ULL);
	const std::optional<VideoStream> video = detail::readVideoStream(output.u8string());
	REQUIRE(video.has_value());
	const VideoStream stream = video.value_or(VideoStream{});
	CHECK(stream.frames == 125);
	CHECK(stream.framesPerSecond == Catch::Approx(25.0).epsilon(0.001));
	CHECK(readAudio(output.u8string()).size() == 240000 * 2);
}
