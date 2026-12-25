// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/playback.h"
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using gnubase::time::g_maxPosition;
using gnubase::time::g_ticksPerQuarter;

namespace
{
	// At the default 120 BPM and 48 kHz, a quarter note lasts 24000 samples.
	constexpr int64_t g_quarterSamples = 24000;

	// Runs a command that must succeed and returns its result.
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// Runs a command that must fail and returns why it failed.
	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	// parameters with the keys of more added or replaced.
	Json with(Json parameters, const Json& more)
	{
		parameters.update(more);
		return parameters;
	}

	ObjectId addTrack(Client& client, Json parameters)
	{
		return run(client, "track.add", std::move(parameters)).at("track").at("id").get<ObjectId>();
	}

	// The object in list with the given id; fails the test if there is none.
	Json withId(const Json& list, ObjectId id)
	{
		const auto found = std::find_if(
			list.begin(), list.end(), [id](const Json& object) { return object.at("id").get<ObjectId>() == id; });
		REQUIRE(found != list.end());
		return *found;
	}

	Json track(Client& client, ObjectId id)
	{
		return withId(run(client, "project.get").at("tracks"), id);
	}

	Json channelOf(Client& client, ObjectId trackId)
	{
		const ObjectId channel = track(client, trackId).at("channel").get<ObjectId>();
		REQUIRE(channel != 0);
		return withId(run(client, "project.get").at("channels"), channel);
	}

	// The snapshot channel of a track.
	const RenderChannel& renderChannel(const RenderSnapshot& snapshot, ObjectId trackId)
	{
		const auto found = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
			[trackId](const RenderChannel& channel) { return channel.track == trackId; });
		REQUIRE(found != snapshot.channels.end());
		return *found;
	}

	// A clip of a 4-second stereo file at 48 kHz.
	ObjectId addClip(Client& client)
	{
		const ObjectId media = run(client, "media.add",
			{{"path", "/audio/loop.wav"}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 192000}})
								   .at("media")
								   .at("id")
								   .get<ObjectId>();
		return run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	}
}

TEST_CASE("a new project has a stereo input and a stereo output bus", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json project = run(client, "project.get");
	CHECK(project.at("sampleRate").get<double>() == 48000.0);
	REQUIRE(project.at("busses").size() == 2);
	CHECK(project.at("busses")[0].at("direction") == "input");
	CHECK(project.at("busses")[1].at("direction") == "output");
	CHECK(project.at("busses")[1].at("channels") == 2);
	CHECK(project.at("tracks").empty());

	const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
	CHECK(snapshot.sampleRate == 48000.0);
	REQUIRE(snapshot.busses.size() == 2);
	CHECK(snapshot.busses[1].direction == BusDirection::Output);
	CHECK(snapshot.channels.empty());
}

TEST_CASE("tracks get ids, default names and channels routed to the main output", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId output = run(client, "project.get").at("busses")[1].at("id").get<ObjectId>();

	const Json added = run(client, "track.add", {{"type", "audio"}});
	const Json& audio = added.at("track");
	CHECK(audio.at("name") == "Audio 01");
	CHECK(audio.at("timeBase") == "musical");
	CHECK(added.at("channel").at("output").get<ObjectId>() == output);
	CHECK(added.at("channel").at("channels") == 2);

	const ObjectId mono = addTrack(client, {{"type", "audio"}, {"name", "Vocals"}, {"channels", 1}});
	const ObjectId instrument = addTrack(client, {{"type", "instrument"}});
	const ObjectId midi = addTrack(client, {{"type", "midi"}});
	const ObjectId group = addTrack(client, {{"type", "group"}});
	const ObjectId effect = addTrack(client, {{"type", "effect"}, {"color", "#ff8000"}});
	CHECK(track(client, mono).at("name") == "Vocals");
	CHECK(track(client, instrument).at("name") == "Instrument 01");
	CHECK(track(client, effect).at("color") == "#ff8000");
	CHECK(channelOf(client, midi).at("output").get<ObjectId>() == 0);

	const std::vector<ObjectId> ids{audio.at("id").get<ObjectId>(), mono, instrument, midi, group, effect};
	const Json tracks = run(client, "project.get").at("tracks");
	REQUIRE(tracks.size() == ids.size());
	for (size_t i = 0; i < ids.size(); ++i)
		CHECK(tracks[i].at("id").get<ObjectId>() == ids[i]);

	const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
	REQUIRE(snapshot.channels.size() == ids.size());
	CHECK(renderChannel(snapshot, mono).format == ChannelFormat::Mono);
	CHECK(renderChannel(snapshot, mono).output.kind == RenderTarget::Kind::Bus);
	CHECK(renderChannel(snapshot, mono).output.index == 1);
	CHECK(renderChannel(snapshot, midi).output.kind == RenderTarget::Kind::None);
	CHECK(renderChannel(snapshot, group).type == TrackType::Group);
}

TEST_CASE("track.add routes the new channel as channel.set would: input, output and instrument", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId mic = run(client, "bus.add", {{"direction", "input"}, {"name", "Mic"}, {"channels", 1}})
							 .at("bus")
							 .at("id")
							 .get<ObjectId>();
	const ObjectId cue = run(client, "bus.add", {{"direction", "output"}, {"name", "Cue"}, {"channels", 2}})
							 .at("bus")
							 .at("id")
							 .get<ObjectId>();
	const Json group = channelOf(client, addTrack(client, {{"type", "group"}, {"output", cue}}));
	CHECK(group.at("output") == cue);

	const Json audio =
		run(client, "track.add", {{"type", "audio"}, {"input", mic}, {"output", group.at("id")}}).at("channel");
	CHECK(audio.at("input") == mic);
	CHECK(audio.at("output") == group.at("id"));
	CHECK(channelOf(client, audio.at("track").get<ObjectId>()) == audio);
	CHECK(run(client, "track.add", {{"type", "audio"}, {"input", 0}}).at("channel").at("input") == 0);

	const Json instrument =
		run(client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}}).at("channel");
	CHECK(instrument.at("instrument") == "testSynth");
	const Json midi = run(client, "track.add", {{"type", "midi"}, {"output", instrument.at("id")}}).at("channel");
	CHECK(midi.at("output") == instrument.at("id"));
	const Json folder =
		run(client, "track.add", {{"type", "folder"}, {"groupChannel", true}, {"output", cue}}).at("channel");
	CHECK(folder.at("output") == cue);

	// What channel.set refuses, track.add refuses too, and adds nothing.
	const Json before = run(client, "project.get");
	CHECK_THAT(reject(client, "track.add", {{"type", "midi"}, {"input", mic}}), ContainsSubstring("input"));
	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"output", mic}}), ContainsSubstring("input bus"));
	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"output", audio.at("id")}}),
		ContainsSubstring("a group or an effect channel"));
	CHECK_THAT(reject(client, "track.add", {{"type", "midi"}, {"output", group.at("id")}}),
		ContainsSubstring("instrument channel"));
	CHECK_THAT(
		reject(client, "track.add", {{"type", "audio"}, {"instrument", "testSynth"}}), ContainsSubstring("instrument"));
	CHECK_THAT(reject(client, "track.add", {{"type", "folder"}, {"output", cue}}), ContainsSubstring("no channel"));
	CHECK_THAT(reject(client, "track.add", {{"type", "marker"}, {"output", cue}}), ContainsSubstring("no channel"));
	CHECK(run(client, "project.get") == before);
}

TEST_CASE("ruler tracks have a time format and no channel", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json ruler = run(client, "track.add", {{"type", "ruler"}});
	CHECK(ruler.at("channel").is_null());
	CHECK(ruler.at("track").at("name") == "Ruler 01");
	CHECK(ruler.at("track").at("timeFormat") == "barsBeats");
	CHECK(ruler.at("track").at("channel") == 0);

	const ObjectId folder = addTrack(client, {{"type", "folder"}});
	const ObjectId timecode = addTrack(client, {{"type", "ruler"}, {"timeFormat", "timecode"}, {"parent", folder}});
	CHECK(track(client, timecode).at("timeFormat") == "timecode");
	CHECK(track(client, timecode).at("name") == "Ruler 02");
	run(client, "track.set", {{"track", timecode}, {"timeFormat", "seconds"}});
	CHECK(track(client, timecode).at("timeFormat") == "seconds");
	run(client, "history.undo"); // a change of the time format alone is an undo step
	CHECK(track(client, timecode).at("timeFormat") == "timecode");
	run(client, "history.redo");
	CHECK(track(client, timecode).at("timeFormat") == "seconds");
	CHECK_FALSE(track(client, folder).contains("timeFormat")); // only ruler tracks have one

	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"timeFormat", "seconds"}}), ContainsSubstring("ruler"));
	CHECK_THAT(reject(client, "track.set", {{"track", folder}, {"timeFormat", "seconds"}}), ContainsSubstring("ruler"));
	reject(client, "track.add", {{"type", "ruler"}, {"timeFormat", "minutes"}});
	CHECK_THAT(reject(client, "track.add", {{"type", "ruler"}, {"format", "mono"}}), ContainsSubstring("no audio"));
	CHECK(engine.renderSnapshots().acquire().channels.empty());
}

TEST_CASE("ruler tracks have a time offset that is switched on and off", "[unit]")
{
	Engine engine;
	Client client(engine);
	// Off at the project start by default.
	const Json ruler = run(client, "track.add", {{"type", "ruler"}}).at("track");
	CHECK(ruler.at("timeOffset") == 0);
	CHECK(ruler.at("timeOffsetOn") == false);
	const ObjectId id = ruler.at("id").get<ObjectId>();

	// In the track's time base, ticks on a musical track; both in one undo step.
	const ObjectId timecode = addTrack(client,
		{{"type", "ruler"}, {"timeFormat", "timecode"}, {"timeOffset", 4 * g_ticksPerQuarter}, {"timeOffsetOn", true}});
	CHECK(track(client, timecode).at("timeOffset") == 4 * g_ticksPerQuarter);
	CHECK(track(client, timecode).at("timeOffsetOn") == true);
	run(client, "track.set", {{"track", id}, {"timeOffset", g_ticksPerQuarter}});
	CHECK(track(client, id).at("timeOffset") == g_ticksPerQuarter);
	CHECK(track(client, id).at("timeOffsetOn") == false); // setting it doesn't switch it on
	run(client, "track.set", {{"track", id}, {"timeOffsetOn", true}});
	CHECK(track(client, id).at("timeOffsetOn") == true);
	run(client, "history.undo");
	CHECK(track(client, id).at("timeOffsetOn") == false);
	CHECK(track(client, id).at("timeOffset") == g_ticksPerQuarter);

	// Set Time Offset to Project Cursor Position: at 1.5 seconds, three beats at 120 BPM.
	run(client, "transport.locate", {{"position", 72000}});
	run(client, "track.set", {{"track", id}, {"timeOffset", "cursor"}});
	CHECK(track(client, id).at("timeOffset") == 3 * g_ticksPerQuarter);
	// A linear ruler track has it in samples, and a new time base keeps its time.
	run(client, "track.set", {{"track", id}, {"timeBase", "linear"}});
	CHECK(track(client, id).at("timeOffset") == 72000);
	run(client, "transport.locate", {{"position", 24000}});
	run(client, "track.set", {{"track", id}, {"timeOffset", "cursor"}});
	CHECK(track(client, id).at("timeOffset") == 24000);
	// In samples, it keeps its time when the sample rate changes: half a second at 96 kHz too.
	run(client, "project.set", {{"sampleRate", 96000.0}});
	CHECK(track(client, id).at("timeOffset") == 48000);
	CHECK(track(client, timecode).at("timeOffset") == 4 * g_ticksPerQuarter); // musical: in ticks

	// Only ruler tracks have one, at or after the project start.
	const ObjectId folder = addTrack(client, {{"type", "folder"}});
	CHECK_FALSE(track(client, folder).contains("timeOffset"));
	CHECK_THAT(reject(client, "track.add", {{"type", "marker"}, {"timeOffset", 0}}), ContainsSubstring("ruler"));
	CHECK_THAT(reject(client, "track.set", {{"track", folder}, {"timeOffsetOn", true}}), ContainsSubstring("ruler"));
	CHECK_THAT(reject(client, "track.set", {{"track", id}, {"timeOffset", -1}}), ContainsSubstring("negative"));
	reject(client, "track.set", {{"track", id}, {"timeOffset", "start"}});
}

TEST_CASE("every change is announced to every client", "[unit]")
{
	Engine engine;
	Client sender(engine);
	Client listener(engine);
	const ObjectId id = addTrack(sender, {{"type", "audio"}});
	run(sender, "track.set", {{"track", id}, {"name", "Drums"}});

	std::vector<std::string> names;
	while (const auto message = listener.poll())
		if (const auto* event = std::get_if<Event>(&*message))
		{
			names.push_back(event->name);
			if (event->name == "track.changed")
				CHECK(event->data.at("track").at("name") == "Drums");
		}
	// The first change also makes the project modified.
	CHECK(names ==
		std::vector<std::string>{
			"track.added", "history.changed", "project.titleChanged", "track.changed", "history.changed"});
}

TEST_CASE("a folder's group channel sums the tracks added to it", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId plain = addTrack(client, {{"type", "folder"}});
	CHECK(track(client, plain).at("channel").get<ObjectId>() == 0);

	const ObjectId folder = addTrack(client, {{"type", "folder"}, {"groupChannel", true}});
	const ObjectId inside = addTrack(client, {{"type", "audio"}, {"parent", folder}});
	CHECK(track(client, inside).at("parent").get<ObjectId>() == folder);
	CHECK(channelOf(client, inside).at("output") == channelOf(client, folder).at("id"));

	const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
	REQUIRE(snapshot.channels.size() == 2); // the plain folder has no channel
	CHECK(snapshot.channels[0].track == folder);
	CHECK(snapshot.channels[1].output.kind == RenderTarget::Kind::Channel);
	CHECK(snapshot.channels[1].output.index == 0);
}

TEST_CASE("channels can't be routed in a loop", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json a = channelOf(client, addTrack(client, {{"type", "group"}}));
	const Json b = channelOf(client, addTrack(client, {{"type", "group"}}));
	run(client, "channel.set", {{"channel", a.at("id")}, {"output", b.at("id")}});
	const uint64_t revision = engine.renderSnapshots().acquire().revision;

	CHECK_THAT(
		reject(client, "channel.set", {{"channel", b.at("id")}, {"output", a.at("id")}}), ContainsSubstring("loop"));
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", a.at("id")}, {"output", a.at("id")}}), ContainsSubstring("loop"));
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", a.at("id")}, {"output", channelOf(client, audio).at("id")}}),
		ContainsSubstring("group"));
	CHECK(engine.renderSnapshots().acquire().revision == revision + 1); // only track.add changed something
}

TEST_CASE("tracks move between folders, and removing a folder removes what it contains", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId first = addTrack(client, {{"type", "audio"}});
	const ObjectId folder = addTrack(client, {{"type", "folder"}, {"groupChannel", true}});
	const ObjectId inside = addTrack(client, {{"type", "midi"}, {"parent", folder}});
	const ObjectId group = addTrack(client, {{"type", "group"}});
	run(client, "channel.set",
		{{"channel", channelOf(client, first).at("id")}, {"output", channelOf(client, folder).at("id")}});

	run(client, "track.move", {{"track", group}, {"parent", folder}, {"index", 0}});
	Json tracks = run(client, "project.get").at("tracks");
	REQUIRE(tracks.size() == 4);
	CHECK(tracks[2].at("id").get<ObjectId>() == group);
	CHECK(tracks[3].at("id").get<ObjectId>() == inside);
	CHECK_THAT(reject(client, "track.move", {{"track", folder}, {"parent", folder}, {"index", 0}}),
		ContainsSubstring("into itself"));

	run(client, "track.remove", {{"track", folder}});
	tracks = run(client, "project.get").at("tracks");
	REQUIRE(tracks.size() == 1);
	CHECK(tracks[0].at("id").get<ObjectId>() == first);
	CHECK(channelOf(client, first).at("output").get<ObjectId>() == 0); // its output went away
	CHECK(run(client, "project.get").at("channels").size() == 1);
	CHECK(engine.renderSnapshots().acquire().channels.size() == 1);
}

TEST_CASE(
	"tracks moved into a folder with its group channel play through it, and moved out through the main mix", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId main = run(client, "project.get").at("busses")[1].at("id").get<ObjectId>();
	const ObjectId folder = addTrack(client, {{"type", "folder"}, {"groupChannel", true}});
	const ObjectId group = channelOf(client, folder).at("id").get<ObjectId>();
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	const ObjectId instrument = addTrack(client, {{"type", "instrument"}});
	const ObjectId midi = addTrack(client, {{"type", "midi"}, {"output", channelOf(client, instrument).at("id")}});
	const ObjectId plain = addTrack(client, {{"type", "folder"}});
	const ObjectId inside = addTrack(client, {{"type", "audio"}, {"parent", plain}});
	const auto output = [&client](ObjectId track) { return channelOf(client, track).at("output").get<ObjectId>(); };

	// Into it (reference manual p. 222): its tracks' audio goes to the group channel, a MIDI track's stays with its
	// instrument, and so does the audio of tracks in a folder without a group channel inside it.
	run(client, "track.move", {{"track", audio}, {"parent", folder}, {"index", 0}});
	CHECK(output(audio) == group);
	run(client, "track.move", {{"track", midi}, {"parent", folder}, {"index", 1}});
	CHECK(output(midi) == channelOf(client, instrument).at("id").get<ObjectId>());
	run(client, "track.move", {{"track", plain}, {"parent", folder}, {"index", 2}});
	CHECK(output(inside) == group);
	// Moving within it changes nothing, and one undo step takes the move and the routing back.
	run(client, "track.move", {{"track", audio}, {"parent", folder}, {"index", 1}});
	CHECK(output(audio) == group);
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(track(client, plain).at("parent").get<ObjectId>() == 0);
	CHECK(output(inside) == main);
	run(client, "history.redo");
	CHECK(output(inside) == group);

	// Out of it, to the main mix; between places without a group channel, a track keeps its routing.
	run(client, "track.move", {{"track", audio}, {"parent", 0}, {"index", 0}});
	CHECK(output(audio) == main);
	const ObjectId cue = channelOf(client, addTrack(client, {{"type", "group"}})).at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channelOf(client, audio).at("id")}, {"output", cue}});
	const ObjectId empty = addTrack(client, {{"type", "folder"}});
	run(client, "track.move", {{"track", audio}, {"parent", empty}, {"index", 0}});
	CHECK(output(audio) == cue);
	// A folder with a group channel inside another one plays through the outer one; its tracks stay with it.
	const ObjectId nested = addTrack(client, {{"type", "folder"}, {"groupChannel", true}});
	const ObjectId deep = addTrack(client, {{"type", "audio"}, {"parent", nested}});
	run(client, "track.move", {{"track", nested}, {"parent", folder}, {"index", 0}});
	CHECK(output(nested) == group);
	CHECK(output(deep) == channelOf(client, nested).at("id").get<ObjectId>());
	// A track added to a folder inside one with a group channel plays through that group channel.
	CHECK(output(addTrack(client, {{"type", "audio"}, {"parent", plain}})) == group);
}

TEST_CASE("a folder's group channel goes on and off, and the tracks inside follow it", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId main = run(client, "project.get").at("busses")[1].at("id").get<ObjectId>();
	const ObjectId folder = addTrack(client, {{"type", "folder"}, {"name", "Band"}});
	const ObjectId audio = addTrack(client, {{"type", "audio"}, {"parent", folder}});
	const ObjectId nested = addTrack(client, {{"type", "folder"}, {"parent", folder}, {"groupChannel", true}});
	const ObjectId deep = addTrack(client, {{"type", "audio"}, {"parent", nested}});
	const ObjectId outside = addTrack(client, {{"type", "audio"}});
	const auto output = [&client](ObjectId track) { return channelOf(client, track).at("output").get<ObjectId>(); };

	// On (reference manual p. 224): the folder gets a channel on the main mix, which its tracks play through, in one
	// undo step; turning it on again changes nothing and adds no step.
	const auto steps = [&client] { return run(client, "history.get").at("steps").size(); };
	const size_t before = steps();
	const Json on = run(client, "track.set", {{"track", folder}, {"groupChannel", true}});
	const ObjectId group = on.at("track").at("channel").get<ObjectId>();
	REQUIRE(group != 0);
	CHECK(output(folder) == main);
	CHECK(output(audio) == group);
	CHECK(output(nested) == group);
	CHECK(output(deep) == channelOf(client, nested).at("id").get<ObjectId>());
	CHECK(renderChannel(engine.renderSnapshots().acquire(), folder).track == folder);
	CHECK(steps() == before + 1);
	run(client, "track.set", {{"track", folder}, {"groupChannel", true}});
	CHECK(track(client, folder).at("channel").get<ObjectId>() == group);
	CHECK(steps() == before + 1);

	// Off: the channel and its automation go, the tracks inside play through the main mix, and other channels
	// routed to it are disconnected.
	run(client, "channel.set", {{"channel", channelOf(client, outside).at("id")}, {"output", group}});
	run(client, "automationLane.add", {{"track", folder}, {"target", {{"type", "volume"}}}});
	run(client, "track.set", {{"track", folder}, {"groupChannel", false}});
	CHECK(track(client, folder).at("channel").get<ObjectId>() == 0);
	CHECK(track(client, folder).at("name") == "Band");
	CHECK(output(audio) == main);
	CHECK(output(nested) == main);
	CHECK(output(outside) == 0);
	CHECK(run(client, "project.get").at("automation").empty());
	CHECK(run(client, "project.get").at("channels").size() == 4);
	run(client, "history.undo");
	CHECK(track(client, folder).at("channel").get<ObjectId>() == group);
	CHECK(output(audio) == group);
	CHECK(run(client, "project.get").at("automation").size() == 1);

	// Off on a folder inside one with a group channel: its tracks play through the outer group channel.
	run(client, "track.set", {{"track", nested}, {"groupChannel", false}});
	CHECK(output(deep) == group);

	CHECK_THAT(reject(client, "track.set", {{"track", audio}, {"groupChannel", false}}),
		ContainsSubstring("only folder tracks"));
}

TEST_CASE("folders leave channels routed elsewhere by hand or disconnected as they are", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId main = run(client, "project.get").at("busses")[1].at("id").get<ObjectId>();
	const ObjectId cue = channelOf(client, addTrack(client, {{"type", "group"}})).at("id").get<ObjectId>();
	const ObjectId folder = addTrack(client, {{"type", "folder"}});
	const ObjectId follows = addTrack(client, {{"type", "audio"}, {"parent", folder}});
	const ObjectId routed = addTrack(client, {{"type", "audio"}, {"parent", folder}, {"output", cue}});
	const ObjectId loose = addTrack(client, {{"type", "audio"}, {"parent", folder}});
	const auto output = [&client](ObjectId track) { return channelOf(client, track).at("output").get<ObjectId>(); };
	run(client, "channel.set", {{"channel", channelOf(client, loose).at("id")}, {"output", 0}});
	REQUIRE(output(loose) == 0);

	// A track routed by hand stays in the folder (reference manual p. 222), and keeps its route when the folder's
	// group channel goes on or off; so does a disconnected one. Only tracks on the folder output follow it.
	const ObjectId group =
		run(client, "track.set", {{"track", folder}, {"groupChannel", true}}).at("track").at("channel").get<ObjectId>();
	CHECK(output(follows) == group);
	CHECK(output(routed) == cue);
	CHECK(output(loose) == 0);
	run(client, "track.set", {{"track", folder}, {"groupChannel", false}});
	CHECK(output(follows) == main);
	CHECK(output(routed) == cue);
	CHECK(output(loose) == 0);

	// The same for moves into and out of a folder with a group channel.
	const ObjectId band = addTrack(client, {{"type", "folder"}, {"groupChannel", true}});
	for (const ObjectId moved : {follows, routed, loose})
		run(client, "track.move", {{"track", moved}, {"parent", band}, {"index", 0}});
	CHECK(output(follows) == channelOf(client, band).at("id").get<ObjectId>());
	CHECK(output(routed) == cue);
	CHECK(output(loose) == 0);
	for (const ObjectId moved : {follows, routed, loose})
		run(client, "track.move", {{"track", moved}, {"parent", 0}, {"index", 0}});
	CHECK(output(follows) == main);
	CHECK(output(routed) == cue);
	CHECK(output(loose) == 0);
}

TEST_CASE("track.add with tracks moves them into a new folder", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId first = addTrack(client, {{"type", "audio"}});
	const ObjectId second = addTrack(client, {{"type", "audio"}});
	const ObjectId third = addTrack(client, {{"type", "group"}});

	// Move Selected Tracks to New Folder with Group Channel (reference manual p. 223), where the first one was.
	const Json added = run(
		client, "track.add", {{"type", "folder"}, {"index", 1}, {"groupChannel", true}, {"tracks", {third, second}}});
	const ObjectId folder = added.at("track").at("id").get<ObjectId>();
	const ObjectId group = added.at("channel").at("id").get<ObjectId>();
	const Json tracks = run(client, "project.get").at("tracks");
	REQUIRE(tracks.size() == 4);
	CHECK(tracks[0].at("id").get<ObjectId>() == first);
	CHECK(tracks[1].at("id").get<ObjectId>() == folder);
	CHECK(tracks[2].at("id").get<ObjectId>() == third);
	CHECK(tracks[3].at("id").get<ObjectId>() == second);
	CHECK(channelOf(client, second).at("output").get<ObjectId>() == group);
	CHECK(channelOf(client, third).at("output").get<ObjectId>() == group);
	run(client, "history.undo"); // one step
	CHECK(run(client, "project.get").at("tracks").size() == 3);
	CHECK(track(client, second).at("parent").get<ObjectId>() == 0);

	CHECK_THAT(
		reject(client, "track.add", {{"type", "audio"}, {"tracks", {first}}}), ContainsSubstring("only folders"));
	const ObjectId outer = addTrack(client, {{"type", "folder"}});
	CHECK_THAT(reject(client, "track.add", {{"type", "folder"}, {"parent", outer}, {"tracks", {outer}}}),
		ContainsSubstring("into itself"));
	// A marker track can't go into it, and a track can't be listed twice; either leaves the project as it was.
	const ObjectId marker = addTrack(client, {{"type", "marker"}});
	const Json project = run(client, "project.get");
	const size_t steps = run(client, "history.get").at("steps").size();
	CHECK_THAT(reject(client, "track.add", {{"type", "folder"}, {"tracks", {first, marker}}}),
		ContainsSubstring("marker tracks"));
	CHECK_THAT(
		reject(client, "track.add", {{"type", "folder"}, {"tracks", {first, first}}}), ContainsSubstring("twice"));
	CHECK(run(client, "project.get") == project);
	CHECK(run(client, "history.get").at("steps").size() == steps);
}

TEST_CASE("with editing.applyFolderColor, folders give their color to the tracks inside them", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId folder = addTrack(client, {{"type", "folder"}});
	const ObjectId inside = addTrack(client, {{"type", "audio"}, {"parent", folder}, {"color", "#102030"}});
	const ObjectId outside = addTrack(client, {{"type", "audio"}});

	// Off, the default: a folder's color is its own.
	run(client, "track.set", {{"track", folder}, {"color", "#c08020"}});
	CHECK(track(client, inside).at("color") == "#102030");
	run(client, "track.move", {{"track", outside}, {"parent", folder}, {"index", 0}});
	CHECK(track(client, outside).at("color").is_null());
	run(client, "track.move", {{"track", outside}, {"parent", 0}, {"index", 0}});

	// On (reference manual p. 221): the tracks inside take a new color, and so do tracks moved or added there.
	run(client, "settings.set", {{"key", "editing.applyFolderColor"}, {"value", true}});
	run(client, "track.set", {{"track", folder}, {"color", "#2080c0"}});
	CHECK(track(client, inside).at("color") == "#2080c0");
	run(client, "track.move", {{"track", outside}, {"parent", folder}, {"index", 0}});
	CHECK(track(client, outside).at("color") == "#2080c0");
	CHECK(track(client, addTrack(client, {{"type", "midi"}, {"parent", folder}})).at("color") == "#2080c0");
	CHECK(track(client, addTrack(client, {{"type", "midi"}, {"parent", folder}, {"color", "#ffffff"}})).at("color") ==
		"#ffffff");

	// A folder inside it and the tracks in that take the color too; the default color (null) leaves them theirs.
	const ObjectId nested = addTrack(client, {{"type", "folder"}, {"parent", folder}, {"color", "#ffffff"}});
	const ObjectId deep = addTrack(client, {{"type", "audio"}, {"parent", nested}, {"color", "#ffffff"}});
	run(client, "track.set", {{"track", folder}, {"color", "#40a040"}});
	CHECK(track(client, nested).at("color") == "#40a040");
	CHECK(track(client, deep).at("color") == "#40a040");
	run(client, "track.set", {{"track", folder}, {"color", nullptr}});
	CHECK(track(client, folder).at("color").is_null());
	CHECK(track(client, inside).at("color") == "#40a040");
	CHECK(track(client, deep).at("color") == "#40a040");
}

TEST_CASE("audio events play sections of clips at sample positions", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId clip = addClip(client);
	const ObjectId musical = addTrack(client, {{"type", "audio"}});
	const ObjectId linear = addTrack(client, {{"type", "audio"}, {"timeBase", "linear"}});

	const Json event = run(client, "audioEvent.add",
		{{"track", musical}, {"clip", clip}, {"position", 4 * g_ticksPerQuarter}, {"offset", 1000}, {"length", 48000}})
						   .at("event");
	CHECK(event.at("track").get<ObjectId>() == musical);
	run(client, "audioEvent.add", {{"track", linear}, {"clip", clip}, {"position", 12345}});

	const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
	REQUIRE(snapshot.media.size() == 1);
	CHECK(snapshot.media[0].path == "/audio/loop.wav");
	const RenderChannel& first = renderChannel(snapshot, musical);
	REQUIRE(first.audioEvents.size() == 1);
	CHECK(first.audioEvents[0].start == 4 * g_quarterSamples);
	CHECK(first.audioEvents[0].offset == 1000);
	CHECK(first.audioEvents[0].length == 48000);
	CHECK(first.audioEvents[0].media == 0);
	const RenderChannel& second = renderChannel(snapshot, linear);
	REQUIRE(second.audioEvents.size() == 1);
	CHECK(second.audioEvents[0].start == 12345);
	CHECK(second.audioEvents[0].length == 192000); // the whole clip by default
}

TEST_CASE("audio events have a volume in dB and can be muted, which the render snapshot applies", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId clip = addClip(client);
	const ObjectId audio = addTrack(client, {{"type", "audio"}, {"timeBase", "linear"}});
	const Json event = run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 0}}).at("event");
	CHECK(event.at("volume") == 0.0);
	CHECK(event.at("mute") == false);
	const ObjectId id = event.at("id").get<ObjectId>();

	const Json changed = run(client, "audioEvent.set", {{"event", id}, {"volume", -6.0}, {"mute", true}}).at("event");
	CHECK(changed.at("volume") == -6.0);
	CHECK(changed.at("mute") == true);
	const RenderAudioEvent& compiled = renderChannel(engine.renderSnapshots().acquire(), audio).audioEvents[0];
	CHECK_THAT(compiled.gain, WithinAbs(std::pow(10.0, -6.0 / 20.0), 1e-6));
	CHECK(compiled.muted);

	run(client, "history.undo");
	CHECK(run(client, "project.get").at("audioEvents")[0].at("volume") == 0.0);
	CHECK_THAT(reject(client, "audioEvent.set", {{"event", id}, {"volume", 6.5}}), ContainsSubstring("volume"));
	CHECK_THAT(reject(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 0}, {"volume", -200}}),
		ContainsSubstring("volume"));
}

TEST_CASE("audio events stay within their clip and on audio tracks", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId clip = addClip(client);
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	const ObjectId midi = addTrack(client, {{"type", "midi"}});
	CHECK_THAT(
		reject(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 0}, {"offset", 192000}}),
		ContainsSubstring("clip"));
	CHECK_THAT(reject(client, "audioEvent.add",
				   {{"track", audio}, {"clip", clip}, {"position", 0}, {"offset", 100}, {"length", 192000}}),
		ContainsSubstring("clip"));
	CHECK_THAT(reject(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", -1}}),
		ContainsSubstring("position"));
	CHECK_THAT(reject(client, "audioEvent.add", {{"track", midi}, {"clip", clip}, {"position", 0}}),
		ContainsSubstring("audio track"));
	CHECK_THAT(reject(client, "audioEvent.add", {{"track", audio}, {"clip", 999}, {"position", 0}}),
		ContainsSubstring("no clip 999"));
}

TEST_CASE("event, part and note positions and lengths and media lengths end at the longest project", "[unit]")
{
	// An event at 2^62 of a clip of 2^62 frames used to overflow the end of its playlist entry (#1906).
	Engine engine;
	Client client(engine);
	const ObjectId linear = addTrack(client, {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId musical = addTrack(client, {{"type", "audio"}});
	const ObjectId instrument = addTrack(client, {{"type", "instrument"}});
	constexpr int64_t beyond = int64_t{1} << 62;
	const Json media = {{"path", "/audio/long.wav"}, {"sampleRate", 48000.0}, {"channels", 1}};
	CHECK_THAT(reject(client, "media.add", with(media, {{"length", beyond}})),
		ContainsSubstring("length must be at most " + std::to_string(g_maxPosition)));
	const ObjectId longMedia =
		run(client, "media.add", with(media, {{"length", g_maxPosition}})).at("media").at("id").get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", longMedia}}).at("clip").at("id").get<ObjectId>();

	CHECK_THAT(reject(client, "audioEvent.add", {{"track", linear}, {"clip", clip}, {"position", beyond}}),
		ContainsSubstring("position must be at most " + std::to_string(g_maxPosition)));
	const Json added =
		run(client, "audioEvent.add", {{"track", linear}, {"clip", clip}, {"position", g_maxPosition}}).at("event");
	CHECK(added.at("length") == g_maxPosition);
	const ObjectId event = added.at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "audioEvent.set", {{"event", event}, {"position", g_maxPosition + 1}}),
		ContainsSubstring("position must be at most"));
	CHECK_THAT(reject(client, "audioEvent.set", {{"event", event}, {"length", std::numeric_limits<int64_t>::max()}}),
		ContainsSubstring("stay within its clip"));
	CHECK_THAT(reject(client, "event.move", {{"events", {event}}, {"delta", 1}}),
		ContainsSubstring("past the end of the longest project"));
	CHECK_THAT(reject(client, "event.move", {{"events", {event}}, {"delta", std::numeric_limits<int64_t>::min()}}),
		ContainsSubstring("the move must be at most"));

	// Musical positions end where g_maxPosition samples do at the project's tempo and sample rate.
	const int64_t longestTicks = longestProjectTicks(newProject());
	const std::string pastTicks = "must be at most " + std::to_string(longestTicks);
	CHECK_THAT(reject(client, "audioEvent.add", {{"track", musical}, {"clip", clip}, {"position", longestTicks + 1}}),
		ContainsSubstring("position " + pastTicks));
	run(client, "audioEvent.add", {{"track", musical}, {"clip", clip}, {"position", longestTicks}});
	CHECK_THAT(reject(client, "audioPart.add", {{"track", musical}, {"position", 0}, {"length", longestTicks + 1}}),
		ContainsSubstring("length " + pastTicks));
	CHECK_THAT(reject(client, "midiPart.add", {{"track", instrument}, {"position", longestTicks + 1}, {"length", 1}}),
		ContainsSubstring("position " + pastTicks));
	const ObjectId part =
		run(client, "midiPart.add", {{"track", instrument}, {"position", longestTicks}, {"length", longestTicks}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	CHECK_THAT(
		reject(client, "midiPart.set", {{"part", part}, {"length", beyond}}), ContainsSubstring("length " + pastTicks));
	const Json note = {{"position", 1}, {"length", 1}, {"pitch", 60}, {"velocity", 0.5}};
	CHECK_THAT(reject(client, "note.add", {{"part", part}, {"notes", Json::array({with(note, {{"length", beyond}})})}}),
		ContainsSubstring("notes[0].length " + pastTicks));
	const ObjectId noteId =
		run(client, "note.add", {{"part", part}, {"notes", {note}}}).at("notes").at(0).at("id").get<ObjectId>();
	CHECK_THAT(
		reject(client, "note.set", {{"part", part}, {"notes", {{{"id", noteId}, {"position", longestTicks + 1}}}}}),
		ContainsSubstring(pastTicks));
	const Json move = {{"part", part}, {"target", part}, {"notes", {noteId}}};
	CHECK_THAT(reject(client, "note.move", with(move, {{"ticks", longestTicks + 1}})),
		ContainsSubstring("ticks " + pastTicks));
	CHECK_THAT(reject(client, "note.move", with(move, {{"ticks", longestTicks}})),
		ContainsSubstring("past the end of the longest project"));

	// An end may lie as far again past it: the part at the longest project's end moves back a tick.
	run(client, "event.move", {{"events", {part}}, {"ticks", -1}});
	const auto midiPart = [&client](ObjectId id) { return withId(run(client, "project.get").at("midiParts"), id); };
	CHECK(midiPart(part).at("position") == longestTicks - 1);
	CHECK(midiPart(part).at("length") == longestTicks);

	// A resize keeps a part's length within it, so that midiPart.set can still change the part.
	const ObjectId shortPart = run(client, "midiPart.add", {{"track", instrument}, {"position", 0}, {"length", 1}})
								   .at("part")
								   .at("id")
								   .get<ObjectId>();
	run(client, "event.resize", {{"events", {shortPart}}, {"edge", "end"}, {"ticks", longestTicks}});
	CHECK(midiPart(shortPart).at("length") == longestTicks);
	run(client, "event.resize", {{"events", {part}}, {"edge", "start"}, {"ticks", -longestTicks}});
	CHECK(midiPart(part).at("length") == longestTicks);
	run(client, "midiPart.set", {{"part", shortPart}, {"name", "Long"}});
	CHECK(midiPart(shortPart).at("name") == "Long");

	const ObjectId lane = run(client, "automationLane.add", {{"track", linear}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	CHECK_THAT(reject(client, "automationPoint.add",
				   {{"lane", lane}, {"points", {{{"position", g_maxPosition + 1}, {"value", 0.0}}}}}),
		ContainsSubstring("points[0].position must be at most " + std::to_string(g_maxPosition)));
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", g_maxPosition}, {"value", 0.0}}}}});
}

TEST_CASE("loading a project cuts event, part and note positions and lengths at the longest project", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = addTrack(client, {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId instrument = addTrack(client, {{"type", "instrument"}});
	run(client, "audioEvent.add", {{"track", audio}, {"clip", addClip(client)}, {"position", 0}});
	const ObjectId part =
		run(client, "midiPart.add", {{"track", instrument}, {"position", 0}, {"length", g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 1}, {"pitch", 60}, {"velocity", 0.5}}}}});
	Json saved = run(client, "project.get");
	constexpr int64_t beyond = int64_t{1} << 62;
	saved.at("media")[0]["length"] = beyond;
	for (const char* key : {"position", "offset", "length"})
		saved.at("audioEvents")[0][key] = beyond;
	Json& savedPart = saved.at("midiParts")[0];
	savedPart["position"] = beyond;
	savedPart["length"] = beyond;
	savedPart.at("notes")[0]["position"] = beyond;
	savedPart.at("notes")[0]["length"] = beyond;

	const Project loaded = projectFromJson(saved);
	const int64_t longestTicks = longestProjectTicks(loaded);
	CHECK(loaded.media.begin()->second.length == g_maxPosition);
	const AudioEvent& event = loaded.audioEvents.begin()->second;
	CHECK(event.position.value == g_maxPosition);
	CHECK(event.offset == g_maxPosition);
	CHECK(event.length == g_maxPosition);
	const MidiPart& loadedPart = loaded.midiParts.at(part);
	CHECK(loadedPart.position.value == longestTicks);
	CHECK(loadedPart.length == longestTicks);
	CHECK(loadedPart.notes.begin()->second.position == longestTicks);
	CHECK(loadedPart.notes.begin()->second.length == longestTicks);
}

TEST_CASE("an event of a clip at a far lower rate than the project's ends at the longest project", "[unit]")
{
	// Its length in the project's samples saturates instead of overflowing, which dropped the event (#1906).
	Engine engine;
	Client client(engine);
	const ObjectId audio = addTrack(client, {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId media = run(client, "media.add",
		{{"path", "/audio/slow.wav"}, {"sampleRate", 0.001}, {"channels", 1}, {"length", g_maxPosition}})
							   .at("media")
							   .at("id")
							   .get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 100}});

	const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
	const Playlist playlist = makePlaylist(snapshot, renderChannel(snapshot, audio), false);
	REQUIRE(!playlist.layers.empty());
	REQUIRE(playlist.layers.front().size() == 1);
	CHECK(playlist.layers.front().front().start == 100);
	CHECK(playlist.layers.front().front().end == 100 + g_maxPosition);
}

TEST_CASE("MIDI parts hold notes and controllers, compiled to samples in time order", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId instrument = addTrack(client, {{"type", "instrument"}});
	const ObjectId part = run(client, "midiPart.add",
		{{"track", instrument}, {"position", 4 * g_ticksPerQuarter}, {"length", 4 * g_ticksPerQuarter}})
							  .at("part")
							  .at("id")
							  .get<ObjectId>();
	const Json notes = run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", g_ticksPerQuarter}, {"length", g_ticksPerQuarter}, {"pitch", 64}, {"velocity", 0.5}},
					{{"position", 0}, {"length", g_ticksPerQuarter / 2}, {"pitch", 60}, {"velocity", 1.0},
						{"channel", 9}},
					{{"position", 3 * g_ticksPerQuarter}, {"length", 2 * g_ticksPerQuarter}, {"pitch", 67},
						{"velocity", 0.25}},
					{{"position", 4 * g_ticksPerQuarter}, {"length", g_ticksPerQuarter}, {"pitch", 72},
						{"velocity", 0.25}}}}})
						   .at("notes");
	REQUIRE(notes.size() == 4);
	CHECK(notes[0].at("id").get<ObjectId>() != notes[1].at("id").get<ObjectId>());
	run(client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", g_ticksPerQuarter}, {"number", 7}, {"value", 1.0}},
					{{"position", 0}, {"number", 1}, {"value", 0.0}}}}});

	const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
	const RenderChannel& channel = renderChannel(snapshot, instrument);
	REQUIRE(channel.notes.size() == 3); // the note at the part's end is not played
	CHECK(channel.notes[0].pitch == 60);
	CHECK(channel.notes[0].start == 4 * g_quarterSamples);
	CHECK(channel.notes[0].end == (4 * g_quarterSamples) + (g_quarterSamples / 2));
	CHECK(channel.notes[0].velocity == 65535);
	CHECK(channel.notes[0].channel == 9);
	CHECK(channel.notes[1].pitch == 64);
	CHECK(channel.notes[1].velocity == 32768);
	CHECK(channel.notes[2].pitch == 67);
	CHECK(channel.notes[2].end == 8 * g_quarterSamples); // cut at the part's end
	REQUIRE(channel.controllers.size() == 2);
	CHECK(channel.controllers[0].number == 1);
	CHECK(channel.controllers[0].value == 0);
	CHECK(channel.controllers[1].position == 5 * g_quarterSamples);
	CHECK(channel.controllers[1].value == 0xffffffffU);

	run(client, "note.remove", {{"part", part}, {"notes", {notes[1].at("id")}}});
	CHECK(engine.renderSnapshots().acquire().channels[0].notes.size() == 2);
	CHECK_THAT(reject(client, "note.add",
				   {{"part", part}, {"notes", {{{"position", 0}, {"length", 1}, {"pitch", 128}, {"velocity", 1.0}}}}}),
		ContainsSubstring("pitch"));
	CHECK_THAT(reject(client, "midiPart.add",
				   {{"track", addTrack(client, {{"type", "audio"}})}, {"position", 0}, {"length", 1}}),
		ContainsSubstring("MIDI or instrument track"));
}

TEST_CASE("the snapshot follows the sample rate and the track's time base", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId clip = addClip(client);
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	const ObjectId event =
		run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 2 * g_ticksPerQuarter}})
			.at("event")
			.at("id")
			.get<ObjectId>();

	run(client, "project.set", {{"sampleRate", 44100.0}});
	CHECK(renderChannel(engine.renderSnapshots().acquire(), audio).audioEvents[0].start == 44100);

	run(client, "track.set", {{"track", audio}, {"timeBase", "linear"}});
	const Json events = run(client, "project.get").at("audioEvents");
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("id").get<ObjectId>() == event);
	CHECK(events[0].at("position") == 44100); // now in samples, at the same time
	run(client, "project.set", {{"sampleRate", 48000.0}});
	CHECK(run(client, "project.get").at("audioEvents")[0].at("position") == 48000); // still one second
	CHECK(renderChannel(engine.renderSnapshots().acquire(), audio).audioEvents[0].start == 48000);
}

TEST_CASE("the snapshot has a MIDI track's parts by start, and each controller event knows its part", "[unit]")
{
	// For chasing limited to the parts under the position. The later part is added first.
	Engine engine;
	Client client(engine);
	const ObjectId track = addTrack(client, {{"type", "midi"}});
	ObjectId parts[2] = {};
	for (const int i : {1, 0})
	{
		parts[i] = run(client, "midiPart.add",
			{{"track", track}, {"position", 4 * g_ticksPerQuarter * i}, {"length", 4 * g_ticksPerQuarter}})
					   .at("part")
					   .at("id")
					   .get<ObjectId>();
		run(client, "controller.add",
			{{"part", parts[i]}, {"controllers", {{{"position", 0}, {"number", 7}, {"value", 0.5}}}}});
	}

	const RenderChannel& channel = renderChannel(engine.renderSnapshots().acquire(), track);
	REQUIRE(channel.midiParts.size() == 2);
	CHECK(channel.midiParts[0].start == 0);
	CHECK(channel.midiParts[0].end == 4 * g_quarterSamples);
	CHECK(channel.midiParts[1].start == 4 * g_quarterSamples);
	REQUIRE(channel.controllers.size() == 2);
	CHECK(channel.controllers[0].part == 0);
	CHECK(channel.controllers[1].part == 1);
}

TEST_CASE("the snapshot carries the project's tempo map, for processors that follow the tempo", "[unit]")
{
	Project project;
	project.tempo = gnubase::time::TempoMap({{0, 90.0, false}, {4 * g_ticksPerQuarter, 150.0, true}});
	const std::unique_ptr<const RenderSnapshot> snapshot = compile(project, 1);
	CHECK(snapshot->tempo == project.tempo);
}

TEST_CASE("failed commands leave the project and its snapshot unchanged", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	const Json before = run(client, "project.get");
	const uint64_t revision = engine.renderSnapshots().acquire().revision;

	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"parent", audio}}), ContainsSubstring("folder"));
	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"color", "orange"}}), ContainsSubstring("color"));
	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"channels", 0}}), ContainsSubstring("channels"));
	CHECK_THAT(reject(client, "track.set", {{"track", 999}, {"name", "x"}}), ContainsSubstring("no track 999"));
	CHECK_THAT(reject(client, "project.set", {{"sampleRate", 0.0}}), ContainsSubstring("sampleRate"));
	CHECK_THAT(reject(client, "bus.add", {{"direction", "output"}, {"name", "Out"}, {"channels", 99}}),
		ContainsSubstring("channels"));
	reject(client, "track.add", {{"type", "piano"}});

	CHECK(run(client, "project.get") == before);
	CHECK(engine.renderSnapshots().acquire().revision == revision);
}

TEST_CASE("projects run at 8000 to 768000 Hz when set and when loaded", "[unit]")
{
	// Far outside, the conversions between ticks and samples leave an int64_t.
	Engine engine;
	Client client(engine);
	for (const double rate : {g_lowestSampleRate, g_highestSampleRate})
	{
		run(client, "project.set", {{"sampleRate", rate}});
		CHECK(projectFromJson(run(client, "project.get")).sampleRate == rate);
	}
	Json saved = run(client, "project.get");
	for (const double rate : {g_lowestSampleRate - 1.0, g_highestSampleRate + 1.0, 1e-6, 1e16})
	{
		CAPTURE(rate);
		CHECK_THAT(reject(client, "project.set", {{"sampleRate", rate}}),
			ContainsSubstring(rate < g_lowestSampleRate ? "at least" : "at most"));
		saved["sampleRate"] = rate;
		CHECK_THROWS_WITH(projectFromJson(saved), ContainsSubstring("8000 to 768000"));
	}
}

TEST_CASE("ids are never reused, and objects in use can't be removed", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId removed = addTrack(client, {{"type", "audio"}});
	run(client, "track.remove", {{"track", removed}});
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	CHECK(audio > removed);

	const ObjectId clip = addClip(client);
	const ObjectId media = run(client, "project.get").at("clips")[0].at("media").get<ObjectId>();
	const ObjectId event = run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 0}})
							   .at("event")
							   .at("id")
							   .get<ObjectId>();
	CHECK_THAT(reject(client, "clip.remove", {{"clip", clip}}), ContainsSubstring("used"));
	CHECK_THAT(reject(client, "media.remove", {{"media", media}}), ContainsSubstring("used"));
	run(client, "audioEvent.remove", {{"event", event}});
	run(client, "clip.remove", {{"clip", clip}});
	run(client, "media.remove", {{"media", media}});

	const ObjectId bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Cue"}, {"channels", 2}})
							 .at("bus")
							 .at("id")
							 .get<ObjectId>();
	run(client, "channel.set", {{"channel", channelOf(client, audio).at("id")}, {"output", bus}});
	run(client, "bus.remove", {{"bus", bus}});
	CHECK(channelOf(client, audio).at("output").get<ObjectId>() == 0);
}

TEST_CASE("project.new starts over with an empty project", "[unit]")
{
	Engine engine;
	Client client(engine);
	addTrack(client, {{"type", "audio"}});
	run(client, "project.set", {{"name", "Song"}, {"sampleRate", 96000.0}});
	run(client, "project.new");
	const Json project = run(client, "project.get");
	CHECK(project.at("tracks").empty());
	CHECK(project.at("sampleRate").get<double>() == 48000.0);
	CHECK(engine.renderSnapshots().acquire().channels.empty());
}

TEST_CASE("a channel's notepad keeps the user's notes, undoably", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	const ObjectId midi = addTrack(client, {{"type", "midi"}});
	CHECK(channelOf(client, audio).at("notes") == "");
	for (const ObjectId trackId : {audio, midi})
	{
		const ObjectId channel = channelOf(client, trackId).at("id").get<ObjectId>();
		const Json result = run(client, "channel.set", {{"channel", channel}, {"notes", "Take 3 is best.\nRetune."}});
		CHECK(result.at("channel").at("notes") == "Take 3 is best.\nRetune.");
		CHECK(channelOf(client, trackId).at("notes") == "Take 3 is best.\nRetune.");
	}
	run(client, "history.undo");
	CHECK(channelOf(client, midi).at("notes") == "");
	CHECK(channelOf(client, audio).at("notes") == "Take 3 is best.\nRetune.");
	CHECK_THAT(reject(client, "channel.set", {{"channel", channelOf(client, audio).at("id")}, {"notes", 3}}),
		ContainsSubstring("notes"));
}

TEST_CASE("muted channels are silent; soloed ones silence the others, except where they play through and what plays "
		  "into them",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId group = addTrack(client, {{"type", "group"}});
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	const ObjectId other = addTrack(client, {{"type", "audio"}});
	const ObjectId instrument = addTrack(client, {{"type", "instrument"}});
	const ObjectId midi = addTrack(client, {{"type", "midi"}});
	const auto set = [&client](ObjectId trackId, Json parameters)
	{
		parameters["channel"] = channelOf(client, trackId).at("id");
		return run(client, "channel.set", parameters).at("channel");
	};
	set(audio, {{"output", channelOf(client, group).at("id")}});
	set(midi, {{"output", channelOf(client, instrument).at("id")}});
	const ObjectId part = run(client, "midiPart.add", {{"track", midi}, {"position", 0}, {"length", g_ticksPerQuarter}})
							  .at("part")
							  .at("id")
							  .get<ObjectId>();
	run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 100}, {"pitch", 60}, {"velocity", 0.5}}}}});
	const auto silentOnes = [&engine, ids = std::vector<ObjectId>{group, audio, other, instrument, midi}]
	{
		const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
		std::vector<ObjectId> result;
		for (const ObjectId id : ids)
			if (renderChannel(snapshot, id).silent)
				result.push_back(id);
		return result;
	};
	CHECK(channelOf(client, audio).at("mute") == false);
	CHECK(channelOf(client, audio).at("solo") == false);
	CHECK(silentOnes().empty());

	CHECK(set(other, {{"mute", true}}).at("mute") == true);
	CHECK(silentOnes() == std::vector<ObjectId>{other});
	set(other, {{"mute", false}});

	// A soloed group keeps the tracks that play into it, a soloed track the group it plays through, a soloed MIDI
	// track its instrument.
	CHECK(set(group, {{"solo", true}}).at("solo") == true);
	CHECK(silentOnes() == std::vector<ObjectId>{other, instrument, midi});
	CHECK(renderChannel(engine.renderSnapshots().acquire(), midi).notes.empty()); // a soloed-out MIDI track's
	set(group, {{"solo", false}});
	set(audio, {{"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{other, instrument, midi});
	set(audio, {{"solo", false}});
	set(midi, {{"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{group, audio, other});
	CHECK(renderChannel(engine.renderSnapshots().acquire(), midi).notes.size() == 1);
	// Soloing two tracks plays both; a muted one stays silent, though what it plays through is heard. A muted MIDI
	// track's notes play into its strip, whose mute drops them (sequencing_tests.cpp).
	set(other, {{"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{group, audio});
	set(midi, {{"mute", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{group, audio, midi});
	CHECK(renderChannel(engine.renderSnapshots().acquire(), midi).notes.size() == 1);

	run(client, "history.undo", {{"steps", 2}});
	CHECK(channelOf(client, midi).at("mute") == false);
	CHECK(channelOf(client, other).at("solo") == false);
	CHECK(silentOnes() == std::vector<ObjectId>{group, audio, other});
}

TEST_CASE("solo reaches through nested groups and effect channels; solo defeat keeps a channel heard; exclusive solo "
		  "and deactivating all states",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId outer = addTrack(client, {{"type", "group"}});
	const ObjectId inner = addTrack(client, {{"type", "group"}});
	const ObjectId effect = addTrack(client, {{"type", "effect"}});
	const ObjectId grouped = addTrack(client, {{"type", "audio"}});
	const ObjectId direct = addTrack(client, {{"type", "audio"}});
	const ObjectId other = addTrack(client, {{"type", "audio"}});
	const auto channel = [&client](ObjectId trackId) { return channelOf(client, trackId).at("id"); };
	const auto set = [&client, &channel](ObjectId trackId, Json parameters)
	{
		parameters["channel"] = channel(trackId);
		return run(client, "channel.set", parameters).at("channel");
	};
	// grouped -> inner -> outer and effect -> outer; direct and other on the main mix.
	set(inner, {{"output", channel(outer)}});
	set(effect, {{"output", channel(outer)}});
	set(grouped, {{"output", channel(inner)}});
	const std::vector<ObjectId> all = {outer, inner, effect, grouped, direct, other};
	const auto silentOnes = [&engine, &all]
	{
		const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
		std::vector<ObjectId> result;
		for (const ObjectId id : all)
			if (renderChannel(snapshot, id).silent)
				result.push_back(id);
		return result;
	};

	// Down through both groups, and up from the outer group to everything that plays into it.
	set(grouped, {{"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{effect, direct, other});
	set(grouped, {{"solo", false}});
	set(outer, {{"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{direct, other});
	set(outer, {{"solo", false}});
	// A soloed effect channel keeps the group it plays through, not that group's other sources.
	set(effect, {{"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{inner, grouped, direct, other});
	set(effect, {{"solo", false}});

	// Solo defeat (reference manual p. 466): the channel and where it plays through stay heard; alone it changes
	// nothing.
	CHECK(set(effect, {{"soloDefeat", true}}).at("soloDefeat") == true);
	CHECK(silentOnes().empty());
	set(direct, {{"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{inner, grouped, other});

	// Exclusive solo turns the others' solo off, only with solo turning on.
	set(other, {{"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{inner, grouped});
	set(grouped, {{"exclusive", true}});
	set(grouped, {{"solo", false}, {"exclusive", true}});
	CHECK(channelOf(client, direct).at("solo") == true);
	CHECK(channelOf(client, other).at("solo") == true);
	set(grouped, {{"solo", true}, {"exclusive", true}});
	CHECK(channelOf(client, direct).at("solo") == false);
	CHECK(channelOf(client, other).at("solo") == false);
	CHECK(silentOnes() == std::vector<ObjectId>{direct, other});

	// Deactivate all solo states, with solo defeat, in one undo step.
	set(direct, {{"mute", true}});
	const Json cleared = run(client, "channel.deactivateAll", {{"state", "solo"}});
	CHECK(cleared.at("channels") == Json::array({channel(effect), channel(grouped)}));
	CHECK(channelOf(client, effect).at("soloDefeat") == false);
	CHECK(silentOnes() == std::vector<ObjectId>{direct});
	CHECK(run(client, "channel.deactivateAll", {{"state", "mute"}}).at("channels") == Json::array({channel(direct)}));
	CHECK(silentOnes().empty());
	run(client, "history.undo", {{"steps", 2}});
	CHECK(channelOf(client, grouped).at("solo") == true);
	CHECK(channelOf(client, effect).at("soloDefeat") == true);
	CHECK(channelOf(client, direct).at("mute") == true);
	CHECK(run(client, "channel.deactivateAll", {{"state", "listen"}}).at("channels").empty());
	CHECK_THAT(reject(client, "channel.deactivateAll", {{"state", "monitor"}}), ContainsSubstring("state"));
}

TEST_CASE("Group Channels: Mute Sources as well mutes and unmutes the channels directly routed to a group", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const ObjectId group = addTrack(client, {{"type", "group"}});
	const ObjectId folder = addTrack(client, {{"type", "folder"}, {"groupChannel", true}});
	const ObjectId direct = addTrack(client, {{"type", "audio"}});
	const ObjectId inner = addTrack(client, {{"type", "group"}});
	const ObjectId indirect = addTrack(client, {{"type", "audio"}});
	const ObjectId inside = addTrack(client, {{"type", "audio"}, {"parent", folder}});
	const ObjectId otherGroup = addTrack(client, {{"type", "group"}});
	const ObjectId other = addTrack(client, {{"type", "audio"}});
	const auto channel = [&client](ObjectId trackId) { return channelOf(client, trackId).at("id").get<ObjectId>(); };
	const auto set = [&client](ObjectId id, Json parameters)
	{
		parameters["channel"] = id;
		return run(client, "channel.set", std::move(parameters)).at("channel");
	};
	const auto muteOf = [&client](ObjectId trackId) { return channelOf(client, trackId).at("mute").get<bool>(); };
	// direct and inner play into group; indirect into inner; inside plays into the folder's group channel; other into
	// otherGroup.
	set(channel(direct), {{"output", channel(group)}});
	set(channel(inner), {{"output", channel(group)}});
	set(channel(indirect), {{"output", channel(inner)}});
	set(channel(other), {{"output", channel(otherGroup)}});
	CHECK(channelOf(client, inside).at("output") == channel(folder));
	const auto sortedChannels = [](std::vector<ObjectId> ids)
	{
		std::sort(ids.begin(), ids.end());
		return ids;
	};
	const std::vector<ObjectId> mutedIds = sortedChannels({channel(group), channel(direct), channel(inner)});
	const auto drainChanged = [&listener, &sortedChannels]
	{
		std::vector<ObjectId> ids;
		while (const auto message = listener.poll())
			if (const auto* event = std::get_if<Event>(&*message); event != nullptr && event->name == "channel.changed")
				ids.push_back(event->data.at("channel").at("id").get<ObjectId>());
		return sortedChannels(std::move(ids));
	};
	drainChanged();

	// Off by default: muting a group leaves its channels' mute states alone.
	CHECK(run(client, "settings.get", {{"key", "audio.groupMuteSources"}}).at("value") == false);
	set(channel(group), {{"mute", true}});
	CHECK(!muteOf(direct));
	CHECK(!muteOf(inner));
	set(channel(group), {{"mute", false}});
	CHECK(!muteOf(direct));
	// A source muted before is not unmuted with the preference off either.
	set(channel(direct), {{"mute", true}});
	set(channel(group), {{"mute", true}});
	set(channel(group), {{"mute", false}});
	CHECK(muteOf(direct));
	set(channel(direct), {{"mute", false}});
	drainChanged();

	// On: muting the group mutes the channels directly routed to it in the same undo step and announces them.
	// Channels routed indirectly, other groups and folders routed elsewhere stay as they are.
	run(client, "settings.set", {{"key", "audio.groupMuteSources"}, {"value", true}});
	drainChanged();
	const auto steps = [&client] { return run(client, "history.get").at("steps").size(); };
	const size_t before = steps();
	set(channel(group), {{"mute", true}});
	CHECK(steps() == before + 1);
	CHECK(muteOf(group));
	CHECK(muteOf(direct));
	CHECK(muteOf(inner));
	CHECK(!muteOf(indirect));
	CHECK(!muteOf(inside));
	CHECK(!muteOf(otherGroup));
	CHECK(!muteOf(other));
	CHECK(drainChanged() == mutedIds);

	// Unmuting the group unmutes the directly routed channels, including one muted beforehand.
	set(channel(direct), {{"mute", true}});
	set(channel(group), {{"mute", false}});
	CHECK(!muteOf(group));
	CHECK(!muteOf(direct));
	CHECK(!muteOf(inner));
	drainChanged();

	// A folder with a group channel behaves as a group channel.
	set(channel(folder), {{"mute", true}});
	CHECK(muteOf(inside));
	CHECK(!muteOf(direct));
	set(channel(folder), {{"mute", false}});
	CHECK(!muteOf(inside));
	drainChanged();

	// Another group's mute reaches only its own sources.
	set(channel(otherGroup), {{"mute", true}});
	CHECK(muteOf(other));
	CHECK(!muteOf(direct));
	set(channel(otherGroup), {{"mute", false}});
	CHECK(!muteOf(other));
	drainChanged();

	// Undo and redo restore every channel's state and announce the channels that changed.
	set(channel(group), {{"mute", true}});
	REQUIRE(muteOf(direct));
	REQUIRE(muteOf(inner));
	drainChanged();
	run(client, "history.undo");
	CHECK(!muteOf(group));
	CHECK(!muteOf(direct));
	CHECK(!muteOf(inner));
	CHECK(drainChanged() == mutedIds);
	run(client, "history.redo");
	CHECK(muteOf(group));
	CHECK(muteOf(direct));
	CHECK(muteOf(inner));
	CHECK(drainChanged() == mutedIds);
}

TEST_CASE("a folder without a group channel mutes and solos the tracks inside it (#2726)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId folder = addTrack(client, {{"type", "folder"}});
	const ObjectId inside = addTrack(client, {{"type", "audio"}, {"parent", folder}});
	const ObjectId midi = addTrack(client, {{"type", "midi"}, {"parent", folder}});
	const ObjectId nested = addTrack(client, {{"type", "folder"}, {"parent", folder}, {"groupChannel", true}});
	const ObjectId deep = addTrack(client, {{"type", "audio"}, {"parent", nested}});
	const ObjectId outside = addTrack(client, {{"type", "audio"}});
	const ObjectId other = addTrack(client, {{"type", "audio"}});
	const std::vector<ObjectId> all = {inside, midi, nested, deep, outside, other};
	const auto silentOnes = [&engine, &all]
	{
		const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
		std::vector<ObjectId> result;
		for (const ObjectId id : all)
			if (renderChannel(snapshot, id).silent)
				result.push_back(id);
		return result;
	};
	const auto steps = [&client] { return run(client, "history.get").at("steps").size(); };
	CHECK(track(client, folder).at("mute") == false);
	CHECK(track(client, folder).at("solo") == false);

	// Mute: everything inside, nested folders too, and the tracks' own buttons stay as they are, in one undo step.
	size_t before = steps();
	CHECK(run(client, "track.set", {{"track", folder}, {"mute", true}}).at("track").at("mute") == true);
	CHECK(steps() == before + 1);
	CHECK(silentOnes() == std::vector<ObjectId>{inside, midi, nested, deep});
	CHECK(channelOf(client, inside).at("mute") == false);
	CHECK(channelOf(client, deep).at("mute") == false);
	run(client, "track.set", {{"track", folder}, {"mute", false}});
	CHECK(silentOnes().empty());
	CHECK(channelOf(client, inside).at("mute") == false);

	// Solo: the tracks inside stay heard and the others are silent; another track can be soloed too, and a track
	// with solo defeat stays heard.
	before = steps();
	CHECK(run(client, "track.set", {{"track", folder}, {"solo", true}}).at("track").at("solo") == true);
	CHECK(steps() == before + 1);
	CHECK(silentOnes() == std::vector<ObjectId>{outside, other});
	run(client, "channel.set", {{"channel", channelOf(client, other).at("id")}, {"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{outside});
	run(client, "channel.set", {{"channel", channelOf(client, other).at("id")}, {"solo", false}});
	run(client, "channel.set", {{"channel", channelOf(client, outside).at("id")}, {"soloDefeat", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{other});
	run(client, "channel.set", {{"channel", channelOf(client, outside).at("id")}, {"soloDefeat", false}});
	// A track inside that is muted stays silent.
	run(client, "channel.set", {{"channel", channelOf(client, inside).at("id")}, {"mute", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{inside, outside, other});
	run(client, "channel.set", {{"channel", channelOf(client, inside).at("id")}, {"mute", false}});
	// With the folder not soloed, a track inside with solo defeat stays heard while another track is soloed.
	run(client, "track.set", {{"track", folder}, {"solo", false}});
	run(client, "channel.set", {{"channel", channelOf(client, other).at("id")}, {"solo", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{inside, midi, nested, deep, outside});
	run(client, "channel.set", {{"channel", channelOf(client, inside).at("id")}, {"soloDefeat", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{midi, nested, deep, outside});
	run(client, "channel.set", {{"channel", channelOf(client, inside).at("id")}, {"soloDefeat", false}});
	run(client, "channel.set", {{"channel", channelOf(client, other).at("id")}, {"solo", false}});
	run(client, "track.set", {{"track", folder}, {"solo", true}});

	// Exclusive solo and Deactivate All Solo States turn the folder's solo off too.
	run(client, "channel.set", {{"channel", channelOf(client, other).at("id")}, {"solo", true}, {"exclusive", true}});
	CHECK(track(client, folder).at("solo") == false);
	CHECK(silentOnes() == std::vector<ObjectId>{inside, midi, nested, deep, outside});
	run(client, "track.set", {{"track", folder}, {"solo", true}});
	run(client, "track.set", {{"track", folder}, {"mute", true}});
	CHECK(run(client, "channel.deactivateAll", {{"state", "solo"}}).at("tracks") == Json::array({folder}));
	CHECK(track(client, folder).at("solo") == false);
	CHECK(track(client, folder).at("mute") == true);
	CHECK(run(client, "channel.deactivateAll", {{"state", "mute"}}).at("tracks") == Json::array({folder}));
	CHECK(track(client, folder).at("mute") == false);
	CHECK(silentOnes().empty());
	run(client, "history.undo");
	CHECK(track(client, folder).at("mute") == true);

	// The state goes to the group channel when the folder gets one, and back when it loses it.
	run(client, "track.set", {{"track", folder}, {"groupChannel", true}});
	CHECK(track(client, folder).at("mute") == false);
	const Json group = channelOf(client, folder);
	CHECK(group.at("mute") == true);
	run(client, "track.set", {{"track", folder}, {"groupChannel", false}});
	CHECK(track(client, folder).at("mute") == true);

	// Only folders without a group channel have their own buttons.
	CHECK_THAT(reject(client, "track.set", {{"track", inside}, {"mute", true}}), ContainsSubstring("folder"));
	CHECK_THAT(reject(client, "track.set", {{"track", nested}, {"solo", true}}), ContainsSubstring("group channel"));

	// Undone and redone.
	run(client, "track.set", {{"track", folder}, {"solo", true}});
	run(client, "history.undo");
	CHECK(track(client, folder).at("solo") == false);
	run(client, "history.redo");
	CHECK(track(client, folder).at("solo") == true);

	// A muted folder wins over the mute lanes of the tracks inside it, a nested folder's group channel's too; an
	// unmuted folder leaves them playing.
	run(client, "track.set", {{"track", folder}, {"solo", false}, {"mute", false}});
	for (const ObjectId id : {inside, nested})
	{
		const ObjectId lane = run(client, "automationLane.add", {{"track", id}, {"target", {{"type", "mute"}}}})
								  .at("lane")
								  .at("id")
								  .get<ObjectId>();
		run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}}}});
	}
	CHECK(silentOnes().empty());
	run(client, "track.set", {{"track", folder}, {"mute", true}});
	CHECK(silentOnes() == std::vector<ObjectId>{inside, midi, nested, deep});
	for (const RenderAutomationLane& lane : renderChannel(engine.renderSnapshots().acquire(), inside).automation)
		CHECK(lane.target.type != AutomationTargetType::Mute);
	run(client, "track.set", {{"track", folder}, {"mute", false}});
	CHECK(silentOnes().empty());
}

TEST_CASE("listening channels feed the listen bus; MIDI channels can't listen", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	const ObjectId group = addTrack(client, {{"type", "group"}});
	const ObjectId midi = addTrack(client, {{"type", "midi"}});
	const auto channel = [&client](ObjectId trackId) { return channelOf(client, trackId).at("id"); };
	REQUIRE(client.call("plugin.insert", {{"channel", channel(audio)}, {"plugin", "builtin:eq"}}).ok());
	// The listen bus nodes, each with the channels it receives through their listen nodes: their faders' nodes, also
	// behind plugin slots.
	const auto listenBusses = [&client]
	{
		std::vector<std::vector<Json>> busses;
		const Json graph = run(client, "graph.get");
		const Json& nodes = graph.at("nodes");
		for (const Json& node : nodes)
			if (node.at("kind") == "listenBus")
			{
				std::vector<Json>& received = busses.emplace_back();
				for (const Json& input : node.at("audioInputs"))
				{
					const Json& listen = nodes.at(input.get<size_t>());
					CHECK(listen.at("kind") == "listen");
					REQUIRE(listen.at("audioInputs").size() == 1);
					const Json& from = nodes.at(listen.at("audioInputs")[0].get<size_t>());
					CHECK(from.at("kind") == "channel");
					received.push_back(from.at("object"));
				}
			}
		return busses;
	};
	CHECK(channelOf(client, audio).at("listen") == false);
	CHECK(listenBusses().empty());
	for (const ObjectId trackId : {audio, group})
		CHECK(
			run(client, "channel.set", {{"channel", channel(trackId)}, {"listen", true}}).at("channel").at("listen") ==
			true);
	CHECK(renderChannel(engine.renderSnapshots().acquire(), audio).listen);
	CHECK(listenBusses() == std::vector<std::vector<Json>>{{channel(audio), channel(group)}});
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", channel(midi)}, {"listen", true}}), ContainsSubstring("MIDI"));
	CHECK(run(client, "channel.deactivateAll", {{"state", "listen"}}).at("channels") ==
		Json::array({channel(audio), channel(group)}));
	CHECK(listenBusses().empty());
}

TEST_CASE("disabled tracks play nothing; only audio, instrument and MIDI tracks can be disabled", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = addTrack(client, {{"type", "audio"}});
	run(client, "audioEvent.add", {{"track", audio}, {"clip", addClip(client)}, {"position", 0}});
	CHECK(track(client, audio).at("enabled") == true);
	CHECK(renderChannel(engine.renderSnapshots().acquire(), audio).audioEvents.size() == 1);

	CHECK(run(client, "track.set", {{"track", audio}, {"enabled", false}}).at("track").at("enabled") == false);
	{
		const RenderChannel& disabled = renderChannel(engine.renderSnapshots().acquire(), audio);
		CHECK(disabled.silent);
		CHECK(disabled.audioEvents.empty());
	}
	// A disabled track keeps its events and channel settings.
	CHECK(run(client, "project.get").at("audioEvents").size() == 1);

	for (const char* type : {"instrument", "midi"})
	{
		const ObjectId id = addTrack(client, {{"type", type}});
		run(client, "track.set", {{"track", id}, {"enabled", false}});
		CHECK(renderChannel(engine.renderSnapshots().acquire(), id).silent);
	}
	for (const char* type : {"group", "effect", "folder", "marker", "ruler"})
	{
		INFO(type);
		const ObjectId id = addTrack(client, {{"type", type}});
		CHECK_THAT(reject(client, "track.set", {{"track", id}, {"enabled", false}}), ContainsSubstring("disabled"));
		run(client, "track.remove", {{"track", id}});
	}
	run(client, "history.undo", {{"steps", 15}});
	CHECK(track(client, audio).at("enabled") == true);
	CHECK(renderChannel(engine.renderSnapshots().acquire(), audio).audioEvents.size() == 1);
}

TEST_CASE("track.duplicate copies a track below it with its channel, events, parts and automation", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId first = addTrack(client, {{"type", "audio"}});
	const ObjectId audio = addTrack(client, {{"type", "audio"}, {"name", "Guitar"}, {"color", "#c03040"}});
	const ObjectId last = addTrack(client, {{"type", "audio"}});
	run(client, "channel.set", {{"channel", channelOf(client, audio).at("id")}, {"volume", -6.0}, {"mute", true}});
	run(client, "audioEvent.add", {{"track", audio}, {"clip", addClip(client)}, {"position", 480}});
	const ObjectId lane = run(client, "automationLane.add", {{"track", audio}, {"target", {{"type", "pan"}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.5}}}}});

	const Json copy = run(client, "track.duplicate", {{"track", audio}}).at("track");
	const auto copyId = copy.at("id").get<ObjectId>();
	Json project = run(client, "project.get");
	REQUIRE(project.at("tracks").size() == 4);
	CHECK(project.at("tracks")[0].at("id") == first);
	CHECK(project.at("tracks")[1].at("id") == audio);
	CHECK(project.at("tracks")[2].at("id") == copyId);
	CHECK(project.at("tracks")[3].at("id") == last);
	CHECK(copy.at("name") == "Guitar");
	CHECK(copy.at("color") == "#c03040");
	const Json channel = channelOf(client, copyId);
	CHECK(channel.at("id") != channelOf(client, audio).at("id"));
	CHECK(channel.at("track") == copyId);
	CHECK(channel.at("volume") == -6.0);
	CHECK(channel.at("mute") == true);
	CHECK(channel.at("input") == channelOf(client, audio).at("input"));
	REQUIRE(project.at("audioEvents").size() == 2);
	CHECK(project.at("audioEvents")[1].at("track") == copyId);
	CHECK(project.at("audioEvents")[1].at("position") == 480);
	CHECK(project.at("audioEvents")[1].at("clip") == project.at("audioEvents")[0].at("clip"));
	REQUIRE(project.at("automation").size() == 2);
	CHECK(project.at("automation")[1].at("track") == copyId);
	CHECK(project.at("automation")[1].at("points")[0].at("value") == 0.5);
	CHECK(project.at("automation")[1].at("points")[0].at("id") != project.at("automation")[0].at("points")[0].at("id"));

	// A MIDI part's notes get ids of their own.
	const ObjectId instrument = addTrack(client, {{"type", "instrument"}});
	const ObjectId part =
		run(client, "midiPart.add", {{"track", instrument}, {"position", 0}, {"length", g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 100}, {"pitch", 60}, {"velocity", 0.5}}}}});
	run(client, "track.duplicate", {{"track", instrument}});
	project = run(client, "project.get");
	REQUIRE(project.at("midiParts").size() == 2);
	const Json& original = project.at("midiParts")[0];
	const Json& duplicate = project.at("midiParts")[1];
	CHECK(duplicate.at("id") != original.at("id"));
	CHECK(duplicate.at("track") != original.at("track"));
	REQUIRE(duplicate.at("notes").size() == 1);
	CHECK(duplicate.at("notes")[0].at("pitch") == 60);
	CHECK(duplicate.at("notes")[0].at("id") != original.at("notes")[0].at("id"));

	// A folder comes with its tracks, which play through the new folder's group channel; one undo removes it all.
	const ObjectId folder = addTrack(client, {{"type", "folder"}, {"groupChannel", true}, {"name", "Band"}});
	addTrack(client, {{"type", "audio"}, {"parent", folder}});
	const size_t before = run(client, "project.get").at("tracks").size();
	const auto folderCopy = run(client, "track.duplicate", {{"track", folder}}).at("track").at("id").get<ObjectId>();
	project = run(client, "project.get");
	REQUIRE(project.at("tracks").size() == before + 2);
	const Json& inside = project.at("tracks")[before + 1];
	CHECK(project.at("tracks")[before].at("id") == folderCopy);
	CHECK(inside.at("parent") == folderCopy);
	CHECK(channelOf(client, inside.at("id").get<ObjectId>()).at("output") == channelOf(client, folderCopy).at("id"));
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("tracks").size() == before);

	// Marker tracks stay within their limit.
	const ObjectId markers = addTrack(client, {{"type", "marker"}});
	run(client, "marker.add", {{"track", markers}, {"position", 0}});
	run(client, "track.duplicate", {{"track", markers}});
	CHECK(run(client, "project.get").at("markers").size() == 2);
	for (int i = 2; i < 10; ++i)
		addTrack(client, {{"type", "marker"}});
	CHECK_THAT(reject(client, "track.duplicate", {{"track", markers}}), ContainsSubstring("at most"));
}
