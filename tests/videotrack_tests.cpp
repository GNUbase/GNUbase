// SPDX-License-Identifier: GPL-3.0-or-later
// Video tracks, their video events and the playback mapping (#198, reference manual pp. 166, 1526-1542), the video
// stream headers read from movie files, and the video output and player settings. Decoding video files needs a codec
// library GNUbase doesn't have yet, so these test the model, the commands and the frame mapping, not pictures.
#include "engine/audiofile/videoinfo.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/time/timecode.h"
#include "testutils/heldjob.h"
#include "testutils/moviefiles.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <filesystem>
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
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100)); // 25 fps, 100 frames
	const auto video = detail::readVideoStream(avi.u8string());
	REQUIRE(video.has_value());
	const VideoStream stream = video.value_or(VideoStream{});
	CHECK(stream.width == 320);
	CHECK(stream.height == 240);
	CHECK(stream.frames == 100);
	CHECK(stream.framesPerSecond == 25.0);

	const auto pulldown = dir.path() / "pulldown.avi";
	test::writeBytes(pulldown, test::makeAvi(1920, 1080, 1001, 30000, 5994)); // 29.97 fps
	const auto slow = detail::readVideoStream(pulldown.u8string());
	REQUIRE(slow.has_value());
	const VideoStream pull = slow.value_or(VideoStream{});
	CHECK(pull.width == 1920);
	CHECK(pull.frames == 5994);
	CHECK_THAT(pull.framesPerSecond, WithinAbs(30000.0 / 1001.0, 1e-9));

	const auto mp4 = dir.path() / "clip.mp4";
	test::writeBytes(mp4, test::makeMp4(1280, 720, 1000, 40, 250)); // 25 fps at a 1000 tick scale
	const auto mp4Video = detail::readVideoStream(mp4.u8string());
	REQUIRE(mp4Video.has_value());
	const VideoStream mp4Stream = mp4Video.value_or(VideoStream{});
	CHECK(mp4Stream.width == 1280);
	CHECK(mp4Stream.height == 720);
	CHECK(mp4Stream.frames == 250);
	CHECK(mp4Stream.framesPerSecond == 25.0);

	const auto mp4Pulldown = dir.path() / "pulldown.mp4";
	test::writeBytes(mp4Pulldown, test::makeMp4(640, 480, 30000, 1001, 3000)); // 29.97 fps
	const auto mp4Slow = detail::readVideoStream(mp4Pulldown.u8string());
	REQUIRE(mp4Slow.has_value());
	CHECK_THAT(mp4Slow.value_or(VideoStream{}).framesPerSecond, WithinAbs(30000.0 / 1001.0, 1e-9));

	// A WAV file has no video stream.
	const auto wav = dir.path() / "sound.wav";
	test::writeWav(wav, test::Audio{{}, 2, 48000});
	CHECK(!detail::readVideoStream(wav.u8string()).has_value());
}

TEST_CASE("readVideoStream takes the frame rate from all frame durations and flags a variable rate", "[unit]")
{
	const test::TempDir dir;
	// At a 1000 tick scale, 30 fps frames last 33 or 34 ticks: the whole run is 30 fps, not the first frame's 30.30.
	const auto rounded = dir.path() / "rounded.mp4";
	test::writeBytes(rounded, test::makeMp4Runs(1280, 720, 1000, {{20, 33}, {10, 34}}));
	const auto roundedVideo = detail::readVideoStream(rounded.u8string());
	REQUIRE(roundedVideo.has_value());
	CHECK(roundedVideo.value_or(VideoStream{}).frames == 30);
	CHECK_THAT(roundedVideo.value_or(VideoStream{}).framesPerSecond, WithinAbs(30.0, 1e-9));
	CHECK(!roundedVideo.value_or(VideoStream{}).variableFrameRate);

	// Frame durations 25 and 50 ticks average 30 fps too, but the rate is variable.
	const auto variable = dir.path() / "variable.mp4";
	test::writeBytes(variable, test::makeMp4Runs(1280, 720, 1000, {{20, 25}, {10, 50}}));
	const auto variableVideo = detail::readVideoStream(variable.u8string());
	REQUIRE(variableVideo.has_value());
	CHECK(variableVideo.value_or(VideoStream{}).frames == 30);
	CHECK_THAT(variableVideo.value_or(VideoStream{}).framesPerSecond, WithinAbs(30.0, 1e-9));
	CHECK(variableVideo.value_or(VideoStream{}).variableFrameRate);
}

TEST_CASE("a project has at most two video tracks, without a channel", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);

	const ObjectId first = addVideoTrack(client);
	const Json addedAll = run(client, "track.add", {{"type", "video"}});
	const Json& added = addedAll.at("track");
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
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100)); // 4 s at 25 fps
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
	const Json& event = added.at("event");
	const ObjectId track = event.at("track").get<ObjectId>();
	CHECK(run(client, "project.get").at("tracks").at(0).at("type") == "video");
	CHECK(event.at("position") == 48000); // linear track: samples
	// The whole video from the event's start: 100 frames at 25 fps is 4 s, 192000 samples at 48 kHz.
	CHECK(event.at("end") == 48000 + 192000);
	CHECK(event.at("positionSamples") == 48000);
	CHECK(event.at("endSamples") == 48000 + 192000);
	CHECK(eventNames(listener) == std::vector<std::string>{"track.added", "videoEvent.added", "history.changed"});

	// Setting nothing keeps the event, emits nothing and adds no undo step.
	CHECK(run(client, "videoEvent.set", {{"event", event.at("id")}}).at("event").at("position") == 48000);
	CHECK(eventNames(listener).empty());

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

	// A media file a video event plays can't be removed.
	CHECK_THAT(reject(client, "media.remove", {{"media", media}}), ContainsSubstring("used by video event"));

	// A locked event or track refuses every change but unlocking.
	run(client, "videoEvent.set", {{"event", event.at("id")}, {"lock", true}});
	CHECK_THAT(
		reject(client, "videoEvent.set", {{"event", event.at("id")}, {"position", 0}}), ContainsSubstring("locked"));
	CHECK_THAT(
		reject(client, "videoEvent.set", {{"event", event.at("id")}, {"lock", true}}), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "videoEvent.remove", {{"event", event.at("id")}}), ContainsSubstring("locked"));
	run(client, "videoEvent.set", {{"event", event.at("id")}, {"lock", false}});
	run(client, "track.set", {{"track", track}, {"lock", true}});
	CHECK_THAT(reject(client, "videoEvent.add", {{"media", media}, {"track", track}}), ContainsSubstring("locked"));
	CHECK_THAT(
		reject(client, "videoEvent.set", {{"event", event.at("id")}, {"lock", true}}), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "videoEvent.remove", {{"event", event.at("id")}}), ContainsSubstring("locked"));
	run(client, "track.set", {{"track", track}, {"lock", false}});
	run(client, "videoEvent.remove", {{"event", event.at("id")}});
	CHECK(run(client, "videoEvent.list", {{"track", track}}).at("events").empty());
	eventNames(listener);
}

TEST_CASE("video events undo and redo", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const ObjectId track = addVideoTrack(client);
	const ObjectId event =
		idOf(run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 48000}, {"end", 96000}})
				.at("event"));
	run(client, "videoEvent.set", {{"event", event}, {"offset", 5}});
	run(client, "videoEvent.remove", {{"event", event}});
	CHECK(run(client, "videoEvent.list").at("events").empty());

	run(client, "history.undo"); // the removal
	Json events = run(client, "videoEvent.list").at("events");
	REQUIRE(events.size() == 1);
	CHECK(events.at(0).at("position") == 48000);
	CHECK(events.at(0).at("offset") == 5);
	run(client, "history.undo"); // the offset
	CHECK(run(client, "videoEvent.list").at("events").at(0).at("offset") == 0);
	run(client, "history.undo"); // the event
	CHECK(run(client, "videoEvent.list").at("events").empty());
	run(client, "history.undo"); // the track
	CHECK(run(client, "video.list").at("tracks").empty());

	for (int step = 0; step < 3; ++step)
		run(client, "history.redo");
	events = run(client, "videoEvent.list").at("events");
	REQUIRE(events.size() == 1);
	CHECK(events.at(0).at("id") == event);
	CHECK(events.at(0).at("position") == 48000);
	CHECK(events.at(0).at("offset") == 5);
}

TEST_CASE("video events move between video tracks and duplicate with their track", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const ObjectId upper = addVideoTrack(client);
	const Json added = run(client, "videoEvent.add",
		{{"media", media}, {"track", upper}, {"position", 48000}, {"end", 96000}, {"offset", 7}})
						   .at("event");
	const ObjectId eventId = idOf(added);

	// Duplicating the track copies its video event with a new id.
	const Json copy = run(client, "track.duplicate", {{"track", upper}}).at("track");
	const ObjectId lower = idOf(copy);
	CHECK(lower != upper);
	CHECK(copy.at("type") == "video");
	const Json copied = run(client, "videoEvent.list", {{"track", lower}}).at("events");
	REQUIRE(copied.size() == 1);
	CHECK(copied.at(0).at("id") != eventId);
	CHECK(copied.at(0).at("track") == lower);
	CHECK(copied.at(0).at("position") == 48000);
	CHECK(copied.at(0).at("end") == 96000);
	CHECK(copied.at(0).at("media") == media);
	CHECK(copied.at(0).at("offset") == 7);

	// Moving the event to the other video track keeps its position and offset.
	const Json moved = run(client, "videoEvent.set", {{"event", eventId}, {"track", lower}}).at("event");
	CHECK(moved.at("track") == lower);
	CHECK(moved.at("positionSamples") == 48000);
	CHECK(moved.at("endSamples") == 96000);
	CHECK(moved.at("offset") == 7);
	CHECK(run(client, "videoEvent.list", {{"track", upper}}).at("events").empty());
	CHECK(run(client, "video.list").at("tracks") == Json::array({upper, lower}));

	// With two video tracks, duplicating one more is refused.
	CHECK_THAT(reject(client, "track.duplicate", {{"track", lower}}), ContainsSubstring("at most 2 video tracks"));
}

TEST_CASE("the lower unmuted video track plays, and video.frameAt maps a position to the video's frame", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const auto mp4 = dir.path() / "pulldown.mp4";
	test::writeBytes(mp4, test::makeMp4(640, 480, 30000, 1001, 3000)); // 29.97 fps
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
	// Before the lower track's event starts it has a gap: its track plays, so no frame does; past both events' end
	// nothing does either.
	const Json gap = run(client, "video.frameAt", {{"position", 47999}});
	CHECK(gap.at("track").is_null());
	CHECK(gap.at("event").is_null());
	CHECK(gap.at("frame").is_null());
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

TEST_CASE("a video track in a muted folder does not play", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const ObjectId upper = addVideoTrack(client);
	const ObjectId lower = addVideoTrack(client);
	run(client, "videoEvent.add", {{"media", media}, {"track", upper}, {"position", 0}});
	run(client, "videoEvent.add", {{"media", media}, {"track", lower}, {"position", 0}});
	const ObjectId outer = idOf(run(client, "track.add", {{"type", "folder"}}).at("track"));
	const ObjectId inner = idOf(run(client, "track.add", {{"type", "folder"}}).at("track"));
	run(client, "track.move", {{"track", inner}, {"parent", outer}, {"index", 0}});
	run(client, "track.move", {{"track", lower}, {"parent", inner}, {"index", 0}});

	CHECK(run(client, "video.list").at("playing") == lower);
	CHECK(run(client, "video.frameAt", {{"position", 0}}).at("track") == lower);
	// A muted folder around a video track silences it as its own Mute button would, innermost or outermost.
	run(client, "track.set", {{"track", outer}, {"mute", true}});
	CHECK(run(client, "video.list").at("playing") == upper);
	CHECK(run(client, "video.frameAt", {{"position", 0}}).at("track") == upper);
	run(client, "track.set", {{"track", outer}, {"mute", false}});
	run(client, "track.set", {{"track", inner}, {"mute", true}});
	CHECK(run(client, "video.list").at("playing") == upper);
	run(client, "track.set", {{"track", inner}, {"mute", false}});
	CHECK(run(client, "video.list").at("playing") == lower);
	CHECK(run(client, "video.frameAt", {{"position", 0}}).at("track") == lower);
}

TEST_CASE("media.add accepts a movie with no audio stream, and frameAt uses the video's own rate", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto mp4 = dir.path() / "silent.mp4";
	test::writeBytes(mp4, test::makeMp4(640, 480, 1000, 50, 100)); // 20 fps, 100 frames, 5 s
	const Json added = run(client, "media.add", {{"path", mp4.u8string()}}).at("media");
	const ObjectId media = idOf(added);
	CHECK(added.at("sampleRate") == 48000.0); // the project's
	CHECK(added.at("channels") == 0);
	CHECK(added.at("length") == 0);
	CHECK(added.at("video").at("frames") == 100);
	CHECK(added.at("video").at("framesPerSecond") == 20.0);

	const ObjectId track = addVideoTrack(client);
	const Json event = run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}}).at("event");
	// The whole 100 frames: 5 s at 48000 Hz.
	CHECK(event.at("endSamples") == 240000);

	// One second into a 20 fps video in a 25 fps project is frame 20, labeled at the project's 25 fps.
	Json frame = run(client, "video.frameAt", {{"position", 48000}});
	CHECK(frame.at("frame") == 20);
	CHECK(frame.at("framesPerSecond") == 20.0);
	CHECK(frame.at("frameRate") == "25");
	CHECK(frame.at("timecode") == "00:00:00:20");
	CHECK(run(client, "video.frameAt", {{"position", 239952}}).at("frame") == 99);

	// An event longer than its video returns no frame past the video's last frame.
	run(client, "videoEvent.set", {{"event", event.at("id")}, {"end", 288000}});
	const Json past = run(client, "video.frameAt", {{"position", 240000}});
	CHECK(past.at("track").is_null());
	CHECK(past.at("event").is_null());
	CHECK(past.at("frame").is_null());
	CHECK(past.at("framesPerSecond").is_null());
	CHECK(past.at("frameRate").is_null());
	CHECK(past.at("timecode").is_null());

	// offset starts the event later into the video: the default end is the rest of the video from offset.
	const Json offsetEvent =
		run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 48000}, {"offset", 10}})
			.at("event");
	CHECK(offsetEvent.at("endSamples") == 48000 + (90 * 48000 / 20));
	frame = run(client, "video.frameAt", {{"position", 48000 + 48000}});
	CHECK(frame.at("frame") == 10 + 20);
	// Past the video's last frame inside that event there is no frame either.
	run(client, "videoEvent.set", {{"event", offsetEvent.at("id")}, {"end", 48000 + 300000}});
	CHECK(run(client, "video.frameAt", {{"position", 48000 + 240000}}).at("frame").is_null());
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
	test::writeBytes(mp4, test::makeMp4(640, 480, 30000, 1001, 3000));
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
	test::writeBytes(odd, test::makeMp4(640, 480, 1000, 50, 100)); // 20 fps
	const ObjectId oddMedia = idOf(
		run(client, "media.add", {{"path", odd.u8string()}, {"sampleRate", 48000}, {"channels", 2}, {"length", 48000}})
			.at("media"));
	CHECK_THAT(
		reject(client, "video.adoptFrameRate", {{"media", oddMedia}}), ContainsSubstring("none of the supported"));

	// A 30 fps file whose frame durations round to 33 and 34 ticks is 30 fps, not the first frame's rate.
	const auto rounded = dir.path() / "rounded.mp4";
	test::writeBytes(rounded, test::makeMp4Runs(640, 480, 1000, {{20, 33}, {10, 34}}));
	const ObjectId roundedMedia = idOf(run(client, "media.add", {{"path", rounded.u8string()}}).at("media"));
	CHECK(run(client, "video.adoptFrameRate", {{"media", roundedMedia}}).at("frameRate") == "30");

	// A variable frame rate is refused even when its average is a supported one.
	const auto variable = dir.path() / "variable.mp4";
	test::writeBytes(variable, test::makeMp4Runs(640, 480, 1000, {{20, 25}, {10, 50}}));
	const ObjectId variableMedia = idOf(run(client, "media.add", {{"path", variable.u8string()}}).at("media"));
	CHECK_THAT(
		reject(client, "video.adoptFrameRate", {{"media", variableMedia}}), ContainsSubstring("variable frame rate"));
	eventNames(listener);
}

TEST_CASE("removing a video track removes its events, and empty tracks include video tracks", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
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

TEST_CASE("several video outputs keep their display, size, full screen and offset in the video settings", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	eventNames(listener);

	CHECK(run(client, "video.get").at("outputs") == Json::array());
	const Json first =
		run(client, "video.output.add", {{"display", "Left"}, {"width", 1280}, {"height", 720}, {"offsetMs", -5.5}})
			.at("output");
	const ObjectId firstId = idOf(first);
	CHECK(firstId != 0);
	CHECK(first.at("display") == "Left");
	CHECK(first.at("width") == 1280);
	CHECK(first.at("height") == 720);
	CHECK(first.at("fullscreen") == false);
	CHECK(first.at("offsetMs") == -5.5);
	const ObjectId secondId = idOf(run(client, "video.output.add",
		{{"display", "Right"}, {"width", 3840}, {"height", 2160}, {"fullscreen", true}, {"offsetMs", 40.0}})
			.at("output"));
	CHECK(secondId != firstId);
	CHECK(eventNames(listener) ==
		std::vector<std::string>{"video.changed", "settings.changed", "video.changed", "settings.changed"});

	Json settings = run(client, "video.get");
	REQUIRE(settings.at("outputs").size() == 2);
	CHECK(settings.at("outputs").at(0).at("id") == firstId);
	CHECK(settings.at("outputs").at(1).at("display") == "Right");
	CHECK(settings.at("outputs").at(1).at("fullscreen") == true);
	CHECK(run(client, "settings.get", {{"key", "video.settings"}}).at("value").at("outputs").size() == 2);

	// A change of one output leaves the other as it is, and the same values again change nothing.
	run(client, "video.output.set",
		{{"output", firstId}, {"width", 1920}, {"height", 1080}, {"fullscreen", true}, {"offsetMs", 12.5}});
	CHECK(eventNames(listener) == std::vector<std::string>{"video.changed", "settings.changed"});
	settings = run(client, "video.get");
	CHECK(settings.at("outputs").at(0).at("width") == 1920);
	CHECK(settings.at("outputs").at(0).at("height") == 1080);
	CHECK(settings.at("outputs").at(0).at("fullscreen") == true);
	CHECK(settings.at("outputs").at(0).at("offsetMs") == 12.5);
	CHECK(settings.at("outputs").at(1).at("width") == 3840);
	run(client, "video.output.set", {{"output", firstId}, {"width", 1920}, {"offsetMs", 12.5}});
	CHECK(eventNames(listener).empty());

	CHECK_THAT(reject(client, "video.output.add", {{"display", "Left"}, {"width", 0}, {"height", 720}}),
		ContainsSubstring("width"));
	CHECK_THAT(reject(client, "video.output.add", {{"display", ""}, {"width", 640}, {"height", 360}}),
		ContainsSubstring("display"));
	CHECK_THAT(
		reject(client, "video.output.set", {{"output", firstId}, {"offsetMs", 20000}}), ContainsSubstring("offsetMs"));
	CHECK_THAT(reject(client, "video.output.set", {{"output", 999}, {"fullscreen", false}}), ContainsSubstring("999"));

	run(client, "video.output.remove", {{"output", secondId}});
	settings = run(client, "video.get");
	REQUIRE(settings.at("outputs").size() == 1);
	CHECK(settings.at("outputs").at(0).at("id") == firstId);
	CHECK(eventNames(listener) == std::vector<std::string>{"video.changed", "settings.changed"});
}

TEST_CASE("several video outputs show the same frame at a position, each with its own offset", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const ObjectId track = addVideoTrack(client);
	run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}});
	run(client, "video.setDisplays", {{"displays", {"Left", "Right"}}});
	const ObjectId left =
		idOf(run(client, "video.output.add", {{"display", "Left"}, {"width", 1280}, {"height", 720}}).at("output"));
	const ObjectId right =
		idOf(run(client, "video.output.add", {{"display", "Right"}, {"width", 1280}, {"height", 720}}).at("output"));

	// At 10 frames in (25 fps at 48 kHz), both outputs show frame 10.
	Json shown = run(client, "video.output.list", {{"position", 19200}});
	REQUIRE(shown.at("outputs").size() == 2);
	for (const Json& output : shown.at("outputs"))
	{
		CHECK(output.at("connected") == true);
		CHECK(output.at("fallback") == false);
		CHECK(output.at("frame") == 10);
		CHECK(output.at("timecode") == "00:00:00:10");
	}

	// The right output delivers its picture 40 ms earlier: 40 ms at 48 kHz is 1920 samples, one frame here.
	run(client, "video.output.set", {{"output", right}, {"offsetMs", 40.0}});
	shown = run(client, "video.output.list", {{"position", 19200}});
	REQUIRE(shown.at("outputs").size() == 2);
	CHECK(shown.at("outputs").at(0).at("id") == left);
	CHECK(shown.at("outputs").at(0).at("frame") == 10);
	CHECK(shown.at("outputs").at(1).at("id") == right);
	CHECK(shown.at("outputs").at(1).at("frame") == 11);
	CHECK(shown.at("outputs").at(1).at("timecode") == "00:00:00:11");

	// Past the video's last frame there is none, but the outputs still list.
	shown = run(client, "video.output.list", {{"position", 100000000}});
	CHECK(shown.at("outputs").at(0).at("frame").is_null());
}

TEST_CASE("a video output on a monitor that is gone falls back to the video window", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	run(client, "video.setDisplays", {{"displays", {"Left", "Right"}}});
	CHECK(eventNames(listener) == std::vector<std::string>{"video.displaysChanged"});
	const ObjectId output =
		idOf(run(client, "video.output.add", {{"display", "Right"}, {"width", 1280}, {"height", 720}}).at("output"));
	eventNames(listener);
	Json shown = run(client, "video.output.list");
	REQUIRE(shown.at("outputs").size() == 1);
	CHECK(shown.at("outputs").at(0).at("connected") == true);
	CHECK(shown.at("outputs").at(0).at("fallback") == false);

	// Unplugging the monitor moves the output to the video window and keeps its settings, without an error.
	run(client, "video.setDisplays", {{"displays", {"Left"}}});
	CHECK(eventNames(listener) == std::vector<std::string>{"video.displaysChanged"});
	shown = run(client, "video.output.list");
	REQUIRE(shown.at("outputs").size() == 1);
	CHECK(shown.at("outputs").at(0).at("id") == output);
	CHECK(shown.at("outputs").at(0).at("display") == "Right");
	CHECK(shown.at("outputs").at(0).at("connected") == false);
	CHECK(shown.at("outputs").at(0).at("fallback") == true);
	CHECK(run(client, "video.get").at("outputs").at(0).at("display") == "Right");

	// Plugging it back in returns the output to it; the same list again changes nothing.
	run(client, "video.setDisplays", {{"displays", {"Left", "Right"}}});
	eventNames(listener);
	shown = run(client, "video.output.list");
	CHECK(shown.at("outputs").at(0).at("connected") == true);
	CHECK(shown.at("outputs").at(0).at("fallback") == false);
	run(client, "video.setDisplays", {{"displays", {"Left", "Right"}}});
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
		test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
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
		CHECK(events.at(0).at("endSamples") == 48000 + ((100 - 3) * 1920));
		CHECK(events.at(0).at("offset") == 3);
		const Json mediaJson = mediaJsonOf(client, media);
		REQUIRE(mediaJson.contains("video"));
		CHECK(mediaJson.at("video").at("width") == 320);
		CHECK(mediaJson.at("video").at("frames") == 100);
		// And the frame mapping still works after loading.
		CHECK(run(client, "video.frameAt", {{"position", 48000 + 24000}}).at("frame") == 3 + 12);
	}
}

TEST_CASE("media.relink refuses a video too short for a video event and the project still opens", "[integration]")
{
	const test::TempDir dir;
	const fs::path song = dir.path() / "Song.dawproject";
	const auto longAvi = dir.path() / "long.avi";
	const auto shortAvi = dir.path() / "short.avi";
	test::writeBytes(longAvi, test::makeAvi(320, 240, 1, 25, 100));
	test::writeBytes(shortAvi, test::makeAvi(320, 240, 1, 25, 40));
	const ObjectId media = [&]
	{
		Engine engine;
		Client client(engine);
		const ObjectId added = addMovie(client, longAvi);
		const ObjectId track = addVideoTrack(client);
		run(client, "videoEvent.add", {{"media", added}, {"track", track}, {"position", 0}, {"offset", 50}});
		// Without length the too-short video is refused, and the media file keeps its old file.
		CHECK_THAT(reject(client, "media.relink", {{"files", {{{"media", added}, {"path", shortAvi.u8string()}}}}}),
			ContainsSubstring("frames, too few for video event"));
		// With length, as media.locate sends it, the entry is skipped instead, as for a file without a video.
		const Json skipped = run(client, "media.relink",
			{{"files", {{{"media", added}, {"path", shortAvi.u8string()}, {"length", 48000}}}}});
		CHECK(skipped.at("relinked").empty());
		CHECK(skipped.at("skipped") == Json::array({added}));
		run(client, "project.save", {{"path", song.u8string()}});
		return added;
	}();
	CHECK(fs::exists(song));

	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", song.u8string()}});
	const Json events = run(client, "videoEvent.list").at("events");
	REQUIRE(events.size() == 1);
	CHECK(events.at(0).at("offset") == 50);
	const Json loaded = mediaJsonOf(client, media);
	CHECK(fs::u8path(loaded.at("path").get<std::string>()).filename() == "long.avi");
	CHECK(loaded.at("video").at("frames") == 100);
	CHECK(run(client, "video.frameAt", {{"position", 48000}}).at("frame") == 50 + 25);
}

TEST_CASE("media.conform leaves out files that a video event plays", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const fs::path folder = dir.path() / "project";
	const fs::path song = folder / "Song.dawproject";
	fs::create_directories(folder);
	run(client, "project.save", {{"path", song.u8string()}, {"embedMedia", false}});
	const auto avi = dir.path() / "movie.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100, 44100)); // 44.1 kHz audio in a 48 kHz project
	const auto wav = dir.path() / "slow.wav";
	test::writeWav(wav, test::Audio{std::vector<float>(static_cast<size_t>(44100) * 2, 0.25F), 2, 44100});
	const ObjectId movie = idOf(run(client, "media.add", {{"path", avi.u8string()}}).at("media"));
	const ObjectId sound = idOf(run(client, "media.add", {{"path", wav.u8string()}}).at("media"));
	const ObjectId track = addVideoTrack(client);
	run(client, "videoEvent.add", {{"media", movie}, {"track", track}, {"position", 0}});

	const Json started = run(client, "media.conform", {{"media", {movie, sound}}}).at("job");
	const Json finished = test::waitForJob(client, started.at("id").get<uint64_t>());
	REQUIRE(finished.at("state") == "done");
	const Json& result = finished.at("result");
	CHECK(result.at("media") == Json::array({sound}));
	CHECK(result.at("changed").empty());
	// The movie keeps its file and its picture, and its event still plays it.
	const Json movieJson = mediaJsonOf(client, movie);
	CHECK(movieJson.at("path") == avi.u8string());
	CHECK(movieJson.at("sampleRate") == 44100.0);
	CHECK(movieJson.at("video").at("frames") == 100);
	CHECK(run(client, "video.frameAt", {{"position", 48000}}).at("frame") == 25);
}

TEST_CASE("video events in ticks stay at least one sample long through tempo, time base and sample rate changes",
	"[integration]")
{
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const auto savesAndLoads = [&](Client& client, const fs::path& file)
	{
		run(client, "project.save", {{"path", file.u8string()}});
		Engine loadedEngine;
		Client loaded(loadedEngine);
		run(loaded, "project.load", {{"path", file.u8string()}});
		return run(loaded, "videoEvent.list").at("events").size();
	};
	SECTION("tempo")
	{
		Engine engine;
		Client client(engine);
		const ObjectId media = addMovie(client, avi);
		const ObjectId track = idOf(run(client, "track.add", {{"type", "video"}}).at("track")); // musical
		const Json event =
			run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}, {"end", 80}})
				.at("event");
		CHECK(event.at("endSamples") == 1);
		run(client, "project.set", {{"tempo", 999.0}});
		Json listed = run(client, "videoEvent.list", {{"track", track}}).at("events").at(0);
		INFO(listed.dump());
		CHECK(listed.at("endSamples") == listed.at("positionSamples").get<int64_t>() + 1);
		run(client, "track.set", {{"track", track}, {"timeBase", "linear"}});
		listed = run(client, "videoEvent.list", {{"track", track}}).at("events").at(0);
		CHECK(listed.at("endSamples").get<int64_t>() > listed.at("positionSamples").get<int64_t>());
		CHECK(savesAndLoads(client, dir.path() / "tempo.dawproject") == 1);
	}
	SECTION("time base")
	{
		Engine engine;
		Client client(engine);
		run(client, "project.set", {{"tempo", 1.0}});
		const ObjectId media = addMovie(client, avi);
		const ObjectId track = addVideoTrack(client);
		run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 1}, {"end", 2}});
		run(client, "track.set", {{"track", track}, {"timeBase", "musical"}});
		Json listed = run(client, "videoEvent.list", {{"track", track}}).at("events").at(0);
		INFO(listed.dump());
		CHECK(listed.at("endSamples").get<int64_t>() > listed.at("positionSamples").get<int64_t>());
		run(client, "track.set", {{"track", track}, {"timeBase", "linear"}});
		listed = run(client, "videoEvent.list", {{"track", track}}).at("events").at(0);
		CHECK(listed.at("endSamples").get<int64_t>() > listed.at("positionSamples").get<int64_t>());
		CHECK(savesAndLoads(client, dir.path() / "timebase.dawproject") == 1);
	}
	SECTION("sample rate")
	{
		Engine engine;
		Client client(engine);
		const ObjectId media = addMovie(client, avi);
		const ObjectId track = addVideoTrack(client);
		run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 0}, {"end", 1}});
		run(client, "project.set", {{"sampleRate", 16000.0}});
		const Json listed = run(client, "videoEvent.list", {{"track", track}}).at("events").at(0);
		INFO(listed.dump());
		CHECK(listed.at("endSamples") == listed.at("positionSamples").get<int64_t>() + 1);
		CHECK(savesAndLoads(client, dir.path() / "rate.dawproject") == 1);
	}
}
