// SPDX-License-Identifier: GPL-3.0-or-later
// What the mixers keep in the project (#106, docs/features/mixer-window.md): each mixer's hidden channels and channel
// types (mixer.get, mixer.set), the channels' notes and the tracks' pictures.
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	struct Fixture
	{
		Json call(const std::string& command, Json parameters = Json::object())
		{
			const engine::Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, Json parameters)
		{
			const engine::Result result = client.call(command, std::move(parameters));
			REQUIRE(!result.ok());
			return result.error;
		}

		// The new track and its channel.
		std::pair<uint64_t, uint64_t> track(const std::string& type)
		{
			const Json added = call("track.add", {{"type", type}});
			return {added.at("track").at("id").get<uint64_t>(), added.at("channel").at("id").get<uint64_t>()};
		}

		Json view(const std::string& mixer) { return call("mixer.get", {{"mixer", mixer}}); }

		engine::Engine engine;
		engine::Client client{engine};
	};
}

TEST_CASE("each mixer hides channels and channel types of its own, saved with the project but not undo steps", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "mixer.changed")
				changes.push_back(event.data);
		});
	const Json none = {{"mixer", "lower"}, {"hidden", Json::array()}, {"hiddenTypes", Json::array()},
		{"channelWidth", 2}, {"sectionHeight", 2}, {"channelCount", 0}, {"lockedLeft", Json::array()},
		{"lockedRight", Json::array()}, {"linked", false}};
	CHECK(f.view("lower") == none);
	const uint64_t audio = f.track("audio").first;
	const uint64_t groupChannel = f.track("group").second;
	uint64_t input = 0;
	const Json project = f.call("project.get");
	for (const Json& bus : project.at("busses"))
		if (bus.at("direction") == "input")
			input = bus.at("id").get<uint64_t>();

	// Channels and busses by id, sorted and once each; types in the filter's order.
	const Json set = f.call("mixer.set",
		{{"mixer", "window1"}, {"hidden", {groupChannel, input, groupChannel}}, {"hiddenTypes", {"output", "midi"}}});
	CHECK(set ==
		Json{{"mixer", "window1"}, {"hidden", {input, groupChannel}}, {"hiddenTypes", {"midi", "output"}},
			{"channelWidth", 2}, {"sectionHeight", 2}, {"channelCount", 0}, {"lockedLeft", Json::array()},
			{"lockedRight", Json::array()}, {"linked", false}});
	CHECK(f.view("window1") == set);
	CHECK(f.view("lower") == none); // the others keep theirs
	CHECK(f.call("mixer.set", {{"mixer", "window1"}, {"hiddenTypes", {"audio"}}}).at("hidden") ==
		Json{input, groupChannel}); // what isn't given stays
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 2);
		CHECK(changes[1].at("hiddenTypes") == Json{"audio"});
	}
	CHECK(f.call("project.get").at("mixers").at("window1").at("hiddenTypes") == Json{"audio"});
	CHECK_THAT(f.fails("mixer.set", {{"mixer", "window1"}, {"hidden", {audio}}}), ContainsSubstring("no channel"));
	CHECK_THAT(f.fails("mixer.set", {{"mixer", "window5"}}), ContainsSubstring("mixer"));
	CHECK_THAT(
		f.fails("mixer.set", {{"mixer", "lower"}, {"hiddenTypes", {"folder"}}}), ContainsSubstring("hiddenTypes"));

	// Not an undo step: undo takes back the group track, whose channel then no longer shows as hidden.
	f.call("history.undo");
	CHECK(f.view("window1").at("hidden") == Json{input});

	// Saved with the project and loaded again.
	f.call("history.redo");
	const test::TempDir dir;
	const std::string file = (dir.path() / "mixers.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.view("window1").at("hiddenTypes").empty());
	f.call("project.load", {{"path", file}});
	CHECK(f.view("window1") ==
		Json{{"mixer", "window1"}, {"hidden", {input, groupChannel}}, {"hiddenTypes", {"audio"}}, {"channelWidth", 2},
			{"sectionHeight", 2}, {"channelCount", 0}, {"lockedLeft", Json::array()}, {"lockedRight", Json::array()},
			{"linked", false}});
}

// The zoom palette (reference manual p. 448): each mixer's channel width and section height, in steps.
TEST_CASE(
	"each mixer keeps its channel width and section height, saved with the project but no visibility change", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "mixer.changed")
				changes.push_back(event.data);
		});
	const uint64_t channel = f.track("audio").second;

	// Step 2 of 1 to 5 by default; each mixer has its own, and what isn't given stays.
	Json view = f.call("mixer.set", {{"mixer", "window1"}, {"channelWidth", 5}});
	CHECK(view.at("channelWidth") == 5);
	CHECK(view.at("sectionHeight") == 2);
	view = f.call("mixer.set", {{"mixer", "window1"}, {"sectionHeight", 1}});
	CHECK(view.at("channelWidth") == 5);
	CHECK(view.at("sectionHeight") == 1);
	CHECK(f.view("lower").at("channelWidth") == 2);
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 2);
		CHECK(changes.back() == f.view("window1"));
	}
	for (const char* step : {"channelWidth", "sectionHeight"})
		for (const int bad : {0, 6})
			CHECK_THAT(f.fails("mixer.set", {{"mixer", "window1"}, {step, bad}}), ContainsSubstring(step));

	// Not a visibility change: Undo Visibility Change skips it and keeps it.
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {channel}}});
	f.call("mixer.set", {{"mixer", "window1"}, {"channelWidth", 3}});
	view = f.call("mixer.undoVisibility", {{"mixer", "window1"}});
	CHECK(view.at("hidden").empty());
	CHECK(view.at("channelWidth") == 3);
	CHECK(f.call("mixer.undoVisibility", {{"mixer", "window1"}}).at("channelWidth") == 3); // nothing more to undo
	CHECK(f.call("mixer.redoVisibility", {{"mixer", "window1"}}).at("hidden") == Json{channel});

	// Saved with the project and loaded again.
	const test::TempDir dir;
	const std::string file = (dir.path() / "zoom.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.view("window1").at("channelWidth") == 2);
	f.call("project.load", {{"path", file}});
	view = f.view("window1");
	CHECK(view.at("channelWidth") == 3);
	CHECK(view.at("sectionHeight") == 1);
}

// Set Number of Channels (reference manual p. 448): the strips the fader section fits, in place of the width's step.
TEST_CASE("each mixer keeps the number of channels its fader section fits, saved with the project", "[unit]")
{
	Fixture f;
	CHECK(f.view("window1").at("channelCount") == 0);
	Json view = f.call("mixer.set", {{"mixer", "window1"}, {"channelCount", 8}});
	CHECK(view.at("channelCount") == 8);
	CHECK(view.at("channelWidth") == 2);
	CHECK(f.view("lower").at("channelCount") == 0);
	// A width step turns it off, unless it is given too.
	CHECK(f.call("mixer.set", {{"mixer", "window1"}, {"channelWidth", 3}}).at("channelCount") == 0);
	view = f.call("mixer.set", {{"mixer", "window1"}, {"channelWidth", 4}, {"channelCount", 12}});
	CHECK(view.at("channelCount") == 12);
	CHECK(view.at("channelWidth") == 4);
	for (const int bad : {-1, 65})
		CHECK_THAT(
			f.fails("mixer.set", {{"mixer", "window1"}, {"channelCount", bad}}), ContainsSubstring("channelCount"));

	const test::TempDir dir;
	const std::string file = (dir.path() / "count.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.view("window1").at("channelCount") == 0);
	f.call("project.load", {{"path", file}});
	CHECK(f.view("window1").at("channelCount") == 12);
}

// The Zones tab (reference manual pp. 436-437, 443): each mixer locks channels to the left or right of its fader
// section, always shown there and left out of the scrolling.
TEST_CASE("each mixer locks channels to the left or right of its fader section, saved with the project", "[unit]")
{
	Fixture f;
	const uint64_t guitar = f.track("audio").second;
	const uint64_t piano = f.track("instrument").second;
	uint64_t input = 0;
	const Json project = f.call("project.get");
	for (const Json& bus : project.at("busses"))
		if (bus.at("direction") == "input")
			input = bus.at("id").get<uint64_t>();

	// Locked by id, sorted and once each, a channel on one side only; unknown ids refused.
	Json view = f.call(
		"mixer.set", {{"mixer", "window1"}, {"lockedLeft", {piano, guitar, piano}}, {"lockedRight", {input, guitar}}});
	CHECK(view.at("lockedLeft") == Json{guitar, piano});
	CHECK(view.at("lockedRight") == Json{input});    // the guitar went to the left
	CHECK(f.view("lower").at("lockedLeft").empty()); // the others keep theirs
	CHECK_THAT(
		f.fails("mixer.set", {{"mixer", "window1"}, {"lockedLeft", {guitar + 1000}}}), ContainsSubstring("no channel"));
	CHECK(f.call("project.get").at("mixers").at("window1").at("lockedLeft") == Json{guitar, piano});

	// A locked channel is always displayed (p. 443), also while hidden.
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {guitar, piano}}});
	view = f.view("window1");
	CHECK(view.at("hidden").empty());
	CHECK(view.at("lockedLeft") == Json{guitar, piano});

	// A channel that went leaves the locks, and a lock is no visibility change to undo.
	f.call("history.undo"); // takes back the piano track
	view = f.view("window1");
	CHECK(view.at("lockedLeft") == Json{guitar});
	CHECK(view.at("lockedRight") == Json{input});
	f.call("history.redo");
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {piano}}});
	f.call("mixer.set", {{"mixer", "window1"}, {"lockedLeft", {guitar}}});
	view = f.call("mixer.undoVisibility", {{"mixer", "window1"}});
	CHECK(view.at("hidden") == Json{piano}); // of the undone {guitar, piano}, the locked guitar is always displayed
	CHECK(view.at("lockedLeft") == Json{guitar}); // Undo Visibility Change keeps the lock
	CHECK(f.call("mixer.redoVisibility", {{"mixer", "window1"}}).at("hidden") == Json{piano});

	// Saved with the project and loaded again.
	const test::TempDir dir;
	const std::string file = (dir.path() / "zones.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.view("window1").at("lockedLeft").empty());
	f.call("project.load", {{"path", file}});
	view = f.view("window1");
	CHECK(view.at("lockedLeft") == Json{guitar});
	CHECK(view.at("lockedRight") == Json{input});
	CHECK(view.at("hidden") == Json{piano});
}

TEST_CASE("channels have notes and tracks a picture, as undo steps saved with the project", "[unit]")
{
	Fixture f;
	const auto [track, channel] = f.track("audio");
	CHECK(f.call("channel.set", {{"channel", channel}, {"notes", "Take 3 is the one"}}).at("channel").at("notes") ==
		"Take 3 is the one");
	// A picture's path is absolute, relative ones to the working folder, so the mixer finds it from anywhere.
	const std::string picture = (std::filesystem::current_path() / "pictures" / "guitar.png").u8string();
	CHECK(f.call("track.set", {{"track", track}, {"picture", "pictures/guitar.png"}}).at("track").at("picture") ==
		picture);
	f.call("history.undo");
	CHECK(f.call("project.get").at("tracks").at(0).at("picture").get<std::string>().empty());
	f.call("history.redo");

	// A copy of the track has them too.
	const Json copy = f.call("track.duplicate", {{"track", track}}).at("track");
	CHECK(copy.at("picture") == picture);
	const Json channels = f.call("project.get").at("channels");
	CHECK(std::count_if(channels.begin(), channels.end(),
			  [](const Json& item) { return item.value("notes", "") == "Take 3 is the one"; }) == 2);

	const test::TempDir dir;
	const std::string file = (dir.path() / "notes.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	const Json project = f.call("project.get");
	CHECK(project.at("tracks").at(0).at("picture") == picture); // missing, so referred to where it was
	for (const Json& item : project.at("channels"))
		CHECK(item.at("notes") == "Take 3 is the one");
}

TEST_CASE("a track's picture goes with its project file", "[unit]")
{
	Fixture f;
	const uint64_t track = f.track("audio").first;
	const test::TempDir dir;
	const std::filesystem::path picture = dir.path() / "guitar.png";
	std::ofstream(picture, std::ios::binary) << "a picture";
	f.call("track.set", {{"track", track}, {"picture", picture.u8string()}});
	const auto loaded = [&f]
	{ return std::filesystem::u8path(f.call("project.get").at("tracks").at(0).at("picture").get<std::string>()); };

	// Saved into the file, as media files are: once the picture is gone, the load extracts it next to the file.
	const std::filesystem::path file = dir.path() / "pictures.dawproject";
	f.call("project.save", {{"path", file.u8string()}});
	std::filesystem::remove(picture);
	f.call("project.load", {{"path", file.u8string()}});
	CHECK(loaded().parent_path() == dir.path() / "pictures media" / "pictures");
	CHECK(test::readText(loaded()) == "a picture");
	// Not unused: cleaning up the media folder keeps it.
	CHECK(f.call("media.cleanup").at("files").empty());

	// Without embedding, a picture in the file's folder is referred to relative to the file, so the folder can move.
	f.call("project.save", {{"path", file.u8string()}, {"embedMedia", false}});
	const test::TempDir moved;
	std::filesystem::copy(dir.path(), moved.path(), std::filesystem::copy_options::recursive);
	std::filesystem::remove_all(dir.path() / "pictures media");
	f.call("project.load", {{"path", (moved.path() / "pictures.dawproject").u8string()}});
	CHECK(test::readText(loaded()) == "a picture");

	// While embedding, a missing picture in the file's folder is referred to by its absolute path: a relative one
	// could name another track's picture that the same save embeds, here as pictures/guitar.png.
	const std::filesystem::path missing = dir.path() / "pictures" / "guitar.png";
	f.call(
		"track.set", {{"track", f.call("project.get").at("tracks").at(0).at("id")}, {"picture", missing.u8string()}});
	const test::TempDir elsewhere;
	std::ofstream(elsewhere.path() / "guitar.png", std::ios::binary) << "another picture";
	f.call("track.set", {{"track", f.track("audio").first}, {"picture", (elsewhere.path() / "guitar.png").u8string()}});
	f.call("project.save", {{"path", file.u8string()}});
	f.call("project.load", {{"path", file.u8string()}});
	const Json tracks = f.call("project.get").at("tracks");
	CHECK(std::filesystem::u8path(tracks.at(0).at("picture").get<std::string>()) == missing);
	CHECK(test::readText(std::filesystem::u8path(tracks.at(1).at("picture").get<std::string>())) == "another picture");
}

TEST_CASE("each mixer undoes and redoes its last ten visibility changes", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "mixer.changed")
				changes.push_back(event.data);
		});
	std::vector<uint64_t> channels;
	channels.reserve(12);
	for (int i = 0; i < 12; ++i)
		channels.push_back(f.track("audio").second);
	const auto hidden = [&f](const std::string& mixer) { return f.view(mixer).at("hidden"); };
	const auto undo = [&f](const std::string& mixer)
	{ return f.call("mixer.undoVisibility", {{"mixer", mixer}}).at("hidden"); };

	// Nothing to undo or redo yet: the view stays.
	CHECK(undo("window1").empty());
	CHECK(f.call("mixer.redoVisibility", {{"mixer", "window1"}}).at("hidden").empty());
	CHECK(changes.empty());

	// Hidden channels and the type filter are visibility changes; a set that changes nothing isn't one.
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {channels[0]}}});
	f.call("mixer.set", {{"mixer", "window1"}, {"hiddenTypes", {"output"}}});
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {channels[0]}}});
	f.call("mixer.set", {{"mixer", "lower"}, {"hidden", {channels[1]}}}); // the other mixers have their own
	CHECK(f.call("mixer.undoVisibility", {{"mixer", "window1"}}).at("hiddenTypes").empty());
	CHECK(undo("window1") == Json::array());
	CHECK(undo("window1") == Json::array()); // nothing more
	CHECK(hidden("lower") == Json{channels[1]});
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 5); // the repeated set changes nothing and announces nothing
		CHECK(changes.back() == f.view("window1"));
	}

	// Redo brings them back, until a new change.
	CHECK(f.call("mixer.redoVisibility", {{"mixer", "window1"}}).at("hidden") == Json{channels[0]});
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {channels[2]}}});
	CHECK(f.call("mixer.redoVisibility", {{"mixer", "window1"}}).at("hidden") == Json{channels[2]});

	// Ten changes back at most.
	for (const uint64_t channel : channels)
		f.call("mixer.set", {{"mixer", "window2"}, {"hidden", {channel}}});
	for (int i = 0; i < 12; ++i)
		undo("window2");
	CHECK(hidden("window2") == Json{channels[1]});
	CHECK_THAT(f.fails("mixer.undoVisibility", {{"mixer", "window5"}}), ContainsSubstring("mixer"));
}

// #542: the lower zone's mixer follows the track list, so each change the track list makes to its channels is a
// visibility change of its own, undone one at a time, and a set that the track list takes back at once is none.
TEST_CASE("a mixer that follows the track list undoes and redoes its changes one at a time", "[unit]")
{
	Fixture f;
	const auto [a, aChannel] = f.track("audio");
	const auto [b, bChannel] = f.track("audio");
	const auto tracks = [&f] { return f.call("trackVisibility.get").at("hidden"); };
	const auto step = [&f](const std::string& command) { return f.call(command, {{"mixer", "lower"}}); };

	// The filter, then a track hidden in the track list: undo takes back the track first, then the filter.
	f.call("mixer.set", {{"mixer", "lower"}, {"hiddenTypes", {"output"}}});
	f.call("trackVisibility.set", {{"hidden", {b}}});
	REQUIRE(f.view("lower").at("hidden") == Json{bChannel});
	Json view = step("mixer.undoVisibility");
	CHECK(view.at("hidden").empty());
	CHECK(view.at("hiddenTypes") == Json{"output"});
	CHECK(tracks().empty());
	view = step("mixer.undoVisibility");
	CHECK(view.at("hiddenTypes").empty());

	// Redo brings both back, the track in the track list too.
	step("mixer.redoVisibility");
	view = step("mixer.redoVisibility");
	CHECK(view.at("hidden") == Json{bChannel});
	CHECK(view.at("hiddenTypes") == Json{"output"});
	CHECK(tracks() == Json{b});

	// A change in the track list is a new change: nothing to redo after it.
	step("mixer.undoVisibility");
	f.call("trackVisibility.set", {{"hidden", {a}}});
	CHECK(step("mixer.redoVisibility").at("hidden") == Json{aChannel});

	// Showing the channel of a track in a hidden folder changes nothing, as the folder hides it again (#906): no step,
	// so undo goes back to before the folder was hidden.
	const Json band = f.call("track.add", {{"type", "folder"}, {"groupChannel", true}});
	const uint64_t folder = band.at("track").at("id").get<uint64_t>();
	const uint64_t group = band.at("channel").at("id").get<uint64_t>();
	const Json inside = f.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}});
	const uint64_t insideChannel = inside.at("channel").at("id").get<uint64_t>();
	f.call("trackVisibility.set", {{"hidden", {a, folder}}});
	std::vector<uint64_t> hidden = {aChannel, group, insideChannel};
	std::sort(hidden.begin(), hidden.end());
	REQUIRE(f.view("lower").at("hidden") == hidden);
	CHECK(f.call("mixer.set", {{"mixer", "lower"}, {"hidden", {aChannel, group}}}).at("hidden") == hidden);
	CHECK(step("mixer.undoVisibility").at("hidden") == Json{aChannel});
	CHECK(tracks() == Json{a});
}

// #542: the visibility agents that show the channels of tracks with data, and those connected to a channel
// (reference manual p. 456).
TEST_CASE("the agents show the channels of tracks with data, at the cursor or between the locators", "[unit]")
{
	Fixture f;
	constexpr int64_t bar = 4 * int64_t{1720320}; // ticks
	const auto [early, earlyChannel] = f.track("midi");
	const auto [late, lateChannel] = f.track("midi");
	const auto [empty, emptyChannel] = f.track("audio");
	const auto [earlyAudio, earlyAudioChannel] = f.track("audio");
	const auto [lateAudio, lateAudioChannel] = f.track("audio");
	f.call("midiPart.add", {{"track", early}, {"position", 0}, {"length", bar}});
	f.call("midiPart.add", {{"track", late}, {"position", 100 * bar}, {"length", bar}});
	// Audio counts as an event (a second of a clip) and as a part, empty or not.
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}});
	const Json clip = f.call("clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	f.call("audioEvent.add", {{"track", earlyAudio}, {"clip", clip}, {"position", 0}, {"length", 48000}});
	f.call("audioPart.add", {{"track", lateAudio}, {"position", 100 * bar}, {"length", bar}});
	const auto agent = [&f](const std::string& range)
	{
		const Json hidden = f.call("mixer.showTracksWithData", {{"mixer", "window1"}, {"range", range}}).at("hidden");
		REQUIRE(f.view("window1").at("hidden") == hidden); // kept, as mixer.set keeps it
		return hidden;
	};
	const auto hides = [](const Json& hidden, uint64_t channel)
	{ return std::find(hidden.begin(), hidden.end(), Json(channel)) != hidden.end(); };

	// With data anywhere: the MIDI and audio tracks; the empty track and the busses are hidden.
	Json hidden = agent("all");
	CHECK(!hides(hidden, earlyChannel));
	CHECK(!hides(hidden, lateChannel));
	CHECK(!hides(hidden, earlyAudioChannel));
	CHECK(!hides(hidden, lateAudioChannel));
	CHECK(hides(hidden, emptyChannel));
	const Json project = f.call("project.get");
	for (const Json& bus : project.at("busses"))
		CHECK(hides(hidden, bus.at("id").get<uint64_t>()));

	// At the cursor, at the project's start: the early part and event only.
	f.call("transport.locate", {{"position", 0}});
	hidden = agent("cursor");
	CHECK(!hides(hidden, earlyChannel));
	CHECK(hides(hidden, lateChannel));
	CHECK(!hides(hidden, earlyAudioChannel));
	CHECK(hides(hidden, lateAudioChannel));

	// Between the locators, well after the first bar and around bar 101 at any common tempo: the late part only.
	const auto rate = project.at("sampleRate").get<double>();
	f.call("transport.set", {{"left", static_cast<int64_t>(rate * 50)}, {"right", static_cast<int64_t>(rate * 1000)}});
	hidden = agent("locators");
	CHECK(hides(hidden, earlyChannel));
	CHECK(!hides(hidden, lateChannel));
	CHECK(hides(hidden, earlyAudioChannel));
	CHECK(!hides(hidden, lateAudioChannel));

	// Each is a visibility change: undo goes back through them.
	hidden = f.call("mixer.undoVisibility", {{"mixer", "window1"}}).at("hidden");
	CHECK(hides(hidden, lateChannel));
	CHECK(!hides(hidden, earlyChannel));
	hidden = f.call("mixer.undoVisibility", {{"mixer", "window1"}}).at("hidden");
	CHECK(hides(hidden, emptyChannel));
	CHECK(!hides(hidden, lateChannel));
	CHECK(f.call("mixer.undoVisibility", {{"mixer", "window1"}}).at("hidden").empty());
}

TEST_CASE("the agent shows the channels connected to a channel through outputs, sends and inputs", "[unit]")
{
	Fixture f;
	const uint64_t a = f.track("audio").second;
	const uint64_t b = f.track("audio").second;
	const uint64_t group = f.track("group").second;
	const uint64_t effect = f.track("effect").second;
	uint64_t input = 0;
	uint64_t output = 0;
	const Json project = f.call("project.get");
	for (const Json& bus : project.at("busses"))
		(bus.at("direction") == "input" ? input : output) = bus.at("id").get<uint64_t>();
	// a records the input bus and plays into the group, with a send to the effect; b plays into the output bus.
	f.call("channel.set",
		{{"channel", a}, {"input", input}, {"output", group}, {"sends", {{{"send", 1}, {"destination", effect}}}}});
	f.call("channel.set", {{"channel", b}, {"input", 0}, {"output", output}});
	f.call("channel.set", {{"channel", group}, {"output", output}});
	f.call("channel.set", {{"channel", effect}, {"output", output}});
	const auto shown = [&f](uint64_t channel)
	{
		const Json hidden = f.call("mixer.showConnected", {{"mixer", "window2"}, {"channel", channel}}).at("hidden");
		const Json now = f.call("project.get");
		std::set<uint64_t> ids;
		for (const Json& bus : now.at("busses"))
			ids.insert(bus.at("id").get<uint64_t>());
		for (const Json& each : now.at("channels"))
			ids.insert(each.at("id").get<uint64_t>());
		for (const Json& id : hidden)
			ids.erase(id.get<uint64_t>());
		return ids;
	};

	// From a: where it records from and everything its audio reaches; not b, which only shares the output bus.
	CHECK(shown(a) == std::set<uint64_t>{a, input, group, effect, output});
	// From the group: what plays into it and where it plays, not the effect a also sends to.
	CHECK(shown(group) == std::set<uint64_t>{a, input, group, output});
	CHECK_THAT(
		f.fails("mixer.showConnected", {{"mixer", "window2"}, {"channel", 999999}}), ContainsSubstring("no channel"));
}

TEST_CASE("connected channel lists follow group and effect child destinations", "[unit]")
{
	Fixture f;
	const uint64_t source = f.track("audio").second;
	const uint64_t group = f.track("group").second;
	const uint64_t effect = f.track("effect").second;
	f.call("channel.set", {{"channel", group}, {"format", "5.1"}});
	f.call("channel.set", {{"channel", effect}, {"format", "5.1"}});
	const Json rear = f.call("bus.add", {{"parent", group}}).at("bus").at("id");
	const Json front = f.call("bus.add", {{"parent", effect}}).at("bus").at("id");
	f.call("channel.set", {{"channel", source}, {"output", rear}, {"sends", {{{"send", 1}, {"destination", front}}}}});
	const Json hidden = f.call("mixer.showConnected", {{"mixer", "window2"}, {"channel", source}}).at("hidden");
	CHECK(std::find(hidden.begin(), hidden.end(), group) == hidden.end());
	CHECK(std::find(hidden.begin(), hidden.end(), effect) == hidden.end());
	const Json upstream = f.call("mixer.showConnected", {{"mixer", "window2"}, {"channel", group}}).at("hidden");
	CHECK(std::find(upstream.begin(), upstream.end(), source) == upstream.end());
}

// Link Mixer Windows (reference manual p. 462): the linked windows share what they hide, their filter and their fader
// section's zoom. The lower zone's mixer is excluded.
TEST_CASE("linked mixer windows share what the fader section shows, and the lower zone is never linked", "[unit]")
{
	Fixture f;
	const uint64_t first = f.track("audio").second;
	const uint64_t second = f.track("audio").second;
	CHECK(f.view("lower").at("linked") == false);
	CHECK(f.view("window1").at("linked") == false);

	// The lower zone's mixer cannot join.
	CHECK_THAT(f.fails("mixer.set", {{"mixer", "lower"}, {"linked", true}}), ContainsSubstring("lower"));

	// A window that links alone keeps its state, and one that links later joins the chain's.
	CHECK(f.call("mixer.set", {{"mixer", "window1"}, {"linked", true}}).at("linked") == true);
	CHECK(f.view("window2").at("linked") == false);
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {first}}});
	CHECK(f.call("mixer.set", {{"mixer", "window2"}, {"linked", true}}).at("hidden") == Json{first});
	CHECK(f.view("window1").at("linked") == true);
	CHECK(f.call("project.get").at("mixers").at("window1").at("linked") == true);

	// What one hides, its filter and its zoom reach the others.
	f.call("mixer.set", {{"mixer", "window2"}, {"hidden", {second}}});
	CHECK(f.view("window1").at("hidden") == Json{second});
	f.call("mixer.set",
		{{"mixer", "window2"}, {"hiddenTypes", {"midi"}}, {"channelWidth", 4}, {"sectionHeight", 3},
			{"channelCount", 6}});
	const Json shared = f.view("window1");
	CHECK(shared.at("hiddenTypes") == Json{"midi"});
	CHECK(shared.at("channelWidth") == 4);
	CHECK(shared.at("sectionHeight") == 3);
	CHECK(shared.at("channelCount") == 6);
	// The lower zone and the windows that are not linked keep theirs.
	CHECK(f.view("lower").at("hiddenTypes").empty());
	CHECK(f.view("window3").at("channelWidth") == 2);
	f.call("mixer.set", {{"mixer", "window3"}, {"hidden", {first}}});
	CHECK(f.view("window1").at("hidden") == Json{second});

	// The agents that pick channels and Undo Visibility Change reach the linked windows too.
	const Json hidden = f.call("mixer.showTracksWithData", {{"mixer", "window2"}, {"range", "all"}}).at("hidden");
	REQUIRE(hidden.size() > 1);
	CHECK(f.view("window1").at("hidden") == hidden);
	CHECK(f.call("mixer.undoVisibility", {{"mixer", "window1"}}).at("hidden") == Json{second});
	CHECK(f.view("window2").at("hidden") == Json{second});
	CHECK(f.call("mixer.redoVisibility", {{"mixer", "window2"}}).at("hidden") == hidden);
	CHECK(f.view("window1").at("hidden") == hidden);

	// A window that unlinks stays as it is and no longer follows.
	f.call("mixer.set", {{"mixer", "window1"}, {"linked", false}});
	f.call("mixer.set", {{"mixer", "window2"}, {"hidden", {first}}});
	CHECK(f.view("window1").at("hidden") == hidden);
	CHECK(f.view("window2").at("hidden") == Json{first});

	// Saved with the project and loaded again.
	f.call("mixer.set", {{"mixer", "window1"}, {"linked", true}}); // joins window2's state
	const test::TempDir dir;
	const std::string file = (dir.path() / "linked.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.view("window1").at("linked") == false);
	f.call("project.load", {{"path", file}});
	CHECK(f.view("window1").at("linked") == true);
	CHECK(f.view("window2").at("linked") == true);
	CHECK(f.view("window1").at("hidden") == Json{first});
}

// Undo Visibility Change acts on linked mixer windows as one chain: after an undo or redo every linked window shows
// what the one that acted shows, also a window that joined later, whose last change was the join (#542).
TEST_CASE("undo and redo act on linked mixer windows as one chain", "[unit]")
{
	Fixture f;
	const uint64_t x = f.track("audio").second;
	const uint64_t y = f.track("audio").second;
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {x}}, {"linked", true}});
	f.call("mixer.set", {{"mixer", "window2"}, {"hidden", {y}}});
	REQUIRE(f.call("mixer.set", {{"mixer", "window2"}, {"linked", true}}).at("hidden") == Json{x});
	REQUIRE(f.view("window1").at("hidden") == Json{x});

	// Undo in the window that hid X shows everything in both, not Y again in the one that joined.
	CHECK(f.call("mixer.undoVisibility", {{"mixer", "window1"}}).at("hidden").empty());
	CHECK(f.view("window2").at("hidden").empty());

	// Redo in the other window brings X back in both.
	CHECK(f.call("mixer.redoVisibility", {{"mixer", "window2"}}).at("hidden") == Json{x});
	CHECK(f.view("window1").at("hidden") == Json{x});

	// And undo in the window that joined takes the chain's last change back too, not its join.
	CHECK(f.call("mixer.undoVisibility", {{"mixer", "window2"}}).at("hidden").empty());
	CHECK(f.view("window1").at("hidden").empty());
}

// #1258: a set that gives a mixer the view it has changes nothing: no event, no revision, no history.
TEST_CASE("mixer.set and the visibility commands with the view the project has change nothing", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	int mixerChanges = 0;
	int visibilityChanges = 0;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "mixer.changed")
				++mixerChanges;
			if (event.name == "trackVisibility.changed")
				++visibilityChanges;
		});
	const uint64_t channel = f.track("audio").second;
	const Json set = {{"mixer", "window1"}, {"hidden", {channel}}, {"hiddenTypes", {"midi"}}, {"channelWidth", 4},
		{"sectionHeight", 3}, {"lockedLeft", {channel}}};
	const Json result = f.call("mixer.set", set);
	const auto revision = [&f] { return f.call("project.revision").at("revision").get<uint64_t>(); };
	const uint64_t first = revision();
	const Json history = f.call("history.get");
	int mixers = 0;
	int visibility = 0;
	{
		const std::scoped_lock lock(mutex);
		mixers = mixerChanges;
		visibility = visibilityChanges;
	}

	// The same set, its parts, a mixer's name alone and a mixer without a view yet change nothing.
	CHECK(f.call("mixer.set", set) == result);
	CHECK(f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {channel}}}) == result);
	CHECK(f.call("mixer.set", {{"mixer", "window2"}}).at("channelWidth") == 2);
	CHECK(!f.call("project.get").at("mixers").contains("window2")); // the no-op set left the project as it was
	CHECK(revision() == first);
	CHECK(f.call("history.get").at("position") == history.at("position"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(mixerChanges == mixers);
		CHECK(visibilityChanges == visibility);
	}

	// The visibility agents and Undo and Redo Visibility Change with nothing to do change nothing either.
	const Json hidden = f.call("mixer.showTracksWithData", {{"mixer", "window1"}, {"range", "all"}}).at("hidden");
	const uint64_t afterShow = revision();
	CHECK(f.call("mixer.showTracksWithData", {{"mixer", "window1"}, {"range", "all"}}).at("hidden") == hidden);
	CHECK(revision() == afterShow);
	const Json connected = f.call("mixer.showConnected", {{"mixer", "window2"}, {"channel", channel}}).at("hidden");
	const uint64_t afterConnected = revision();
	CHECK(f.call("mixer.showConnected", {{"mixer", "window2"}, {"channel", channel}}).at("hidden") == connected);
	CHECK(revision() == afterConnected);
	const uint64_t afterSteps = revision();
	f.call("mixer.undoVisibility", {{"mixer", "window3"}});
	f.call("mixer.redoVisibility", {{"mixer", "window3"}});
	CHECK(revision() == afterSteps);

	// A change still advances the revision and announces it.
	f.call("mixer.set", {{"mixer", "window1"}, {"channelWidth", 5}});
	CHECK(revision() == afterSteps + 1);
}
