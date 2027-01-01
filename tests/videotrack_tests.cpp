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

	// Without those of the peak files, which a thread of the engine makes, or fails to for these made-up movies,
	// whenever it gets to it.
	std::vector<std::string> eventNames(Client& client)
	{
		std::vector<std::string> names;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message);
				event != nullptr && event->name.rfind("media.peaks", 0) != 0)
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

	// A video event as videoEvent.list lists it.
	Json eventOf(Client& client, ObjectId event)
	{
		const Json listed = run(client, "videoEvent.list");
		for (const Json& item : listed.at("events"))
			if (item.at("id") == event)
				return item;
		FAIL("no video event " << event);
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
	CHECK(reject(client, "video.adoptFrameRate") == "the project has no video event to take a frame rate from");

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
	CHECK(reject(client, "video.adoptFrameRate", {{"media", oddMedia}}) ==
		"a project can't run at the video's frame rate of 20 fps");

	// A 30 fps file whose frame durations round to 33 and 34 ticks is 30 fps, not the first frame's rate.
	const auto rounded = dir.path() / "rounded.mp4";
	test::writeBytes(rounded, test::makeMp4Runs(640, 480, 1000, {{20, 33}, {10, 34}}));
	const ObjectId roundedMedia = idOf(run(client, "media.add", {{"path", rounded.u8string()}}).at("media"));
	CHECK(run(client, "video.adoptFrameRate", {{"media", roundedMedia}}).at("frameRate") == "30");

	// A variable frame rate is refused even when its average is a supported one.
	const auto variable = dir.path() / "variable.mp4";
	test::writeBytes(variable, test::makeMp4Runs(640, 480, 1000, {{20, 25}, {10, 50}}));
	const ObjectId variableMedia = idOf(run(client, "media.add", {{"path", variable.u8string()}}).at("media"));
	CHECK(reject(client, "video.adoptFrameRate", {{"media", variableMedia}}) ==
		"the video has a variable frame rate, which a project can't follow");
	eventNames(listener);
}

TEST_CASE(
	"video.frameRateFromVideo reports the rate video.adoptFrameRate would set without changing the project", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const test::TempDir dir;
	CHECK(reject(client, "video.frameRateFromVideo") == "the project has no video event to take a frame rate from");

	const auto upperMp4 = dir.path() / "thirty.mp4";
	test::writeBytes(upperMp4, test::makeMp4(640, 480, 30, 1, 300)); // 30 fps
	const ObjectId thirty = idOf(run(client, "media.add", {{"path", upperMp4.u8string()}}).at("media"));
	const auto lowerMp4 = dir.path() / "pulldown.mp4";
	test::writeBytes(lowerMp4, test::makeMp4(640, 480, 30000, 1001, 3000)); // 29.97 fps
	const ObjectId pulldown = idOf(run(client, "media.add", {{"path", lowerMp4.u8string()}}).at("media"));
	const ObjectId upper = addVideoTrack(client);
	const ObjectId lower = addVideoTrack(client);
	run(client, "videoEvent.add", {{"media", pulldown}, {"track", lower}, {"position", 0}});
	run(client, "videoEvent.add", {{"media", thirty}, {"track", upper}, {"position", 0}});
	eventNames(listener);

	// The first video event on the upper track gives the rate; the project keeps its own.
	CHECK(run(client, "video.frameRateFromVideo").at("frameRate") == "30");
	CHECK(run(client, "project.get").at("frameRate") == "25");
	// A given media file gives its own rate.
	CHECK(run(client, "video.frameRateFromVideo", {{"media", pulldown}}).at("frameRate") == "29.97");
	CHECK(run(client, "project.get").at("frameRate") == "25");
	CHECK(eventNames(listener).empty());

	// The same refusals as video.adoptFrameRate: a rate none follows and a variable frame rate.
	const auto odd = dir.path() / "odd.mp4";
	test::writeBytes(odd, test::makeMp4(640, 480, 1000, 50, 100)); // 20 fps
	const ObjectId oddMedia = idOf(run(client, "media.add", {{"path", odd.u8string()}}).at("media"));
	CHECK(reject(client, "video.frameRateFromVideo", {{"media", oddMedia}}) ==
		"a project can't run at the video's frame rate of 20 fps");
	const auto variable = dir.path() / "variable.mp4";
	test::writeBytes(variable, test::makeMp4Runs(640, 480, 1000, {{20, 25}, {10, 50}}));
	const ObjectId variableMedia = idOf(run(client, "media.add", {{"path", variable.u8string()}}).at("media"));
	CHECK(reject(client, "video.frameRateFromVideo", {{"media", variableMedia}}) ==
		"the video has a variable frame rate, which a project can't follow");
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

TEST_CASE("event commands move, copy, trim, split and remove video events", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100)); // 100 frames at 25 fps: 1920 samples a frame
	const ObjectId media = addMovie(client, avi);
	const ObjectId track = addVideoTrack(client);
	const ObjectId event =
		idOf(run(client, "videoEvent.add", {{"media", media}, {"track", track}, {"position", 48000}, {"end", 144000}})
				.at("event"));

	// Moving keeps the length; copying makes an unlocked copy at the new place.
	run(client, "event.move", {{"events", {event}}, {"delta", 24000}});
	Json events = run(client, "videoEvent.list").at("events");
	REQUIRE(events.size() == 1);
	CHECK(events.at(0).at("position") == 72000);
	CHECK(events.at(0).at("end") == 168000);
	const Json copied = run(client, "event.copy", {{"events", {event}}, {"delta", 96000}});
	const ObjectId copy = copied.at("events").at(0).get<ObjectId>();
	CHECK(copy != event);
	events = run(client, "videoEvent.list").at("events");
	REQUIRE(events.size() == 2);
	const Json copyJson = eventOf(client, copy);
	CHECK(copyJson.at("position") == 168000);
	CHECK(copyJson.at("end") == 264000);
	CHECK(copyJson.at("offset") == 0);
	CHECK(copyJson.at("media") == media);
	CHECK(copyJson.at("lock") == false);

	// Trimming the start hides the frames it cuts: 0.4 s is 10 frames at 25 fps.
	run(client, "event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", 19200}});
	Json found = eventOf(client, event);
	CHECK(found.at("position") == 91200);
	CHECK(found.at("end") == 168000);
	CHECK(found.at("offset") == 10);
	run(client, "event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", -19200}});
	found = eventOf(client, event);
	CHECK(found.at("position") == 72000);
	CHECK(found.at("offset") == 0);
	// Trimming the end only moves the end.
	run(client, "event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", -48000}});
	found = eventOf(client, event);
	CHECK(found.at("position") == 72000);
	CHECK(found.at("end") == 120000);
	// Sizing the start earlier than the video's first frame stops there: the offset stays 0.
	run(client, "event.resize", {{"events", {event}}, {"edge", "start"}, {"delta", -48000}});
	found = eventOf(client, event);
	CHECK(found.at("position") == 72000);
	CHECK(found.at("offset") == 0);
	CHECK(found.at("end") == 120000);

	// Splitting 0.4 s into the event gives the right piece the frame 10.
	const Json split = run(client, "event.split", {{"events", {event}}, {"positions", {91200}}});
	const ObjectId rightId = split.at("events").at(0).get<ObjectId>();
	found = eventOf(client, event);
	CHECK(found.at("position") == 72000);
	CHECK(found.at("end") == 91200);
	CHECK(found.at("offset") == 0);
	const Json right = eventOf(client, rightId);
	CHECK(right.at("position") == 91200);
	CHECK(right.at("end") == 120000);
	CHECK(right.at("offset") == 10);
	CHECK(right.at("media") == media);
	const Json info = run(client, "event.get", {{"events", {rightId}}}).at("events").at(0);
	CHECK(info.at("kind") == "video");
	CHECK(info.at("start") == 91200);
	CHECK(info.at("end") == 120000);

	// A locked video event refuses edits; event.set locks and unlocks it; video events can't be muted or glued.
	run(client, "event.set", {{"events", {rightId}}, {"lock", true}});
	CHECK_THAT(reject(client, "event.move", {{"events", {rightId}}, {"delta", 1920}}), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "event.resize", {{"events", {rightId}}, {"edge", "end"}, {"delta", -1920}}),
		ContainsSubstring("locked"));
	CHECK_THAT(
		reject(client, "event.split", {{"events", {rightId}}, {"positions", {100000}}}), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "event.remove", {{"events", {rightId}}}), ContainsSubstring("locked"));
	CHECK_THAT(
		reject(client, "event.set", {{"events", {rightId}}, {"mute", true}}), ContainsSubstring("can't be muted"));
	run(client, "event.set", {{"events", {rightId}}, {"lock", false}});
	CHECK_THAT(reject(client, "event.glue", {{"events", {event, rightId}}}), ContainsSubstring("can't be glued"));
	run(client, "event.remove", {{"events", {rightId}}});
	CHECK(run(client, "videoEvent.list").at("events").size() == 2);
	run(client, "history.undo");
	CHECK(run(client, "videoEvent.list").at("events").size() == 3);
}

TEST_CASE("event.slip moves a video event's content the right way, within the video", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100)); // 100 frames at 25 fps: 1920 samples a frame
	const ObjectId media = addMovie(client, avi);
	const ObjectId track = addVideoTrack(client);
	// 2 s of the video (50 frames) at 0.2 s, playing from frame 20: frames 20 to 69.
	const ObjectId event = idOf(run(client, "videoEvent.add",
		{{"media", media}, {"track", track}, {"position", 9600}, {"end", 9600 + 96000}, {"offset", 20}})
			.at("event"));

	// A delta above 0 moves the content later, so the offset goes down, as for audio events: 0.4 s is 10 frames.
	run(client, "event.slip", {{"events", {event}}, {"delta", 19200}});
	CHECK(eventOf(client, event).at("offset") == 10);
	// And earlier, also near the project's start: the event stays; the content slips the full distance.
	run(client, "event.slip", {{"events", {event}}, {"delta", -38400}});
	Json slipped = eventOf(client, event);
	CHECK(slipped.at("offset") == 30);
	CHECK(slipped.at("position") == 9600);
	CHECK(slipped.at("end") == 9600 + 96000);

	// It stops where the video ends at the event's end: offset 50 shows frames 50 to 99 over the event's 2 s.
	run(client, "event.slip", {{"events", {event}}, {"delta", -96000}});
	CHECK(eventOf(client, event).at("offset") == 50);
	CHECK(run(client, "video.frameAt", {{"position", 9600 + 96000 - 1}}).at("frame") == 99);
	// And at the video's start.
	run(client, "event.slip", {{"events", {event}}, {"delta", 96000}});
	CHECK(eventOf(client, event).at("offset") == 0);
}

TEST_CASE("event.resize with Moves Contents sizes a video event at both edges", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100)); // 1920 samples a frame
	const ObjectId media = addMovie(client, avi);
	const ObjectId track = addVideoTrack(client);
	// 2 s (50 frames) from 1 s, playing from frame 20: frames 20 to 69.
	const ObjectId event = idOf(run(client, "videoEvent.add",
		{{"media", media}, {"track", track}, {"position", 48000}, {"end", 144000}, {"offset", 20}})
			.at("event"));

	SECTION("the start edge keeps the end and the offset")
	{
		// 0.5 s later: the start moves, the end stays fixed, and the content still starts at frame 20.
		run(client, "event.resize",
			{{"events", {event}}, {"edge", "start"}, {"delta", 24000}, {"mode", "moveContents"}});
		Json found = eventOf(client, event);
		CHECK(found.at("position") == 72000);
		CHECK(found.at("end") == 144000);
		CHECK(found.at("offset") == 20);
		// 1 s earlier: the start moves back, the end stays, the offset stays.
		run(client, "event.resize",
			{{"events", {event}}, {"edge", "start"}, {"delta", -48000}, {"mode", "moveContents"}});
		found = eventOf(client, event);
		CHECK(found.at("position") == 24000);
		CHECK(found.at("end") == 144000);
		CHECK(found.at("offset") == 20);
	}
	SECTION("the end edge keeps the last frame at the edge, within the video")
	{
		// 0.4 s (10 frames) later: the offset goes down by 10, so the last frame stays at the end.
		run(client, "event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 19200}, {"mode", "moveContents"}});
		Json found = eventOf(client, event);
		CHECK(found.at("position") == 48000);
		CHECK(found.at("end") == 163200);
		CHECK(found.at("offset") == 10);
		// 1 s (25 frames) earlier: the offset goes up by 25, the last frame stays at the end.
		run(client, "event.resize",
			{{"events", {event}}, {"edge", "end"}, {"delta", -48000}, {"mode", "moveContents"}});
		found = eventOf(client, event);
		CHECK(found.at("position") == 48000);
		CHECK(found.at("end") == 115200);
		CHECK(found.at("offset") == 35);
		// Dragged far later, the offset stops at frame 0 and the end at the last frame's end: 70 frames from frame 0.
		run(client, "event.resize",
			{{"events", {event}}, {"edge", "end"}, {"delta", 480000}, {"mode", "moveContents"}});
		found = eventOf(client, event);
		CHECK(found.at("end") == 48000 + (70 * 1920));
		CHECK(found.at("offset") == 0);
	}
}

TEST_CASE("event.resize stops a video event's end at the video's last frame", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100)); // 100 frames at 25 fps: 1920 samples a frame
	const ObjectId media = addMovie(client, avi);
	const ObjectId track = addVideoTrack(client);
	// 2 s from 1 s, playing from frame 20: the video ends 80 frames after the start.
	const ObjectId event = idOf(run(client, "videoEvent.add",
		{{"media", media}, {"track", track}, {"position", 48000}, {"end", 144000}, {"offset", 20}})
			.at("event"));
	run(client, "event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 480000}, {"mode", "normal"}});
	Json found = eventOf(client, event);
	CHECK(found.at("position") == 48000);
	CHECK(found.at("end") == 48000 + (80 * 1920));
	CHECK(found.at("offset") == 20);
	CHECK(run(client, "video.frameAt", {{"position", (48000 + (80 * 1920)) - 1}}).at("frame") == 99);

	// An event already longer than its video can't be dragged further out, but can be shortened.
	run(client, "videoEvent.set", {{"event", event}, {"end", 288000}});
	run(client, "event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", 19200}, {"mode", "normal"}});
	CHECK(eventOf(client, event).at("end") == 288000);
	run(client, "event.resize", {{"events", {event}}, {"edge", "end"}, {"delta", -19200}, {"mode", "normal"}});
	CHECK(eventOf(client, event).at("end") == 268800);
}

TEST_CASE("range commands split, delete and Delete Time video events", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const ObjectId videoTrack = addVideoTrack(client);
	const ObjectId audioTrack = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track"));
	const Json audioMedia =
		run(client, "media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = run(client, "clip.add", {{"media", audioMedia.at("id")}}).at("clip");
	run(client, "audioEvent.add",
		{{"track", audioTrack}, {"clip", clip.at("id")}, {"position", 96000}, {"length", 48000}});
	const ObjectId video = idOf(
		run(client, "videoEvent.add", {{"media", media}, {"track", videoTrack}, {"position", 96000}, {"end", 192000}})
			.at("event"));
	const std::vector<ObjectId> tracks = {audioTrack, videoTrack};

	SECTION("range.split cuts video events at its edges")
	{
		const Json added = run(client, "range.split", {{"start", 144000}, {"end", 144000}, {"tracks", tracks}});
		// The audio event ends at 144000, so only the video event splits.
		REQUIRE(added.at("events").size() == 1);
		const ObjectId rightId = added.at("events").at(0).get<ObjectId>();
		const Json left = eventOf(client, video);
		CHECK(left.at("position") == 96000);
		CHECK(left.at("end") == 144000);
		CHECK(left.at("offset") == 0);
		const Json right = eventOf(client, rightId);
		CHECK(right.at("position") == 144000);
		CHECK(right.at("end") == 192000);
		CHECK(right.at("offset") == 25); // one second at 25 fps
	}
	SECTION("range.delete cuts and removes video events, and Delete Time moves them back")
	{
		// Delete 2.4 to 3.0 s, keeping the gap: the video event is cut at both edges and the piece in between goes.
		run(client, "range.delete", {{"start", 115200}, {"end", 144000}, {"tracks", tracks}});
		Json events = run(client, "videoEvent.list").at("events");
		REQUIRE(events.size() == 2);
		CHECK(events.at(0).at("position") == 96000);
		CHECK(events.at(0).at("end") == 115200);
		CHECK(events.at(0).at("offset") == 0);
		CHECK(events.at(1).at("position") == 144000);
		CHECK(events.at(1).at("end") == 192000);
		CHECK(events.at(1).at("offset") == 25);
		run(client, "history.undo");
		// Delete Time closes the gap: what lies after 3.0 s moves back by the range's 0.6 s.
		run(client, "range.delete", {{"start", 115200}, {"end", 144000}, {"tracks", tracks}, {"time", true}});
		events = run(client, "videoEvent.list").at("events");
		REQUIRE(events.size() == 2);
		CHECK(events.at(0).at("position") == 96000);
		CHECK(events.at(0).at("end") == 115200);
		CHECK(events.at(1).at("position") == 115200);
		CHECK(events.at(1).at("end") == 163200);
		CHECK(events.at(1).at("offset") == 25);
	}
	SECTION("a locked video event stays whole through a range edit")
	{
		run(client, "videoEvent.set", {{"event", video}, {"lock", true}});
		run(client, "range.delete", {{"start", 115200}, {"end", 144000}, {"tracks", {videoTrack}}});
		const Json found = eventOf(client, video);
		CHECK(found.at("position") == 96000);
		CHECK(found.at("end") == 192000);
		CHECK(found.at("offset") == 0);
	}
	SECTION("range.set mute leaves video events as they are")
	{
		run(client, "range.set", {{"start", 115200}, {"end", 144000}, {"tracks", {videoTrack}}, {"mute", true}});
		const Json found = eventOf(client, video);
		CHECK(found.at("position") == 96000);
		CHECK(found.at("end") == 192000);
		CHECK(found.at("offset") == 0);
	}
}

TEST_CASE("range.insertSilence and range.move take video events along", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const ObjectId videoTrack = addVideoTrack(client);
	const ObjectId video = idOf(
		run(client, "videoEvent.add", {{"media", media}, {"track", videoTrack}, {"position", 96000}, {"end", 192000}})
			.at("event"));

	SECTION("Insert Silence splits a video event at its start and moves the rest later")
	{
		run(client, "range.insertSilence", {{"start", 144000}, {"end", 192000}, {"tracks", {videoTrack}}});
		const Json events = run(client, "videoEvent.list").at("events");
		REQUIRE(events.size() == 2);
		CHECK(events.at(0).at("position") == 96000);
		CHECK(events.at(0).at("end") == 144000);
		CHECK(events.at(0).at("offset") == 0);
		CHECK(events.at(1).at("position") == 192000);
		CHECK(events.at(1).at("end") == 240000);
		CHECK(events.at(1).at("offset") == 25);
	}
	SECTION("range.move moves the video event's piece in the range")
	{
		run(client, "range.move", {{"start", 144000}, {"end", 192000}, {"tracks", {videoTrack}}, {"position", 288000}});
		Json events = run(client, "videoEvent.list").at("events");
		REQUIRE(events.size() == 2);
		CHECK(events.at(0).at("id") == video);
		CHECK(events.at(0).at("position") == 96000);
		CHECK(events.at(0).at("end") == 144000);
		CHECK(events.at(0).at("offset") == 0);
		CHECK(events.at(1).at("position") == 288000);
		CHECK(events.at(1).at("end") == 336000);
		CHECK(events.at(1).at("offset") == 25);
	}
	SECTION("range.move with copy leaves the video event and pastes a copy")
	{
		run(client, "range.move",
			{{"start", 144000}, {"end", 192000}, {"tracks", {videoTrack}}, {"position", 288000}, {"copy", true}});
		const Json events = run(client, "videoEvent.list").at("events");
		REQUIRE(events.size() == 2);
		CHECK(events.at(0).at("id") == video);
		CHECK(events.at(0).at("position") == 96000);
		CHECK(events.at(0).at("end") == 192000);
		CHECK(events.at(0).at("offset") == 0);
		CHECK(events.at(1).at("position") == 288000);
		CHECK(events.at(1).at("end") == 336000);
		CHECK(events.at(1).at("offset") == 25);
	}
}

TEST_CASE("range.copy, range.cut and range.paste include video events", "[unit]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const ObjectId media = addMovie(client, avi);
	const ObjectId videoTrack = addVideoTrack(client);
	const ObjectId video = idOf(
		run(client, "videoEvent.add", {{"media", media}, {"track", videoTrack}, {"position", 96000}, {"end", 192000}})
			.at("event"));

	SECTION("range.copy keeps the project and range.paste adds the video event")
	{
		const Json copied = run(client, "range.copy", {{"start", 144000}, {"end", 192000}, {"tracks", {videoTrack}}});
		CHECK(copied.at("events") == 1);
		const Json found = eventOf(client, video);
		CHECK(found.at("position") == 96000);
		CHECK(found.at("end") == 192000);
		CHECK(found.at("offset") == 0);
		const Json pasted = run(client, "range.paste", {{"position", 240000}});
		REQUIRE(pasted.at("events").size() == 1);
		const ObjectId pastedId = pasted.at("events").at(0).get<ObjectId>();
		const Json piece = eventOf(client, pastedId);
		CHECK(piece.at("position") == 240000);
		CHECK(piece.at("end") == 288000);
		CHECK(piece.at("offset") == 25);
		CHECK(piece.at("media") == media);
		CHECK(piece.at("track") == videoTrack);
		CHECK(run(client, "videoEvent.list").at("events").size() == 2);
	}
	SECTION("range.cut removes the piece and range.paste puts a copy back")
	{
		run(client, "range.cut", {{"start", 144000}, {"end", 192000}, {"tracks", {videoTrack}}});
		Json events = run(client, "videoEvent.list").at("events");
		REQUIRE(events.size() == 1);
		CHECK(events.at(0).at("id") == video);
		CHECK(events.at(0).at("position") == 96000);
		CHECK(events.at(0).at("end") == 144000);
		CHECK(events.at(0).at("offset") == 0);
		const Json pasted = run(client, "range.paste", {{"position", 240000}});
		REQUIRE(pasted.at("events").size() == 1);
		const Json piece = eventOf(client, pasted.at("events").at(0).get<ObjectId>());
		CHECK(piece.at("position") == 240000);
		CHECK(piece.at("end") == 288000);
		CHECK(piece.at("offset") == 25);
	}
	SECTION("Cut Time closes the gap for video events")
	{
		// An event at the range's end moves back by the range's length.
		const ObjectId later = idOf(run(
			client, "videoEvent.add", {{"media", media}, {"track", videoTrack}, {"position", 144000}, {"end", 240000}})
				.at("event"));
		run(client, "range.cut", {{"start", 96000}, {"end", 144000}, {"tracks", {videoTrack}}, {"time", true}});
		const Json moved = eventOf(client, later);
		CHECK(moved.at("position") == 96000);
		CHECK(moved.at("end") == 192000);
		CHECK(moved.at("offset") == 0);
	}
	SECTION("Paste Time moves the video events at the paste position later")
	{
		const ObjectId later = idOf(run(client, "videoEvent.add",
			{{"media", media}, {"track", videoTrack}, {"position", 240000}, {"end", 288000}, {"offset", 10}})
				.at("event"));
		run(client, "range.copy", {{"start", 144000}, {"end", 192000}, {"tracks", {videoTrack}}});
		run(client, "range.paste", {{"position", 144000}, {"time", true}});
		const Json events = run(client, "videoEvent.list").at("events");
		REQUIRE(events.size() == 4);
		CHECK(events.at(0).at("position") == 96000);
		CHECK(events.at(0).at("end") == 144000);
		CHECK(events.at(0).at("offset") == 0);
		CHECK(events.at(1).at("position") == 144000);
		CHECK(events.at(1).at("end") == 192000);
		CHECK(events.at(1).at("offset") == 25);
		CHECK(events.at(2).at("position") == 192000);
		CHECK(events.at(2).at("end") == 240000);
		CHECK(events.at(2).at("offset") == 25);
		const Json movedLater = eventOf(client, later);
		CHECK(movedLater.at("position") == 288000);
		CHECK(movedLater.at("end") == 336000);
		CHECK(movedLater.at("offset") == 10);
	}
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
