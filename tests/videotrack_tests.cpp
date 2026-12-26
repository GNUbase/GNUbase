// SPDX-License-Identifier: GPL-3.0-or-later
// Video tracks, their video events and the playback mapping (#198, reference manual pp. 166, 1526-1542), the video
// stream headers read from movie files, and the video output and player settings. Decoding video files needs a codec
// library GNUbase doesn't have yet, so these test the model, the commands and the frame mapping, not pictures.
#include "engine/audiofile/videoinfo.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/time/timecode.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace gnubase;
using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
namespace fs = std::filesystem;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId idOf(const Json& object)
	{
		return object.at("id").get<ObjectId>();
	}

	std::vector<std::string> eventNames(Client& client)
	{
		std::vector<std::string> names;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				names.push_back(event->name);
		return names;
	}

	void put32(std::vector<uint8_t>& out, uint32_t value)
	{
		for (int i = 0; i < 4; ++i)
			out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xff));
	}

	void put16(std::vector<uint8_t>& out, uint16_t value)
	{
		out.push_back(static_cast<uint8_t>(value & 0xff));
		out.push_back(static_cast<uint8_t>((value >> 8) & 0xff));
	}

	void putBytes(std::vector<uint8_t>& out, const char* text)
	{
		out.insert(out.end(), text, text + std::strlen(text));
	}

	// An AVI chunk: id, size, content, padded to an even size.
	void chunk(std::vector<uint8_t>& out, const char* id, const std::vector<uint8_t>& content)
	{
		putBytes(out, id);
		put32(out, static_cast<uint32_t>(content.size()));
		out.insert(out.end(), content.begin(), content.end());
		if (content.size() % 2 != 0)
			out.push_back(0);
	}

	void list(std::vector<uint8_t>& out, const char* id, const std::vector<uint8_t>& content)
	{
		std::vector<uint8_t> listContent;
		putBytes(listContent, id);
		listContent.insert(listContent.end(), content.begin(), content.end());
		chunk(out, "LIST", listContent);
	}

	std::vector<uint8_t> strh(const char* type, uint32_t scale, uint32_t rate, uint32_t length)
	{
		std::vector<uint8_t> out(56, 0);
		std::memcpy(out.data(), type, 4);
		auto at = [&out](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				out[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		at(20, scale);
		at(24, rate);
		at(32, length);
		return out;
	}

	// An AVI file with a video stream of the given size, frame rate and frame count, and a PCM audio stream of one
	// second, so that the audio reader opens it too.
	std::vector<uint8_t> makeAvi(int width, int height, uint32_t scale, uint32_t rate, uint32_t frames)
	{
		std::vector<uint8_t> videoStrf(40, 0);
		auto at32 = [&videoStrf](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				videoStrf[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		at32(0, 40);
		at32(4, static_cast<uint32_t>(width));
		at32(8, static_cast<uint32_t>(height));
		videoStrf[12] = 1;  // planes
		videoStrf[14] = 24; // bits

		std::vector<uint8_t> audioStrf(16, 0);
		auto a32 = [&audioStrf](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				audioStrf[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		a32(0, 1); // PCM
		a32(2, 2); // channels (offset 2, 16 bits)
		audioStrf[2] = 2;
		audioStrf[3] = 0;
		a32(4, 48000);      // sample rate
		a32(8, 48000 * 4);  // byte rate
		audioStrf[12] = 4;  // block align
		audioStrf[14] = 16; // bits

		std::vector<uint8_t> videoStrl;
		chunk(videoStrl, "strh", strh("vids", scale, rate, frames));
		chunk(videoStrl, "strf", videoStrf);
		std::vector<uint8_t> audioStrl;
		chunk(audioStrl, "strh", strh("auds", 1, 48000, 48000));
		chunk(audioStrl, "strf", audioStrf);

		std::vector<uint8_t> hdrl;
		chunk(hdrl, "avih", std::vector<uint8_t>(56, 0));
		list(hdrl, "strl", videoStrl);
		list(hdrl, "strl", audioStrl);

		std::vector<uint8_t> movi;
		chunk(movi, "01wb", std::vector<uint8_t>(48000 * 4, 0)); // one second of silence
		std::vector<uint8_t> moviList;
		list(moviList, "movi", movi);

		std::vector<uint8_t> file;
		list(file, "hdrl", hdrl); // placeholder, rebuilt below with the RIFF wrapper
		std::vector<uint8_t> riffContent;
		putBytes(riffContent, "AVI ");
		riffContent.insert(riffContent.end(), file.begin(), file.end());
		riffContent.insert(riffContent.end(), moviList.begin(), moviList.end());
		std::vector<uint8_t> out;
		chunk(out, "RIFF", riffContent);
		return out;
	}

	// An MP4 box: size (big-endian), type, content.
	std::vector<uint8_t> box(const char* type, const std::vector<uint8_t>& content)
	{
		std::vector<uint8_t> out;
		const uint32_t size = static_cast<uint32_t>(content.size() + 8);
		for (int i = 0; i < 4; ++i)
			out.push_back(static_cast<uint8_t>((size >> (8 * (3 - i))) & 0xff));
		putBytes(out, type);
		out.insert(out.end(), content.begin(), content.end());
		return out;
	}

	std::vector<uint8_t> u32box(uint32_t value)
	{
		std::vector<uint8_t> out(4);
		for (int i = 0; i < 4; ++i)
			out[i] = static_cast<uint8_t>((value >> (8 * (3 - i))) & 0xff);
		return out;
	}

	// A MOV/MP4 file whose movie box has one video track: the given picture size, time scale, per-frame duration and
	// frame count. No audio track: media.add reads it with explicit sampleRate, channels and length.
	std::vector<uint8_t> makeMp4(int width, int height, uint32_t timescale, uint32_t frameDuration, uint32_t frames)
	{
		std::vector<uint8_t> tkhd(84, 0);
		auto at = [&tkhd](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				tkhd[offset + i] = static_cast<uint8_t>((value >> (8 * (3 - i))) & 0xff);
		};
		at(12, 1); // track id
		at(76, static_cast<uint32_t>(width) << 16);
		at(80, static_cast<uint32_t>(height) << 16);

		std::vector<uint8_t> mdhd(24, 0);
		auto md = [&mdhd](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				mdhd[offset + i] = static_cast<uint8_t>((value >> (8 * (3 - i))) & 0xff);
		};
		md(12, timescale);
		md(16, frameDuration * frames);

		std::vector<uint8_t> hdlr(24, 0);
		std::memcpy(hdlr.data() + 8, "vide", 4);

		std::vector<uint8_t> stts(16, 0);
		auto st = [&stts](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				stts[offset + i] = static_cast<uint8_t>((value >> (8 * (3 - i))) & 0xff);
		};
		st(4, 1);      // one entry
		st(8, frames); // count
		st(12, frameDuration);

		std::vector<uint8_t> stbl = box("stts", stts);
		std::vector<uint8_t> minf = box("stbl", stbl);
		std::vector<uint8_t> mdia = box("mdhd", mdhd);
		mdia = box("hdlr", hdlr);
		// assemble mdia properly: mdhd + hdlr + minf
		std::vector<uint8_t> mdiaContent;
		mdiaContent = box("mdhd", mdhd);
		std::vector<uint8_t> h = box("hdlr", hdlr);
		mdiaContent.insert(mdiaContent.end(), h.begin(), h.end());
		std::vector<uint8_t> mf = box("minf", minf);
		mdiaContent.insert(mdiaContent.end(), mf.begin(), mf.end());
		std::vector<uint8_t> mdiaBox = box("mdia", mdiaContent);

		std::vector<uint8_t> trakContent = box("tkhd", tkhd);
		trakContent.insert(trakContent.end(), mdiaBox.begin(), mdiaBox.end());
		std::vector<uint8_t> trak = box("trak", trakContent);

		std::vector<uint8_t> moov = box("moov", trak);
		std::vector<uint8_t> ftyp = box("ftyp", {'i', 's', 'o', 'm', 0, 0, 0, 0});

		std::vector<uint8_t> out = ftyp;
		out.insert(out.end(), moov.begin(), moov.end());
		return out;
	}

	void writeFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes)
	{
		std::ofstream file(path, std::ios::binary);
		file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}

	// Adds a media file of the given movie bytes and returns its id.
	ObjectId addMovie(Client& client, const std::filesystem::path& path)
	{
		return idOf(run(client, "media.add", {{"path", path.u8string()}}).at("media"));
	}

	// A pool media file as project.get lists it.
	Json mediaJsonOf(Client& client, ObjectId media)
	{
		const Json project = run(client, "project.get");
		for (const Json& item : project.at("media"))
			if (item.at("id") == media)
				return item;
		FAIL("no media file " << media);
	}

	// A track as project.get lists it (the list is flat, in track order; a track's folder is its parent).
	Json trackJsonOf(Client& client, ObjectId track)
	{
		const Json project = run(client, "project.get");
		for (const Json& item : project.at("tracks"))
			if (item.at("id") == track)
				return item;
		FAIL("no track " << track);
	}

	ObjectId addVideoTrack(Client& client, Json parameters = Json::object())
	{
		parameters["type"] = "video";
		parameters["timeBase"] = "linear"; // positions in samples, to keep the frame math readable
		return idOf(run(client, "track.add", std::move(parameters)).at("track"));
	}
}

TEST_CASE("frameRateFor maps a video's true rate to a supported project frame rate", "[unit]")
{
	using namespace gnubase::time;
	CHECK(frameRateFor(25.0) == std::optional{g_fps25});
	CHECK(frameRateFor(23.976) == std::optional{g_fps24PullDown});
	CHECK(frameRateFor(24.0) == std::optional{g_fps24});
	CHECK(frameRateFor(24.975) == std::optional{g_fps25PullDown});
	CHECK(frameRateFor(29.97) == std::optional{g_fps30PullDown});
	CHECK(frameRateFor(30000.0 / 1001.0) == std::optional{g_fps30PullDown});
	CHECK(frameRateFor(30.0) == std::optional{g_fps30});
	CHECK(frameRateFor(59.94) == std::optional{g_fps60PullDown});
	CHECK(frameRateFor(60.0) == std::optional{g_fps60});
	CHECK(frameRateFor(50.0) == std::optional{g_fps50});
	CHECK(!frameRateFor(20.0)); // no supported rate follows it
	CHECK(!frameRateFor(0.0));
	CHECK(!frameRateFor(-25.0));
	// A pull-down rate runs slow: its true rate is 0.1% below the nominal one.
	CHECK_THAT(realRate(g_fps30PullDown), WithinAbs(29.97, 0.001));
}

TEST_CASE("readVideoStream reads a video stream's header from AVI and MP4 files", "[unit]")
{
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	writeFile(avi, makeAvi(320, 240, 1, 25, 100)); // 25 fps, 100 frames
	const auto video = detail::readVideoStream(avi.u8string());
	REQUIRE(video.has_value());
	CHECK(video->width == 320);
	CHECK(video->height == 240);
	CHECK(video->frames == 100);
	CHECK(video->framesPerSecond == 25.0);

	const auto pulldown = dir.path() / "pulldown.avi";
	writeFile(pulldown, makeAvi(1920, 1080, 1001, 30000, 5994)); // 29.97 fps
	const auto slow = detail::readVideoStream(pulldown.u8string());
	REQUIRE(slow.has_value());
	CHECK(slow->width == 1920);
	CHECK(slow->frames == 5994);
	CHECK_THAT(slow->framesPerSecond, WithinAbs(30000.0 / 1001.0, 1e-9));

	const auto mp4 = dir.path() / "clip.mp4";
	writeFile(mp4, makeMp4(1280, 720, 1000, 40, 250)); // 25 fps at a 1000 tick scale
	const auto mp4Video = detail::readVideoStream(mp4.u8string());
	REQUIRE(mp4Video.has_value());
	CHECK(mp4Video->width == 1280);
	CHECK(mp4Video->height == 720);
	CHECK(mp4Video->frames == 250);
	CHECK(mp4Video->framesPerSecond == 25.0);

	const auto mp4Pulldown = dir.path() / "pulldown.mp4";
	writeFile(mp4Pulldown, makeMp4(640, 480, 30000, 1001, 3000)); // 29.97 fps
	const auto mp4Slow = detail::readVideoStream(mp4Pulldown.u8string());
	REQUIRE(mp4Slow.has_value());
	CHECK_THAT(mp4Slow->framesPerSecond, WithinAbs(30000.0 / 1001.0, 1e-9));

	// A WAV file has no video stream.
	const auto wav = dir.path() / "sound.wav";
	test::writeWav(wav, test::Audio{{}, 2, 48000});
	CHECK(!detail::readVideoStream(wav.u8string()).has_value());
}

TEST_CASE("a project has at most two video tracks, without a channel", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);

	const ObjectId first = addVideoTrack(client);
	const Json addedAll = run(client, "track.add", {{"type", "video"}});
	const Json added = addedAll.at("track");
	CHECK(idOf(added) != first);
	CHECK(addedAll.at("channel").is_null()); // a video track has no channel
	CHECK(added.at("channel") == 0);
	CHECK(added.at("type") == "video");
	CHECK(added.at("name") == "Video 02");
	CHECK_THAT(reject(client, "track.add", {{"type", "video"}}), ContainsSubstring("at most 2 video tracks"));
	// A video track can go into a folder, and duplicating it respects the limit.
	const ObjectId folder = idOf(run(client, "track.add", {{"type", "folder"}}).at("track"));
	run(client, "track.move", {{"track", first}, {"parent", folder}, {"index", 0}});
	CHECK(trackJsonOf(client, folder).at("type") == "folder");
	CHECK(trackJsonOf(client, first).at("parent") == folder); // a video track can go into a folder
	CHECK_THAT(reject(client, "track.duplicate", {{"track", first}}), ContainsSubstring("at most 2 video tracks"));
	// Its controls: Lock, Show Thumbnails and Show Frame Numbers, and a mute.
	run(client, "track.set", {{"track", first}, {"lock", true}, {"showThumbnails", false}, {"showFrameNumbers", true}});
	const Json track = trackJsonOf(client, first);
	CHECK(track.at("lock") == true);
	CHECK(track.at("showThumbnails") == false);
	CHECK(track.at("showFrameNumbers") == true);
	run(client, "track.set", {{"track", first}, {"mute", true}});
	CHECK(trackJsonOf(client, first).at("mute") == true);
	CHECK_THAT(reject(client, "track.set", {{"track", first}, {"solo", true}}), ContainsSubstring("mute and solo"));
	// The same controls are refused on an audio track.
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}).at("track"));
	CHECK_THAT(reject(client, "track.set", {{"track", audio}, {"showThumbnails", false}}),
		ContainsSubstring("only video tracks"));
	CHECK_THAT(reject(client, "track.set", {{"track", audio}, {"showFrameNumbers", true}}),
		ContainsSubstring("only video tracks"));
	eventNames(listener);
}

TEST_CASE("video events are added, listed, moved, trimmed, locked and removed", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	writeFile(avi, makeAvi(320, 240, 1, 25, 100)); // 4 s at 25 fps
	const ObjectId media = addMovie(client, avi);
	// The pool knows the file's video stream.
	const Json mediaJson = mediaJsonOf(client, media);
	REQUIRE(mediaJson.contains("video"));
	CHECK(mediaJson.at("video").at("width") == 320);
	CHECK(mediaJson.at("video").at("frames") == 100);
	CHECK(mediaJson.at("video").at("framesPerSecond") == 25.0);

	// Without a video track, videoEvent.add adds one. New tracks are linear here, so positions are samples.
	run(client, "settings.set", {{"key", "editing.defaultTimeBase"}, {"value", "linear"}});
	eventNames(listener); // drain the media.add's events
	const Json added = run(client, "videoEvent.add", {{"media", media}, {"position", 48000}});
	const Json event = added.at("event");
	const ObjectId track = event.at("track").get<ObjectId>();
	CHECK(run(client, "project.get").at("tracks").at(0).at("type") == "video");
	CHECK(event.at("position") == 48000); // linear track: samples
	// The whole video from the event's start: 100 frames at 25 fps is 4 s, 192000 samples at 48 kHz.
	CHECK(event.at("end") == 48000 + 192000);
	CHECK(event.at("positionSamples") == 48000);
	CHECK(event.at("endSamples") == 48000 + 192000);
	CHECK(eventNames(listener) == std::vector<std::string>{"track.added", "videoEvent.added", "history.changed"});

	// media without a video stream is refused, as is an offset beyond the video's frames.
	const auto wav = dir.path() / "sound.wav";
	test::writeWav(wav, test::Audio{{}, 2, 48000});
	const ObjectId noVideo = idOf(run(client, "media.add", {{"path", wav.u8string()}}).at("media"));
	CHECK_THAT(
		reject(client, "videoEvent.add", {{"media", noVideo}, {"track", track}}), ContainsSubstring("no video stream"));
	CHECK_THAT(reject(client, "videoEvent.add", {{"media", media}, {"track", track}, {"offset", 100}}),
		ContainsSubstring("offset must be 0 to 99"));

	// Move, trim and offset.
	run(client, "videoEvent.set", {{"event", event.at("id")}, {"position", 96000}}); // keeps its length
	Json moved = run(client, "videoEvent.set", {{"event", event.at("id")}}).at("event");
	CHECK(moved.at("position") == 96000);
	CHECK(moved.at("end") == 96000 + 192000);
	run(client, "videoEvent.set", {{"event", event.at("id")}, {"end", 96000 + 48000}, {"offset", 10}});
	moved = run(client, "videoEvent.list", {{"track", track}}).at("events").at(0);
	CHECK(moved.at("end") == 96000 + 48000);
	CHECK(moved.at("offset") == 10);
	CHECK_THAT(reject(client, "videoEvent.set", {{"event", event.at("id")}, {"end", 96000}}),
		ContainsSubstring("at least one sample"));

	// A locked event or track refuses every change but unlocking.
	run(client, "videoEvent.set", {{"event", event.at("id")}, {"lock", true}});
	CHECK_THAT(
		reject(client, "videoEvent.set", {{"event", event.at("id")}, {"position", 0}}), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "videoEvent.remove", {{"event", event.at("id")}}), ContainsSubstring("locked"));
	run(client, "videoEvent.set", {{"event", event.at("id")}, {"lock", false}});
	run(client, "track.set", {{"track", track}, {"lock", true}});
	CHECK_THAT(reject(client, "videoEvent.add", {{"media", media}, {"track", track}}), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "videoEvent.remove", {{"event", event.at("id")}}), ContainsSubstring("locked"));
	run(client, "track.set", {{"track", track}, {"lock", false}});
	run(client, "videoEvent.remove", {{"event", event.at("id")}});
	CHECK(run(client, "videoEvent.list", {{"track", track}}).at("events").empty());
	eventNames(listener);
}

TEST_CASE("the lower unmuted video track plays, and video.frameAt maps a position to the video's frame", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	writeFile(avi, makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const auto mp4 = dir.path() / "pulldown.mp4";
	writeFile(mp4, makeMp4(640, 480, 30000, 1001, 3000)); // 29.97 fps
	const ObjectId pulldown = idOf(
		run(client, "media.add", {{"path", mp4.u8string()}, {"sampleRate", 48000}, {"channels", 2}, {"length", 48000}})
			.at("media"));

	const ObjectId upper = addVideoTrack(client);
	const ObjectId lower = addVideoTrack(client);
	run(client, "videoEvent.add", {{"media", media}, {"track", upper}, {"position", 0}});
	const Json lowerEvent =
		run(client, "videoEvent.add", {{"media", media}, {"track", lower}, {"position", 48000}}).at("event");

	// The lower track plays; muting it plays the upper one.
	CHECK(run(client, "video.list").at("playing") == lower);
	run(client, "track.set", {{"track", lower}, {"mute", true}});
	CHECK(run(client, "video.list").at("playing") == upper);
	run(client, "track.set", {{"track", lower}, {"mute", false}});
	CHECK(run(client, "video.list").at("playing") == lower);
	const Json tracks = run(client, "video.list").at("tracks");
	CHECK(tracks == Json::array({upper, lower}));

	// Frame at a position: the lower track's event starts at 48000 (1 s); 0.5 s into it is frame 12 at 25 fps.
	Json frame = run(client, "video.frameAt", {{"position", 48000 + 24000}});
	CHECK(frame.at("track") == lower);
	CHECK(frame.at("event") == lowerEvent.at("id"));
	CHECK(frame.at("frame") == 12);
	CHECK(frame.at("framesPerSecond") == 25.0);
	CHECK(frame.at("frameRate") == "25");
	CHECK(frame.at("timecode") == "00:00:00:12");
	CHECK(run(client, "video.frameAt", {{"position", 48000}}).at("frame") == 0);
	// Before the lower track's event starts, the upper track's event (at 0) plays; past both events' end nothing does.
	CHECK(run(client, "video.frameAt", {{"position", 47999}}).at("track") == upper);
	CHECK(run(client, "video.frameAt", {{"position", 48000 + 192000}}).at("event").is_null());
	// The cursor is the default position.
	run(client, "transport.locate", {{"position", 48000 + 48000}});
	CHECK(run(client, "video.frameAt").at("frame") == 25);

	// A 29.97 fps video counts its frames at the pull-down rate: one second in is frame 29, labeled 29.97.
	run(client, "videoEvent.add", {{"media", pulldown}, {"track", upper}, {"position", 0}, {"offset", 5}});
	frame = run(client, "video.frameAt", {{"position", 96000}}); // 2 s into the upper track's event... lower plays
	CHECK(frame.at("track") == lower);                           // the lower track's event covers it
	// On the upper track (lower muted): 2 s at 29.97 fps is frame 59, plus the offset 5.
	run(client, "track.set", {{"track", lower}, {"mute", true}});
	frame = run(client, "video.frameAt", {{"position", 96000}});
	CHECK(frame.at("track") == upper);
	CHECK(frame.at("frame") == 5 + 59);
	CHECK(frame.at("frameRate") == "29.97");
	CHECK(frame.at("timecode") == "00:00:02:04");
}

TEST_CASE("video.adoptFrameRate sets the project's frame rate to a video file's", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const test::TempDir dir;
	CHECK(run(client, "project.get").at("frameRate") == "25");
	// No video event yet: refused.
	CHECK_THAT(reject(client, "video.adoptFrameRate"), ContainsSubstring("no video event"));

	const auto mp4 = dir.path() / "pulldown.mp4";
	writeFile(mp4, makeMp4(640, 480, 30000, 1001, 3000));
	const ObjectId media = idOf(
		run(client, "media.add", {{"path", mp4.u8string()}, {"sampleRate", 48000}, {"channels", 2}, {"length", 48000}})
			.at("media"));
	const ObjectId track = addVideoTrack(client);
	run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}});

	// Without media, the first video event's file gives the rate.
	eventNames(listener); // drain the setup's events
	CHECK(run(client, "video.adoptFrameRate").at("frameRate") == "29.97");
	CHECK(run(client, "project.get").at("frameRate") == "29.97");
	CHECK(eventNames(listener) == std::vector<std::string>{"project.changed", "snap.changed", "history.changed"});

	// A rate none of the supported ones follows is refused.
	const auto odd = dir.path() / "odd.mp4";
	writeFile(odd, makeMp4(640, 480, 1000, 50, 100)); // 20 fps
	const ObjectId oddMedia = idOf(
		run(client, "media.add", {{"path", odd.u8string()}, {"sampleRate", 48000}, {"channels", 2}, {"length", 48000}})
			.at("media"));
	CHECK_THAT(
		reject(client, "video.adoptFrameRate", {{"media", oddMedia}}), ContainsSubstring("none of the supported"));
	eventNames(listener);
}

TEST_CASE("removing a video track removes its events, and empty tracks include video tracks", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	writeFile(avi, makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const ObjectId track = addVideoTrack(client);
	run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}});
	CHECK(run(client, "videoEvent.list").at("events").size() == 1);
	run(client, "track.remove", {{"track", track}});
	CHECK(run(client, "videoEvent.list").at("events").empty());
	CHECK(run(client, "video.list").at("tracks").empty());
	// An empty video track goes with track.removeEmpty.
	const ObjectId empty = addVideoTrack(client);
	const Json gone = run(client, "track.removeEmpty");
	CHECK(gone.at("tracks") == Json::array({empty}));
}

TEST_CASE("video output and player settings are user settings with engine commands", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	eventNames(listener);

	Json settings = run(client, "video.get");
	CHECK(settings.at("outputDevice") == "onscreen");
	CHECK(settings.at("offsetMs") == 0.0);
	CHECK(settings.at("colorSpace") == "auto");
	CHECK(settings.at("filesColorSpace") == "auto");
	CHECK(settings.at("showTimecode") == false);
	CHECK(settings.at("timecodePosition") == "bottomRight");
	CHECK(settings.at("playerSize") == "actual");
	CHECK(settings.at("playerAspect") == "internal");

	run(client, "video.set",
		{{"offsetMs", 12.5}, {"playerSize", "double"}, {"showTimecode", true}, {"timecodePosition", "topLeft"},
			{"colorSpace", "p3d65"}});
	settings = run(client, "video.get");
	CHECK(settings.at("offsetMs") == 12.5);
	CHECK(settings.at("playerSize") == "double");
	CHECK(settings.at("showTimecode") == true);
	CHECK(settings.at("timecodePosition") == "topLeft");
	CHECK(settings.at("colorSpace") == "p3d65");
	CHECK(settings.at("playerAspect") == "internal"); // not given: stays
	CHECK(eventNames(listener) == std::vector<std::string>{"video.changed", "settings.changed"});

	// The generic settings commands see them too.
	CHECK(run(client, "settings.get", {{"key", "video.settings"}}).at("value").at("playerSize") == "double");
	CHECK_THAT(reject(client, "video.set", {{"playerSize", "huge"}}), ContainsSubstring("playerSize"));
	CHECK_THAT(reject(client, "video.set", {{"offsetMs", 20000}}), ContainsSubstring("offsetMs"));
	// The same values again change nothing and emit nothing.
	run(client, "video.set", {{"playerSize", "double"}});
	CHECK(eventNames(listener).empty());
}

TEST_CASE("transport.toggle and transport.set switch Video Follows Editing", "[unit]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "transport.get").at("videoFollowsEditing") == false);
	run(client, "transport.toggle", {{"setting", "videoFollowsEditing"}});
	CHECK(run(client, "transport.get").at("videoFollowsEditing") == true);
	run(client, "transport.set", {{"videoFollowsEditing", false}});
	CHECK(run(client, "transport.get").at("videoFollowsEditing") == false);
	CHECK_THAT(reject(client, "transport.toggle", {{"setting", "video"}}), ContainsSubstring("setting"));
}

TEST_CASE("a project with video tracks, events and media video saves and loads", "[integration]")
{
	const test::TempDir dir;
	ObjectId track = 0;
	ObjectId event = 0;
	ObjectId media = 0;
	{
		Engine engine;
		Client client(engine);
		const auto avi = dir.path() / "clip.avi";
		writeFile(avi, makeAvi(320, 240, 1, 25, 100));
		media = addMovie(client, avi);
		track = addVideoTrack(client);
		run(client, "track.set", {{"track", track}, {"showFrameNumbers", true}, {"name", "Film"}});
		event =
			idOf(run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 48000}, {"offset", 3}})
					.at("event"));
		const fs::path file = dir.path() / "Song.dawproject";
		run(client, "project.save", {{"path", file.u8string()}});
	}
	{
		Engine engine;
		Client client(engine);
		run(client, "project.load", {{"path", (dir.path() / "Song.dawproject").u8string()}});
		const Json project = run(client, "project.get");
		CHECK(project.at("tracks").at(0).at("type") == "video");
		CHECK(project.at("tracks").at(0).at("name") == "Film");
		CHECK(project.at("tracks").at(0).at("showFrameNumbers") == true);
		CHECK(project.at("tracks").at(0).at("showThumbnails") == true);
		const Json events = run(client, "videoEvent.list").at("events");
		REQUIRE(events.size() == 1);
		CHECK(events.at(0).at("id") == event);
		CHECK(events.at(0).at("track") == track);
		CHECK(events.at(0).at("media") == media);
		CHECK(events.at(0).at("position") == 48000);
		CHECK(events.at(0).at("offset") == 3);
		const Json mediaJson = mediaJsonOf(client, media);
		REQUIRE(mediaJson.contains("video"));
		CHECK(mediaJson.at("video").at("width") == 320);
		CHECK(mediaJson.at("video").at("frames") == 100);
		// And the frame mapping still works after loading.
		CHECK(run(client, "video.frameAt", {{"position", 48000 + 24000}}).at("frame") == 3 + 12);
	}
}
