// SPDX-License-Identifier: GPL-3.0-or-later
// Routes to plugins' side-chain inputs (#74, reference manual pp. 559, 996-997): a channel's output, a direct routing
// slot or a send with a plugin's slot, or a hosted instrument's channel, as its destination.
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/time/tempomap.h"
#include "testutils/commandholds.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	struct Added
	{
		ObjectId track = 0;
		ObjectId channel = 0;
	};

	Added addTrack(Client& client, const char* type)
	{
		const Json added = run(client, "track.add", {{"type", type}});
		return {added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
	}

	ObjectId insert(Client& client, ObjectId channel, const char* plugin)
	{
		return run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	}

	Json channelOf(const Json& project, ObjectId id)
	{
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return channel;
		return {};
	}

	Json channelOf(Client& client, ObjectId id)
	{
		return channelOf(run(client, "project.get"), id);
	}

	Json send(int number, ObjectId destination, double level = 0.0)
	{
		return Json::array({{{"send", number}, {"destination", destination}, {"on", true}, {"level", level}}});
	}

	Json route(int slot, ObjectId destination)
	{
		return {{"routes", Json::array({{{"slot", slot}, {"destination", destination}}})}};
	}

	// The destinations of a channel's output, second direct routing slot and first send.
	std::vector<ObjectId> destinations(const Json& channel)
	{
		return {channel.at("output").get<ObjectId>(),
			channel.at("directRouting").at("routes").at(1).at("destination").get<ObjectId>(),
			channel.at("sends").at(0).at("destination").get<ObjectId>()};
	}

	// The kinds and objects of the nodes that reach the side-chain inputs of the first node of a kind with an object.
	std::vector<std::pair<std::string, ObjectId>> sideChainSources(Client& client, const char* kind, ObjectId object)
	{
		std::vector<std::pair<std::string, ObjectId>> sources;
		const Json nodes = run(client, "graph.get").at("nodes");
		for (const Json& node : nodes)
			if (node.at("kind") == kind && node.at("object") == object)
			{
				for (const Json& input : node.at("sideChainInputs"))
				{
					CHECK(input.at("input") == 0);
					const Json& from = nodes.at(input.at("from").get<size_t>());
					sources.emplace_back(from.at("kind").get<std::string>(), from.at("object").get<ObjectId>());
				}
				break;
			}
		return sources;
	}

	void registerPlugin(Engine& engine, const std::string& name, const char* feature)
	{
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = "test:" + name;
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test." + name;
		descriptor.name = "GNUbase Test " + name;
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {feature};
		engine.pluginManager().noteLoaded({"test:" + name, "", "GNUbase"}, descriptor);
	}

	using Sources = std::vector<std::pair<std::string, ObjectId>>;

	// Gives a track a lane that keeps a direct routing slot on.
	void automateRoute(Client& client, ObjectId track, int slot)
	{
		const Json lane = run(client, "automationLane.add",
			{{"track", track}, {"target", {{"type", "directRoute"}, {"number", slot}}}, {"read", true}})
							  .at("lane")
							  .at("id");
		run(client, "automationPoint.add",
			{{"lane", lane}, {"points", Json::array({{{"position", 0}, {"value", 1.0}}})}});
	}

#ifndef GNUBASE_NO_TEST_PLUGINS
	Json waitForSideChainPlugin(Client& client, ObjectId slot)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		for (;;)
		{
			Json info = run(client, "plugin.sideChainRouting", {{"slot", slot}});
			if (info.at("status") == "active")
			{
				// A side chain that was connected while the plugin loaded restarts it now: wait for that, too.
				run(client, "audio.updatePlugins");
				info = run(client, "plugin.sideChainRouting", {{"slot", slot}});
				if (info.at("status") == "active")
					return info;
			}
			CAPTURE(slot, info);
			REQUIRE(info.at("status") == "loading");
			REQUIRE(std::chrono::steady_clock::now() < deadline);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}

	// Puts an event of a constant 0.5 at the start of a track, which gets the linear time base; returns the event.
	ObjectId addConstant(Client& client, const gnubase::test::TempDir& dir, ObjectId track, size_t frames)
	{
		run(client, "track.set", {{"track", track}, {"timeBase", "linear"}});
		gnubase::test::Audio audio;
		audio.channels = 2;
		audio.samples.assign(2 * frames, 0.5f);
		const std::filesystem::path file = dir.path() / ("constant" + std::to_string(track) + ".wav");
		gnubase::test::writeWav(file, audio);
		const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
		const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
		return run(client, "audioEvent.add",
			{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", frames}})
			.at("event")
			.at("id")
			.get<ObjectId>();
	}

	// Live blocks wait for the plugin hosts as offline ones do, so that a busy machine makes none of them silent.
	void waitForHosts(Engine& engine)
	{
		gnubase::plugin::remote::Deadlines patient;
		patient.realtimeMinimum = patient.offline;
		patient.realtimeMaximum = patient.offline;
		engine.pluginHosts().setDeadlines(patient);
	}

	// The samples of the file that a finished track.renderInPlace job made, two channels interleaved.
	std::vector<float> renderedFile(Client& client, const Json& job)
	{
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		std::string path;
		const Json project = run(client, "project.get");
		for (const Json& media : project.at("media"))
			if (media.at("id") == job.at("result").at("media").at(0))
				path = media.at("path").get<std::string>();
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
		REQUIRE(reader->info().channels == 2);
		const auto frames = static_cast<size_t>(reader->info().frames);
		std::vector<float> samples(frames * 2);
		REQUIRE(reader->read(samples.data(), frames) == frames);
		return samples;
	}
#endif
}

TEST_CASE("an output, a direct route and a send go to an insert's side-chain input", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Added source = addTrack(client, "effect");
	const Added other = addTrack(client, "effect");
	const Added host = addTrack(client, "audio");
	const ObjectId first = insert(client, host.channel, "builtin:gainPan");
	const ObjectId second = insert(client, host.channel, "builtin:gainPan");

	// Each reaches the plugin's node by its side-chain input, not the channel's audio inputs.
	run(client, "channel.set", {{"channel", source.channel}, {"output", first}});
	CHECK(channelOf(client, source.channel).at("output") == first);
	CHECK(sideChainSources(client, "pluginSlot", first) == Sources{{"channel", source.channel}});
	const Json nodes = run(client, "graph.get").at("nodes");
	for (const Json& node : nodes)
		if (node.at("object") == host.channel && node.at("kind") == "channelSource")
			CHECK(node.at("audioInputs").size() <= 1); // the track's input bus alone
	run(client, "channel.set", {{"channel", source.channel}, {"output", 0}});
	run(client, "channel.set", {{"channel", source.channel}, {"sends", send(1, first)}});
	CHECK(sideChainSources(client, "pluginSlot", first) == Sources{{"send", source.channel}});
	Json summing = route(2, second);
	summing["summing"] = true;
	summing["routes"][0]["active"] = true;
	run(client, "channel.set", {{"channel", source.channel}, {"output", first}, {"directRouting", summing}});
	CHECK(sideChainSources(client, "pluginSlot", first) ==
		Sources{{"channel", source.channel}, {"send", source.channel}});
	CHECK(sideChainSources(client, "pluginSlot", second) == Sources{{"channel", source.channel}});

	// A direct routing slot can't repeat another one's plugin, and nothing goes back into the source.
	CHECK_THAT(reject(client, "channel.set", {{"channel", source.channel}, {"directRouting", route(3, first)}}),
		ContainsSubstring("already uses"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", host.channel}, {"output", source.channel}}),
		ContainsSubstring("would make a loop"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", host.channel}, {"output", first}}),
		ContainsSubstring("would make a loop"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", host.channel}, {"sends", send(1, second)}}),
		ContainsSubstring("would make a loop"));
	// Nor is it an audio track's input or a bus's parent.
	CHECK_THAT(reject(client, "channel.set", {{"channel", host.channel}, {"input", first}}),
		ContainsSubstring("input must be"));

	// The channels connected to the source count the plugin's, as removing empty tracks does.
	CHECK(run(client, "track.removeEmpty").at("tracks").empty());

	// It is saved, in GNUbase's entry alone: DAWproject has no such routing.
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "routes.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	const std::string xml = gnubase::test::readZip(file).at("project.xml");
	CHECK(xml.find("destination=\"c" + std::to_string(first)) == std::string::npos);
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const std::vector<ObjectId> routed{first, second, first};
	CHECK(destinations(channelOf(client, source.channel)) == routed);

	// A hand-edited route that would close a loop is dropped, as is one to a plugin that isn't there.
	Json bad = saved;
	for (Json& channel : bad.at("channels"))
	{
		if (channel.at("id") == host.channel)
			channel["output"] = source.channel;
		if (channel.at("id") == other.channel)
		{
			channel["output"] = 9998;
			channel["sends"][0]["destination"] = 9999;
		}
	}
	const Project loaded = projectFromJson(bad);
	CHECK(loaded.channels.at(source.channel).output == 0);
	CHECK(loaded.channels.at(source.channel).sends[0].destination == 0);
	CHECK(loaded.channels.at(source.channel).directRouting.destinations[0] == 0);
	CHECK(loaded.channels.at(other.channel).output == 0);
	CHECK(loaded.channels.at(other.channel).sends[0].destination == 0);

	// Moving the plugin within its channel keeps the routes; to another channel, or removing it, loses them
	// (p. 558), in one undo step.
	run(client, "plugin.move", {{"slot", first}, {"index", 1}});
	CHECK(destinations(channelOf(client, source.channel)) == routed);
	run(client, "plugin.move", {{"slot", first}, {"channel", other.channel}, {"index", 0}});
	CHECK(destinations(channelOf(client, source.channel)) == std::vector<ObjectId>{0, second, 0});
	run(client, "history.undo");
	CHECK(destinations(channelOf(client, source.channel)) == routed);
	run(client, "plugin.remove", {{"slot", second}});
	CHECK(destinations(channelOf(client, source.channel)) == std::vector<ObjectId>{first, 0, first});
	run(client, "history.undo");
	run(client, "track.remove", {{"track", host.track}});
	CHECK(destinations(channelOf(client, source.channel)) == std::vector<ObjectId>{0, 0, 0});
	run(client, "history.undo");
	CHECK(destinations(channelOf(client, source.channel)) == routed);
	CHECK_THAT(reject(client, "channel.set", {{"channel", source.channel}, {"sends", send(1, 9999)}}),
		ContainsSubstring("side-chain input"));
}

TEST_CASE("an automated direct route goes to an insert's side-chain input", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Added player = addTrack(client, "instrument");
	const Added host = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", player.channel}, {"instrument", "testSynth"}});
	const ObjectId slot = insert(client, host.channel, "builtin:gainPan");
	run(client, "channel.set", {{"channel", player.channel}, {"directRouting", route(2, slot)}});
	automateRoute(client, player.track, 2);
	CHECK(sideChainSources(client, "pluginSlot", slot) == Sources{{"directRoute", player.channel}});

	// The host's MIDI plays the player, and leaves it before the insert: that is no loop.
	run(client, "channel.set",
		{{"channel", host.channel},
			{"midiSends", {{"slots", Json::array({{{"effect", "transformer"}, {"output", player.channel}}})}}}});
	CHECK(sideChainSources(client, "pluginSlot", slot) == Sources{{"directRoute", player.channel}});
}

TEST_CASE("an output and a send go to a hosted instrument's side-chain input", "[unit]")
{
	Engine engine;
	registerPlugin(engine, "sidechaininstrument", "instrument");
	registerPlugin(engine, "synth", "instrument");
	Client client(engine);
	const Added source = addTrack(client, "audio");
	const Added instrument = addTrack(client, "instrument");
	const Added midi = addTrack(client, "midi");
	run(client, "channel.set", {{"channel", midi.channel}, {"output", instrument.channel}});

	// A built-in instrument has no side-chain input.
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "testSynth"}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", source.channel}, {"output", instrument.channel}}),
		ContainsSubstring("side-chain input"));
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "test:sidechaininstrument"}});
	run(client, "channel.set",
		{{"channel", source.channel}, {"output", instrument.channel}, {"sends", send(1, instrument.channel)}});
	CHECK(sideChainSources(client, "channel", instrument.channel) ==
		Sources{{"channel", source.channel}, {"send", source.channel}});
	// With an insert the instrument runs on the channel's source node.
	insert(client, instrument.channel, "builtin:gainPan");
	CHECK(sideChainSources(client, "channelSource", instrument.channel) ==
		Sources{{"channel", source.channel}, {"send", source.channel}});

	// Another instrument loses the audio routes, not the MIDI track's.
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "test:synth"}});
	CHECK(destinations(channelOf(client, source.channel)) == std::vector<ObjectId>{0, 0, 0});
	CHECK(channelOf(client, midi.channel).at("output") == instrument.channel);
}

TEST_CASE("turning a folder's group channel off removes its plugins and the routes to them", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json folder = run(client, "track.add", {{"type", "folder"}, {"groupChannel", true}});
	const Added source = addTrack(client, "audio");
	const ObjectId slot = insert(client, folder.at("channel").at("id").get<ObjectId>(), "builtin:gainPan");
	run(client, "channel.set", {{"channel", source.channel}, {"output", slot}});
	run(client, "track.set", {{"track", folder.at("track").at("id")}, {"groupChannel", false}});
	const Json project = run(client, "project.get");
	CHECK(channelOf(project, source.channel).at("output") == 0);
	CHECK(project.at("slots").empty());
	CHECK(toJson(projectFromJson(project)) == project);
}

TEST_CASE("imported tracks keep the routes to the side-chain inputs of plugins that came along", "[unit]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "song.dawproject").u8string();
	Engine engine;
	Client client(engine);
	const Added source = addTrack(client, "audio");
	const Added host = addTrack(client, "audio");
	const ObjectId first = insert(client, host.channel, "builtin:gainPan");
	const ObjectId second = insert(client, host.channel, "builtin:gainPan");
	run(client, "channel.set",
		{{"channel", source.channel}, {"output", first}, {"sends", send(1, second)},
			{"directRouting", route(2, second)}});
	run(client, "project.save", {{"path", file}});
	const auto audioChannels = [](const Json& project)
	{
		std::vector<Json> channels;
		for (const Json& track : project.at("tracks"))
			channels.push_back(channelOf(project, track.at("channel").get<ObjectId>()));
		return channels;
	};

	// Both tracks, into a project whose ids differ.
	run(client, "project.new");
	addTrack(client, "group");
	run(client, "track.import", {{"path", file}});
	const std::vector<Json> both = audioChannels(run(client, "project.get"));
	REQUIRE(both.size() == 3);
	const Json slots = both[2].at("slots");
	REQUIRE(slots.size() == 2);
	CHECK(destinations(both[1]) ==
		std::vector<ObjectId>{slots[0].get<ObjectId>(), slots[1].get<ObjectId>(), slots[1].get<ObjectId>()});

	// Without the plugin's track the output is the main mix again and the others have no destination.
	run(client, "project.new");
	run(client, "track.import", {{"path", file}, {"tracks", Json::array({source.track})}});
	const Json alone = run(client, "project.get");
	const std::vector<Json> one = audioChannels(alone);
	REQUIRE(one.size() == 1);
	ObjectId mainMix = 0;
	for (const Json& bus : alone.at("busses"))
		if (bus.at("direction") == "output")
			mainMix = bus.at("id").get<ObjectId>();
	CHECK(destinations(one[0]) == std::vector<ObjectId>{mainMix, 0, 0});
}

TEST_CASE("a route or a side-chain source can't close a loop with the MIDI a channel sends", "[unit]")
{
	Engine engine;
	registerPlugin(engine, "sidechaininstrument", "instrument");
	Client client(engine);
	const Added host = addTrack(client, "instrument");
	const Added player = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", host.channel}, {"instrument", "test:sidechaininstrument"}});
	run(client, "channel.set", {{"channel", player.channel}, {"instrument", "testSynth"}});
	const auto midiSend = [&](ObjectId output)
	{
		const Json slot = output == 0 ? Json{{"effect", ""}} : Json{{"effect", "transformer"}, {"output", output}};
		return Json{{"channel", host.channel}, {"midiSends", {{"slots", Json::array({slot})}}}};
	};
	const Json source = Json::array({{{"channel", player.channel}}});
	const Json output = {{"channel", player.channel}, {"output", host.channel}};
	const Json sideChain = {{"channel", host.channel}, {"sideChain", source}};

	// The host's MIDI plays the player, so the player's audio can't go into the host's instrument.
	run(client, "channel.set", midiSend(player.channel));
	CHECK_THAT(reject(client, "channel.set", output), ContainsSubstring("would make a loop"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", player.channel}, {"sends", send(1, host.channel)}}),
		ContainsSubstring("would make a loop"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", player.channel}, {"directRouting", route(2, host.channel)}}),
		ContainsSubstring("would make a loop"));
	CHECK_THAT(reject(client, "instrument.setSideChain", sideChain), ContainsSubstring("would make a loop"));
	run(client, "graph.get");

	// Nor the other way around.
	run(client, "channel.set", midiSend(0));
	run(client, "channel.set", output);
	CHECK_THAT(reject(client, "channel.set", midiSend(player.channel)), ContainsSubstring("would make a loop"));
	run(client, "channel.set", {{"channel", player.channel}, {"output", 0}});
	run(client, "instrument.setSideChain", sideChain);
	CHECK_THAT(reject(client, "channel.set", midiSend(player.channel)), ContainsSubstring("would make a loop"));
	run(client, "graph.get");
	run(client, "instrument.setSideChain", {{"channel", host.channel}, {"sideChain", nullptr}});

	// The host's inserts come after the MIDI it sends: the player's audio can go into those.
	const ObjectId slot = insert(client, host.channel, "builtin:gainPan");
	run(client, "channel.set", midiSend(player.channel));
	run(client, "channel.set", {{"channel", player.channel}, {"output", slot}});
	run(client, "plugin.set", {{"slot", slot}, {"sideChain", source}});
	CHECK(sideChainSources(client, "pluginSlot", slot).size() == 2);
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);
	run(client, "channel.set", midiSend(0));
	run(client, "channel.set", midiSend(player.channel));
	run(client, "graph.get");
}

TEST_CASE("a drum sound's instrument output that would close a loop with a side-chain route is left out", "[unit]")
{
	Engine engine;
	registerPlugin(engine, "sidechaininstrument", "instrument");
	Client client(engine);
	const Added host = addTrack(client, "instrument");
	const Added player = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", host.channel}, {"instrument", "test:sidechaininstrument"}});
	run(client, "channel.set", {{"channel", player.channel}, {"instrument", "testSynth"}});
	const Json map = run(client, "drumMap.add").at("map").at("id");
	run(client, "track.set", {{"track", host.track}, {"drumMap", map}});
	const auto soundTo = [&](const std::string& output)
	{ run(client, "drumMap.set", {{"map", map}, {"sounds", Json::array({{{"pitch", 36}, {"output", output}}})}}); };
	const auto soundOutputs = [&]
	{
		const Json nodes = run(client, "graph.get").at("nodes");
		return std::count_if(
			nodes.begin(), nodes.end(), [](const Json& node) { return node.at("kind") == "soundOutput"; });
	};

	// With the sound's output there, the route is refused.
	soundTo(std::to_string(player.channel));
	CHECK(soundOutputs() == 1);
	CHECK_THAT(reject(client, "channel.set", {{"channel", player.channel}, {"output", host.channel}}),
		ContainsSubstring("would make a loop"));
	CHECK_THAT(reject(client, "instrument.setSideChain",
				   {{"channel", host.channel}, {"sideChain", Json::array({{{"channel", player.channel}}})}}),
		ContainsSubstring("would make a loop"));

	// A map changes on its own, so with the route there it is the sound that doesn't play. The route stays, also in
	// the file.
	soundTo("");
	run(client, "channel.set", {{"channel", player.channel}, {"output", host.channel}});
	soundTo(std::to_string(player.channel));
	CHECK(soundOutputs() == 0);
	CHECK(sideChainSources(client, "channel", host.channel) == Sources{{"channel", player.channel}});
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);
}

TEST_CASE("a duplicated folder's routes go to the copied plugins' side-chain inputs", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json folder = run(client, "track.add", {{"type", "folder"}}).at("track").at("id");
	const auto inFolder = [&]
	{
		const Json added = run(client, "track.add", {{"type", "audio"}, {"parent", folder}});
		return added.at("channel").at("id").get<ObjectId>();
	};
	const ObjectId source = inFolder();
	const ObjectId host = inFolder();
	const ObjectId first = insert(client, host, "builtin:gainPan");
	const ObjectId second = insert(client, host, "builtin:gainPan");
	run(client, "channel.set",
		{{"channel", source}, {"output", first}, {"sends", send(1, first)}, {"directRouting", route(2, second)}});

	const Json copy = run(client, "track.duplicate", {{"track", folder}}).at("track");
	const Json project = run(client, "project.get");
	std::vector<Json> copied;
	for (const Json& track : project.at("tracks"))
		if (track.at("parent") == copy.at("id"))
			copied.push_back(channelOf(project, track.at("channel").get<ObjectId>()));
	REQUIRE(copied.size() == 2);
	const std::vector<ObjectId> slots = copied[1].at("slots").get<std::vector<ObjectId>>();
	REQUIRE(slots.size() == 2);
	CHECK(slots != std::vector<ObjectId>{first, second});
	CHECK(destinations(copied[0]) == std::vector<ObjectId>{slots[0], slots[1], slots[0]});
	CHECK(destinations(channelOf(project, source)) == std::vector<ObjectId>{first, second, first});
}

TEST_CASE("a track fed by a direct route into its plugin isn't empty", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Added source = addTrack(client, "effect");
	const Added host = addTrack(client, "audio");
	const ObjectId slot = insert(client, host.channel, "builtin:gainPan");
	run(client, "channel.set", {{"channel", source.channel}, {"directRouting", route(2, slot)}});
	CHECK(run(client, "track.removeEmpty").at("tracks").empty());
	run(client, "channel.set", {{"channel", source.channel}, {"directRouting", route(2, 0)}});
	CHECK(run(client, "track.removeEmpty").at("tracks") == Json::array({host.track}));
}

TEST_CASE("pasted, recalled and loaded channel settings keep a send to a side-chain input", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Added source = addTrack(client, "audio");
	const Added other = addTrack(client, "audio");
	const Added host = addTrack(client, "audio");
	const ObjectId slot = insert(client, host.channel, "builtin:gainPan");
	const auto sent = [&](ObjectId channel)
	{ return channelOf(client, channel).at("sends").at(0).at("destination").get<ObjectId>(); };
	const auto inputOf = [&](ObjectId channel)
	{ return channelOf(client, channel).at("sends").at(0).value("sideChainInput", 0U); };
	const auto clear = [&](ObjectId channel)
	{
		run(client, "channel.set", {{"channel", channel}, {"sends", send(1, 0)}});
		REQUIRE(sent(channel) == 0);
		REQUIRE(inputOf(channel) == 0);
	};
	Json toSideChain = send(1, slot);
	toSideChain[0]["sideChainInput"] = 1;
	run(client, "channel.set", {{"channel", source.channel}, {"sends", toSideChain}});

	run(client, "channel.copySettings", {{"channel", source.channel}});
	run(client, "channel.pasteSettings", {{"channels", {other.channel}}});
	CHECK(sent(other.channel) == slot);
	CHECK(inputOf(other.channel) == 1);
	// The plugin's own channel can't send into it, and the paste replaces its inserts.
	run(client, "channel.pasteSettings", {{"channels", {host.channel}}});
	CHECK(sent(host.channel) == 0);
	CHECK(inputOf(host.channel) == 0);
	CHECK(sent(source.channel) == 0);
	run(client, "history.undo");
	CHECK(sent(source.channel) == slot);
	CHECK(inputOf(source.channel) == 1);

	const Json snapshot = run(client, "mixer.saveSnapshot").at("snapshot");
	clear(source.channel);
	run(client, "mixer.recallSnapshot", {{"snapshot", snapshot}, {"channels", {source.channel}}});
	CHECK(sent(source.channel) == slot);
	CHECK(inputOf(source.channel) == 1);

	// The snapshot keeps the input in a saved project, and a recall after loading it brings it back.
	const gnubase::test::TempDir dir;
	const std::string projectFile = (dir.path() / "snapshot.dawproject").u8string();
	run(client, "project.save", {{"path", projectFile}});
	run(client, "project.new");
	run(client, "project.load", {{"path", projectFile}});
	CHECK(sent(source.channel) == slot);
	CHECK(inputOf(source.channel) == 1);
	clear(source.channel);
	run(client, "mixer.recallSnapshot", {{"snapshot", snapshot}, {"channels", {source.channel}}});
	CHECK(sent(source.channel) == slot);
	CHECK(inputOf(source.channel) == 1);

	const std::string file = (dir.path() / "channels.mcs").u8string();
	run(client, "mixer.saveChannels", {{"channels", {source.channel}}, {"path", file}});
	clear(source.channel);
	run(client, "mixer.loadChannels", {{"channels", {source.channel}}, {"path", file}});
	CHECK(sent(source.channel) == slot);
	CHECK(inputOf(source.channel) == 1);
	// The slot's id alone doesn't make it the plugin: its track has another name now.
	run(client, "track.set", {{"track", host.track}, {"name", "Renamed"}});
	run(client, "mixer.loadChannels", {{"channels", {source.channel}}, {"path", file}});
	CHECK(sent(source.channel) == 0);
	CHECK(inputOf(source.channel) == 0);
	run(client, "history.undo");
	run(client, "history.undo");
	run(client, "plugin.remove", {{"slot", slot}});
	run(client, "mixer.loadChannels", {{"channels", {source.channel}}, {"path", file}});
	CHECK(sent(source.channel) == 0);
	CHECK(inputOf(source.channel) == 0);
}

TEST_CASE("loading a track preset clears the routes to the plugins it replaces", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	registerPlugin(engine, "sidechaininstrument", "instrument");
	Client client(engine);
	const Added source = addTrack(client, "audio");
	const Added preset = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", preset.channel}, {"instrument", "testSynth"}});
	run(client, "track.savePreset", {{"tracks", {preset.track}}, {"name", "Synth"}});
	const Added host = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", host.channel}, {"instrument", "test:sidechaininstrument"}});
	const ObjectId slot = insert(client, host.channel, "builtin:gainPan");
	run(client, "channel.set",
		{{"channel", source.channel}, {"output", host.channel}, {"directRouting", route(2, slot)},
			{"sends", send(1, host.channel)}});
	const std::vector<ObjectId> routed{host.channel, slot, host.channel};
	REQUIRE(destinations(channelOf(client, source.channel)) == routed);
	run(client, "track.loadPreset", {{"tracks", {host.track}}, {"name", "Synth"}});
	CHECK(destinations(channelOf(client, source.channel)) == std::vector<ObjectId>{0, 0, 0});
	const Json project = run(client, "project.get");
	CHECK(toJson(projectFromJson(project)) == project);
	run(client, "history.undo");
	CHECK(destinations(channelOf(client, source.channel)) == routed);
}

TEST_CASE("an effect's side-chain switch and sources stay only on the original channel", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Added source = addTrack(client, "group");
	const Added host = addTrack(client, "group");
	const Added other = addTrack(client, "audio");
	const ObjectId effect = insert(client, host.channel, "builtin:gainPan");
	insert(client, host.channel, "builtin:gainPan");
	const Json sources = Json::array(
		{{{"input", 0}, {"channel", source.channel}, {"level", 0.0}, {"preFader", false}, {"enabled", false}}});
	run(client, "plugin.set", {{"slot", effect}, {"sideChain", sources}, {"sideChainEnabled", false}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", host.channel}, {"output", source.channel}}),
		ContainsSubstring("loop"));
	const auto checkOriginal = [&](const Json& slot)
	{
		CHECK(slot.at("sideChain") == sources);
		CHECK(slot.at("sideChainEnabled") == false);
	};
	const auto checkReset = [](const Json& slot)
	{
		CHECK(!slot.contains("sideChain"));
		CHECK(!slot.contains("sideChainEnabled"));
	};
	checkOriginal(run(client, "plugin.move", {{"slot", effect}, {"index", 1}}).at("slot"));
	checkReset(run(client, "plugin.copy", {{"slot", effect}, {"index", 0}}).at("slot"));
	checkReset(run(client, "plugin.move", {{"slot", effect}, {"channel", other.channel}, {"index", 0}}).at("slot"));
	run(client, "history.undo");
	checkOriginal(run(client, "plugin.get", {{"slot", effect}}).at("slot"));
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "switch.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	checkOriginal(run(client, "plugin.get", {{"slot", effect}}).at("slot"));
}

TEST_CASE("side-chain routing lists separate rows for every configured route into an input", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Added source = addTrack(client, "audio");
	const Added direct = addTrack(client, "audio");
	const Added host = addTrack(client, "audio");
	const ObjectId effect = insert(client, host.channel, "builtin:gainPan");
	const Json sources = Json::array({{{"channel", source.channel}}, {{"channel", direct.channel}, {"input", 1}}});
	run(client, "plugin.set", {{"slot", effect}, {"sideChain", sources}, {"sideChainEnabled", false}});
	run(client, "channel.set", {{"channel", source.channel}, {"output", effect}, {"sends", send(1, effect)}});
	run(client, "channel.set", {{"channel", direct.channel}, {"directRouting", route(2, effect)}});
	const Json info = run(client, "plugin.sideChainRouting", {{"slot", effect}});
	CHECK(info.at("enabled") == false);
	std::vector<std::pair<std::string, ObjectId>> first;
	std::vector<std::pair<std::string, ObjectId>> second;
	for (const Json& row : info.at("routes"))
	{
		auto& input = row.at("input") == 0 ? first : second;
		input.emplace_back(row.at("type").get<std::string>(), row.at("channel").get<ObjectId>());
	}
	CHECK(first ==
		Sources{{"source", source.channel}, {"output", source.channel}, {"send", source.channel},
			{"directRoute", direct.channel}});
	CHECK(second == Sources{{"source", direct.channel}});
}

TEST_CASE("an output, a direct route and a send choose a plugin's side-chain input", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Added source = addTrack(client, "effect");
	const Added linked = addTrack(client, "effect");
	const Added host = addTrack(client, "audio");
	const Added group = addTrack(client, "group");
	const ObjectId effect = insert(client, host.channel, "builtin:gainPan");
	const auto set = [&](Json parameters)
	{
		parameters["channel"] = source.channel;
		return run(client, "channel.set", std::move(parameters)).at("channel");
	};
	const auto refuse = [&](Json parameters)
	{
		parameters["channel"] = source.channel;
		return reject(client, "channel.set", std::move(parameters));
	};
	// The inputs that the source's routes go to, as type and input.
	const auto routed = [&]
	{
		std::vector<std::pair<std::string, int>> routes;
		const Json routing = run(client, "plugin.sideChainRouting", {{"slot", effect}});
		for (const Json& each : routing.at("routes"))
			if (each.at("channel") == source.channel)
				routes.emplace_back(each.at("type").get<std::string>(), each.at("input").get<int>());
		return routes;
	};
	using Routes = std::vector<std::pair<std::string, int>>;

	Json summing = route(2, effect);
	summing["summing"] = true;
	summing["routes"][0]["active"] = true;
	summing["routes"][0]["sideChainInput"] = 1;
	Json third = send(1, effect);
	third[0]["sideChainInput"] = 2;
	const Json channel = set({{"output", effect}, {"directRouting", summing}, {"sends", third}});
	CHECK(!channel.contains("outputSideChainInput")); // the first, as before
	CHECK(!channel.at("directRouting").at("routes").at(0).contains("sideChainInput"));
	CHECK(channel.at("directRouting").at("routes").at(1).at("sideChainInput") == 1);
	CHECK(channel.at("sends").at(0).at("sideChainInput") == 2);
	const Routes all{{"output", 0}, {"directRoute", 1}, {"send", 2}};
	CHECK(routed() == all);
	std::map<int, std::string> kinds; // of the nodes that reach the plugin, by input
	const Json nodes = run(client, "graph.get").at("nodes");
	for (const Json& node : nodes)
		if (node.at("kind") == "pluginSlot" && node.at("object") == effect)
			for (const Json& input : node.at("sideChainInputs"))
				kinds[input.at("input").get<int>()] =
					nodes.at(input.at("from").get<size_t>()).at("kind").get<std::string>();
	CHECK(kinds == std::map<int, std::string>{{0, "channel"}, {1, "channel"}, {2, "send"}});

	// Two inputs of the plugin are two destinations of the direct routing, one input isn't.
	CHECK_THAT(refuse({{"outputSideChainInput", 1}}), ContainsSubstring("already uses"));
	CHECK(routed() == all);
	// The output's input is direct routing slot 1's too, and each changes the other.
	Json first = set({{"outputSideChainInput", 5}});
	CHECK(first.at("output") == effect);
	CHECK(first.at("outputSideChainInput") == 5);
	CHECK(first.at("directRouting").at("routes").at(0).at("sideChainInput") == 5);
	first = set({{"directRouting", {{"routes", {{{"slot", 1}, {"sideChainInput", 3}}}}}}});
	CHECK(first.at("outputSideChainInput") == 3);
	run(client, "history.undo");
	CHECK(channelOf(client, source.channel).at("outputSideChainInput") == 5);

	// Only an input that a plugin can have, on a route to a plugin.
	CHECK_THAT(refuse({{"outputSideChainInput", 64}}), ContainsSubstring("from 0 to 63"));
	CHECK_THAT(refuse({{"outputSideChainInput", -1}}), ContainsSubstring("from 0 to 63"));
	CHECK_THAT(refuse({{"output", group.channel}, {"outputSideChainInput", 1}}), ContainsSubstring("side-chain input"));
	Json bad = send(2, group.channel);
	bad[0]["sideChainInput"] = 1;
	CHECK_THAT(refuse({{"sends", bad}}), ContainsSubstring("side-chain input"));

	// It is saved, and a hand-edited one of a route to a channel, or one that no plugin has, isn't taken.
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "inputs.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Routes loaded{{"output", 5}, {"directRoute", 1}, {"send", 2}};
	CHECK(routed() == loaded);
	Json edited = saved;
	for (Json& each : edited.at("channels"))
		if (each.at("id") == source.channel)
		{
			each["output"] = group.channel;
			each["sends"][0]["sideChainInput"] = 64;
		}
	const Project cleaned = projectFromJson(edited);
	CHECK(cleaned.channels.at(source.channel).output == group.channel);
	CHECK(cleaned.channels.at(source.channel).directRouting.sideChainInputs[0] == 0);
	CHECK(cleaned.channels.at(source.channel).sends[0].sideChainInput == 0);

	// Linked channels take it with the destination.
	set({{"directRouting", route(2, 0)}});
	Json second = send(1, effect);
	second[0]["sideChainInput"] = 4;
	set({{"output", effect}, {"outputSideChainInput", 1}, {"sends", second},
		{"quickLink", Json::array({linked.channel})}});
	CHECK(channelOf(client, linked.channel).at("output") == effect);
	CHECK(channelOf(client, linked.channel).at("outputSideChainInput") == 1);
	CHECK(channelOf(client, linked.channel).at("sends").at(0).at("sideChainInput") == 4);

	// A new destination without one goes to a plugin's first input, and the plugin takes the choice with it.
	CHECK(!set({{"output", effect}}).contains("outputSideChainInput"));
	run(client, "history.undo");
	run(client, "plugin.remove", {{"slot", effect}});
	const Channel cleared = projectFromJson(run(client, "project.get")).channels.at(source.channel);
	CHECK(cleared.output == 0);
	CHECK(cleared.directRouting.sideChainInputs[0] == 0);
	CHECK(cleared.sends[0].sideChainInput == 0);
	run(client, "history.undo");
	CHECK(routed() == Routes{{"output", 1}, {"send", 4}});
}

TEST_CASE("render in place keeps an output's side-chain input", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;
	const Added source = addTrack(client, "audio");
	run(client, "track.set", {{"track", source.track}, {"timeBase", "linear"}});
	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.samples.assign(size_t{2} * 4800, 0.5f);
	const std::filesystem::path file = dir.path() / "source.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	run(client, "audioEvent.add",
		{{"track", source.track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
	const Added host = addTrack(client, "audio");
	const ObjectId slot = insert(client, host.channel, "builtin:gainPan");
	run(client, "channel.set", {{"channel", source.channel}, {"output", slot}, {"outputSideChainInput", 1}});
	for (const char* processing : {"channelSettings", "dry"})
	{
		INFO(processing);
		const Json job = gnubase::test::waitForJob(client,
			run(client, "track.renderInPlace",
				{{"tracks", {source.track}}, {"processing", processing}, {"tail", 0},
					{"folder", dir.path().u8string()}})
				.at("job")
				.at("id")
				.get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		const ObjectId rendered = job.at("result").at("tracks").at(0).get<ObjectId>();
		const Json project = run(client, "project.get");
		bool found = false;
		for (const Json& track : project.at("tracks"))
			if (track.at("id") == rendered)
			{
				const Json channel = channelOf(project, track.at("channel").get<ObjectId>());
				CHECK(channel.at("output") == slot);
				CHECK(channel.at("outputSideChainInput") == 1);
				found = true;
			}
		CHECK(found);
		run(client, "history.undo");
	}
}

TEST_CASE("track.import without settings keeps an output's side-chain input", "[unit]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "host.dawproject").u8string();
	Engine engine;
	registerPlugin(engine, "sidechaininstrument", "instrument");
	Client client(engine);
	const Added source = addTrack(client, "audio");
	const Added host = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", host.channel}, {"instrument", "test:sidechaininstrument"}});
	run(client, "channel.set", {{"channel", source.channel}, {"output", host.channel}, {"outputSideChainInput", 1}});
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "track.import", {{"path", file}, {"settings", false}});
	const Json project = run(client, "project.get");
	ObjectId sourceChannel = 0;
	ObjectId hostChannel = 0;
	for (const Json& track : project.at("tracks"))
	{
		if (track.at("type") == "audio")
			sourceChannel = track.at("channel").get<ObjectId>();
		else if (track.at("type") == "instrument")
			hostChannel = track.at("channel").get<ObjectId>();
	}
	REQUIRE(sourceChannel != 0);
	REQUIRE(hostChannel != 0);
	const Json channel = channelOf(project, sourceChannel);
	CHECK(channel.at("output") == hostChannel);
	CHECK(channel.value("outputSideChainInput", 0U) == 1);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("a route plays into the side-chain input it chooses", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	waitForHosts(engine);
	registerPlugin(engine, "twosidechains", "audio-effect");
	registerPlugin(engine, "twosidechaininstrument", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;
	const Added source = addTrack(client, "audio");
	addConstant(client, dir, source.track, 96000);
	const Added host = addTrack(client, "audio");
	CHECK(!run(client, "project.get").contains("sideChainInputs"));
	const ObjectId effect = insert(client, host.channel, "test:twosidechains");
	const Added instrument = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "test:twosidechaininstrument"}});
	REQUIRE(gnubase::test::waitForEvent(client, "plugin.sideChainInputsChanged"));
	waitForSideChainPlugin(client, effect);
	waitForSideChainPlugin(client, instrument.channel);

	// Each input's name, for the lists that offer them.
	const Json names = {"Side-chain In", "Second Side-chain"};
	std::map<ObjectId, Json> inputs;
	const Json project = run(client, "project.get");
	for (const Json& each : project.at("sideChainInputs"))
		inputs[each.at("slot").get<ObjectId>()] = each.at("inputs");
	CHECK(inputs == std::map<ObjectId, Json>{{effect, names}, {instrument.channel, names}});

	// The level the main mix settles at: the plugins play their first input as it is and their second at a half.
	int rendered = 0;
	const auto level = [&](Json parameters)
	{
		parameters["channel"] = source.channel;
		run(client, "channel.set", std::move(parameters));
		waitForSideChainPlugin(client, effect);
		waitForSideChainPlugin(client, instrument.channel);
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 9600}});
		const auto samples = run(client, "audio.capture", {{"channel", 0}, {"start", rendered}, {"frames", 9600}})
								 .at("samples")
								 .get<std::vector<float>>();
		rendered += 9600;
		run(client, "transport.stop");
		REQUIRE(samples.size() == 9600);
		return Catch::Approx(samples.back()).margin(1e-4);
	};
	CHECK(level({{"output", effect}}) == 0.5);
	CHECK(level({{"outputSideChainInput", 1}}) == 0.25);
	CHECK(level({{"outputSideChainInput", 2}}) == 0.0); // one it doesn't have
	CHECK(level({{"output", instrument.channel}, {"outputSideChainInput", 1}}) == 0.25);
	// Both inputs from one channel, by its output and a direct route.
	Json both = route(2, effect);
	both["summing"] = true;
	both["routes"][0]["active"] = true;
	both["routes"][0]["sideChainInput"] = 1;
	CHECK(level({{"output", effect}, {"directRouting", both}}) == 0.75);
	automateRoute(client, source.track, 2); // its route then has a node of its own
	CHECK(level({{"output", 0}}) == 0.25);
	CHECK(level({{"directRouting", route(2, 0)}}) == 0.0);

	// A send that moves between the inputs glides out of the one while it glides into the other.
	Json into = send(1, effect);
	CHECK(level({{"sends", into}}) == 0.5);
	into[0]["sideChainInput"] = 1;
	CHECK(level({{"sends", into}}) == 0.25);
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});
	into[0]["sideChainInput"] = 0;
	run(client, "channel.set", {{"channel", source.channel}, {"sends", into}});
	run(client, "audio.render", {{"frames", 4800}});
	const auto samples = run(client, "audio.capture", {{"channel", 0}, {"start", rendered}, {"frames", 9600}})
							 .at("samples")
							 .get<std::vector<float>>();
	REQUIRE(samples.size() == 9600);
	CHECK(samples.at(4799) == Catch::Approx(0.25).margin(1e-4));
	CHECK(samples.back() == Catch::Approx(0.5).margin(1e-4));
	float step = 0.0f;
	for (size_t i = 4800; i < samples.size(); ++i)
		step = std::max(step, std::abs(samples[i] - samples[i - 1]));
	CHECK(step < 0.05f);
}

TEST_CASE("a route to a side-chain input plays its audio through the plugin", "[integration]")
{
	std::map<std::string, std::vector<float>> oneThread;
	for (const int threads : {1, 4})
	{
		CAPTURE(threads);
		Engine engine;
		engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
		waitForHosts(engine);
		registerPlugin(engine, "sidechain", "audio-effect");
		registerPlugin(engine, "sidechaininstrument", "instrument");
		Client client(engine);
		run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
		run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		const gnubase::test::TempDir dir;

		const Added source = addTrack(client, "audio");
		run(client, "track.set", {{"track", source.track}, {"timeBase", "linear"}});
		gnubase::test::Audio audio;
		audio.channels = 2;
		audio.samples.assign(size_t{2} * 96000, 0.5f);
		const std::filesystem::path file = dir.path() / "source.wav";
		gnubase::test::writeWav(file, audio);
		const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
		const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
		run(client, "audioEvent.add",
			{{"track", source.track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 96000}});
		const Added host = addTrack(client, "audio");
		const ObjectId effect = insert(client, host.channel, "test:sidechain");
		const Added instrument = addTrack(client, "instrument");
		run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "test:sidechaininstrument"}});
		run(client, "audio.updatePlugins");
		engine.pluginHosts().run([] {}).get();
		run(client, "audio.updatePlugins");

		// The level the main mix settles at once the routes changed. Renders add to the capture.
		int rendered = 0;
		const auto check = [&](const std::string& name, const Json& channel, double level)
		{
			INFO(name);
			Json parameters = channel;
			parameters["channel"] = source.channel;
			run(client, "channel.set", parameters);
			// A connection can activate a previously unconnected side-chain port and restart its plugin.
			// A plugin switched off on purpose ends up "inactive", so wait for loading to end, not for "active".
			for (const ObjectId plugin : {effect, instrument.channel})
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
				while (run(client, "plugin.sideChainRouting", {{"slot", plugin}}).at("status") == "loading")
				{
					REQUIRE(std::chrono::steady_clock::now() < deadline);
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			}
			run(client, "audio.updatePlugins");
			run(client, "transport.locate", {{"position", 0}});
			run(client, "transport.play");
			run(client, "audio.render", {{"frames", 9600}});
			const std::vector<float> samples =
				run(client, "audio.capture", {{"channel", 0}, {"start", rendered}, {"frames", 9600}})
					.at("samples")
					.get<std::vector<float>>();
			rendered += 9600;
			run(client, "transport.stop");
			REQUIRE(samples.size() == 9600);
			CHECK(samples.back() == Catch::Approx(level).margin(1e-4));
			if (threads == 1)
				oneThread[name] = samples;
			else
				CHECK(samples == oneThread.at(name));
		};
		const Json noSend = Json::array({{{"send", 1}, {"destination", 0}}});
		CHECK(waitForSideChainPlugin(client, effect).at("inputs") ==
			Json::array({{{"input", 0}, {"name", "Side-chain In"}, {"channels", 2}}}));
		CHECK(waitForSideChainPlugin(client, instrument.channel).at("inputs") ==
			Json::array({{{"input", 0}, {"name", "Side-chain In"}, {"channels", 2}}}));
		check("output into the effect", {{"output", effect}}, 0.5);
		const Json sources = Json::array({{{"channel", source.channel}, {"level", 0.0}}});
		run(client, "plugin.set", {{"slot", effect}, {"sideChain", sources}});
		check("output plus source at unity", {{"output", effect}}, 1.0);
		Json disabled = sources;
		disabled[0]["enabled"] = false;
		run(client, "plugin.set", {{"slot", effect}, {"sideChain", disabled}});
		check("disabled source leaves the output", {{"output", effect}}, 0.5);
		run(client, "plugin.set", {{"slot", effect}, {"sideChain", sources}});
		run(client, "plugin.set", {{"slot", effect}, {"sideChainEnabled", false}});
		gnubase::test::waitForPlugin(client, effect);
		check("side-chain off with both routes", {{"output", effect}}, 0.0);
		run(client, "history.undo");
		gnubase::test::waitForPlugin(client, effect);
		check("side-chain restored by undo", {{"output", effect}}, 1.0);
		run(client, "plugin.set", {{"slot", effect}, {"sideChain", nullptr}});
		check("output into the instrument", {{"output", instrument.channel}}, 0.5);
		run(client, "instrument.setSideChain", {{"channel", instrument.channel}, {"sideChainEnabled", false}});
		waitForSideChainPlugin(client, instrument.channel);
		check("instrument side-chain off", {{"output", instrument.channel}}, 0.0);
		run(client, "instrument.setSideChain", {{"channel", instrument.channel}, {"sideChainEnabled", true}});
		waitForSideChainPlugin(client, instrument.channel);
		check("instrument side-chain on", {{"output", instrument.channel}}, 0.5);
		check("no output", {{"output", 0}}, 0.0);
		check("send into the effect", {{"sends", send(1, effect, -20.0)}}, 0.05);
		check("the send moves to the instrument", {{"sends", send(1, instrument.channel, -20.0)}}, 0.05);
		check("both", {{"output", effect}}, 0.55);

		// Soloing the plugin's channel keeps what plays into it heard.
		run(client, "channel.set", {{"channel", host.channel}, {"solo", true}});
		check("solo", {{"sends", noSend}}, 0.5);
		run(client, "channel.set", {{"channel", host.channel}, {"solo", false}});
		// Without the plugin the audio isn't heard dry, nor through the gate of an automated direct route.
		run(client, "plugin.set", {{"slot", effect}, {"active", false}});
		check("inactive", {{"output", effect}}, 0.0);
		run(client, "plugin.set", {{"slot", effect}, {"active", true}});
		// Another thread queues the job that activates it, so an empty job may run before that one.
		gnubase::test::waitForPlugin(client, effect);
		automateRoute(client, source.track, 2);
		check("automated direct route", {{"output", 0}, {"directRouting", route(2, effect)}}, 0.5);
		run(client, "plugin.set", {{"slot", effect}, {"active", false}});
		check("automated, inactive", {}, 0.0);
	}
}

TEST_CASE("an exported mixdown has the audio routed to a side-chain input", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	registerPlugin(engine, "sidechain", "audio-effect");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;
	const Added source = addTrack(client, "audio");
	run(client, "track.set", {{"track", source.track}, {"timeBase", "linear"}});
	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.samples.assign(size_t{2} * 4800, 0.5f);
	const std::filesystem::path file = dir.path() / "source.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	run(client, "audioEvent.add",
		{{"track", source.track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
	const Added host = addTrack(client, "audio");
	const ObjectId effect = insert(client, host.channel, "test:sidechain");
	const auto peak = [&](const char* name, Json channel)
	{
		channel["channel"] = source.channel;
		run(client, "channel.set", channel);
		const Json started = run(client, "mixdown.export",
			{{"folder", dir.path().u8string()}, {"name", name}, {"start", 0}, {"end", 4000},
				{"sampleFormat", "float32"}});
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		const std::unique_ptr<AudioFileReader> reader =
			AudioFileReader::open(job.at("result").at("files").at(0).at("path").get<std::string>());
		std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
		const auto frames = static_cast<size_t>(reader->info().frames);
		REQUIRE(reader->read(samples.data(), frames) == frames);
		float highest = 0.0f;
		for (const float sample : samples)
			highest = std::max(highest, std::abs(sample));
		return highest;
	};
	CHECK(peak("output", {{"output", effect}}) == Catch::Approx(0.5).margin(1e-4));
	CHECK(peak("silent", {{"output", 0}}) == 0.0f);
	CHECK(peak("send", {{"sends", send(1, effect, -20.0)}}) == Catch::Approx(0.05).margin(1e-4));
}

TEST_CASE("a plugin is active once the graph plays it, not as soon as it is made (#3208)", "[integration]")
{
	// Declared before the engine, whose command thread and plugin job thread wait in them.
	gnubase::test::CommandHolds commands;
	gnubase::test::CommandHolds jobs;
	Engine engine;
	const gnubase::test::ReleaseHolds releaseCommands{commands};
	const gnubase::test::ReleaseHolds releaseJobs{jobs};
	engine.registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
		[&commands](CommandContext&) { return commands.hold(); });
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	waitForHosts(engine);
	registerPlugin(engine, "sidechaininstrument", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;
	const Added source = addTrack(client, "audio");
	addConstant(client, dir, source.track, 48000);
	const Added instrument = addTrack(client, "instrument");

	// The send comes while the plugin is still being made without one: the next graph restarts the plugin to switch
	// its side-chain input on, instead of playing it.
	static_cast<void>(engine.pluginHosts().run([&jobs] { jobs.hold(); }));
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "test:sidechaininstrument"}});
	run(client, "channel.set",
		{{"channel", source.channel}, {"output", 0}, {"sends", send(1, instrument.channel, -20.0)}});

	// The engine answers when the plugin is made, but before it builds that graph.
	client.send("test.hold");
	REQUIRE(commands.waitEntered(1));
	const RequestId asked = client.send("plugin.sideChainRouting", {{"slot", instrument.channel}});
	jobs.release(1);
	engine.pluginHosts().run([] {}).get();
	commands.release(1);
	Json info;
	while (info.is_null())
	{
		const std::optional<Message> message = client.wait(std::chrono::seconds(30));
		REQUIRE(message.has_value());
		const auto* result = message ? std::get_if<Result>(&*message) : nullptr;
		if (result == nullptr || result->request != asked)
			continue;
		REQUIRE(result->ok());
		info = result->value;
	}
	CHECK(info.at("inputs").size() == 1); // it is made
	CHECK(info.at("status") == "loading");

	// Once it is active, a render plays it.
	waitForSideChainPlugin(client, instrument.channel);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});
	const auto samples = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 4800}})
							 .at("samples")
							 .get<std::vector<float>>();
	CHECK(samples.back() == Catch::Approx(0.05).margin(1e-4));
}

TEST_CASE("a send that leaves an instrument that goes isn't heard dry", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	waitForHosts(engine);
	registerPlugin(engine, "sidechaininstrument", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;
	const Added source = addTrack(client, "audio");
	addConstant(client, dir, source.track, 48000);
	const Added instrument = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "test:sidechaininstrument"}});
	run(client, "channel.set",
		{{"channel", source.channel}, {"output", 0}, {"sends", send(1, instrument.channel, -20.0)}});
	waitForSideChainPlugin(client, instrument.channel);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});
	const auto captured = [&](int start)
	{
		return run(client, "audio.capture", {{"channel", 0}, {"start", start}, {"frames", 4800}})
			.at("samples")
			.get<std::vector<float>>();
	};
	CHECK(captured(0).back() == Catch::Approx(0.05).margin(1e-4));

	// Without it the channel takes no audio.
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", ""}});
	run(client, "audio.render", {{"frames", 4800}});
	const std::vector<float> replaced = captured(4800);
	CHECK(std::all_of(replaced.begin(), replaced.end(), [](float sample) { return sample == 0.0f; }));
}

TEST_CASE(
	"a complete signal path goes through a plugin's side-chain input, without its track's events", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	registerPlugin(engine, "sidechain", "audio-effect");
	registerPlugin(engine, "sidechaininstrument", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;
	const Added source = addTrack(client, "audio");
	addConstant(client, dir, source.track, 4800);
	const Added host = addTrack(client, "audio");
	const ObjectId event = addConstant(client, dir, host.track, 4800);
	const ObjectId effect = insert(client, host.channel, "test:sidechain");
	const Added instrument = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "test:sidechaininstrument"}});
	run(client, "midiPart.add", {{"track", instrument.track}, {"position", 0}, {"length", 48000}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	ObjectId mainMix = 0;
	const Json busses = run(client, "project.get").at("busses");
	for (const Json& bus : busses)
		if (bus.at("mainMix") == true)
			mainMix = bus.at("id").get<ObjectId>();

	// The level the file holds, with the job held while during runs.
	const auto rendered = [&](ObjectId output, const Json& sends, const std::function<void()>& during)
	{
		run(client, "channel.set", {{"channel", source.channel}, {"output", output}, {"sends", sends}});
		const Json job = gnubase::test::whileHeld(engine, client, "track.renderInPlace",
			{{"tracks", {source.track}}, {"processing", "completeSignalPath"}, {"tail", 0},
				{"folder", dir.path().u8string()}},
			[&](uint64_t) { during(); });
		const std::vector<float> samples = renderedFile(client, job);
		REQUIRE(samples.size() == size_t{2} * 4800);
		run(client, "history.undo");
		return samples.at(samples.size() / 2);
	};
	const Json off = Json::array({{{"send", 1}, {"destination", 0}}});
	Client remote(engine, "remote");
	// The plugin's track is locked, but not its events, which aren't in the file.
	const auto locks = [&]
	{
		CHECK_THAT(reject(remote, "channel.set", {{"channel", host.channel}, {"volume", -6}}),
			ContainsSubstring("being rendered"));
		run(remote, "audioEvent.set", {{"event", event}, {"mute", true}});
		run(remote, "audioEvent.set", {{"event", event}, {"mute", false}});
	};
	const auto nothing = [] {};
	CHECK(rendered(effect, off, locks) == Catch::Approx(0.5).margin(1e-4));
	CHECK(rendered(mainMix, send(1, effect, -20.0), nothing) == Catch::Approx(0.55).margin(1e-4));
	CHECK(rendered(instrument.channel, off, nothing) == Catch::Approx(0.5).margin(1e-4));
	CHECK(rendered(mainMix, send(1, instrument.channel, -20.0), nothing) == Catch::Approx(0.55).margin(1e-4));

	// An export's complete signal path is the same.
	const auto exported = [&](ObjectId output)
	{
		run(client, "channel.set", {{"channel", source.channel}, {"output", output}, {"sends", off}});
		const Json job = gnubase::test::waitForJob(client,
			run(client, "mixdown.export",
				{{"folder", dir.path().u8string()}, {"name", "path"}, {"channels", {source.channel}}, {"start", 0},
					{"end", 4800}, {"sampleFormat", "float32"}, {"processing", "completeSignalPath"}})
				.at("job")
				.at("id")
				.get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		const std::unique_ptr<AudioFileReader> reader =
			AudioFileReader::open(job.at("result").at("files").at(0).at("path").get<std::string>());
		std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
		REQUIRE(reader->read(samples.data(), 4800) == 4800);
		return samples.at(samples.size() / 2);
	};
	CHECK(exported(effect) == Catch::Approx(0.5).margin(1e-4));
	CHECK(exported(instrument.channel) == Catch::Approx(0.5).margin(1e-4));

	// A frozen track plays its freeze file: not in the render either.
	const Json frozen = gnubase::test::waitForJob(client,
		run(client, "track.freeze", {{"tracks", {host.track}}, {"tail", 0}}).at("job").at("id").get<uint64_t>());
	REQUIRE(frozen.at("state") == "done");
	CHECK(rendered(mainMix, send(1, effect, -20.0), nothing) == Catch::Approx(0.5).margin(1e-4));
}

TEST_CASE("a render in place has a side-chain source through the plugin that it keys alone", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	registerPlugin(engine, "sidechain", "audio-effect");
	registerPlugin(engine, "sidechaininstrument", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;
	// The kick is in the main mix too, and so is a track that has nothing to do with the bass.
	const Added kick = addTrack(client, "audio");
	addConstant(client, dir, kick.track, 4800);
	addConstant(client, dir, addTrack(client, "audio").track, 4800);
	const Added bass = addTrack(client, "audio");
	addConstant(client, dir, bass.track, 4800);
	const ObjectId effect = insert(client, bass.channel, "test:sidechain"); // adds its side-chain signal
	const Added instrument = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", instrument.channel}, {"instrument", "test:sidechaininstrument"}});
	run(client, "midiPart.add",
		{{"track", instrument.track}, {"position", 0}, {"length", gnubase::time::g_ticksPerQuarter / 5}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");

	// 0.05 of the kick, which has 0.5 in the main mix, and the bass's own 0.5.
	const auto check = [&](const Added& rendered)
	{
		const double level = rendered.track == bass.track ? 0.55 : 0.05;
		for (const char* processing : {"channelSettings", "completeSignalPath", "completeSignalPathMasterFx"})
			for (const char* mode : {"oneEvent", "separateEvents", "blockEvents"})
			{
				INFO(processing << ", " << mode);
				const Json job = gnubase::test::waitForJob(client,
					run(client, "track.renderInPlace",
						{{"tracks", {rendered.track}}, {"processing", processing}, {"mode", mode}, {"tail", 0},
							{"start", 0}, {"end", 4800}, {"folder", dir.path().u8string()}})
						.at("job")
						.at("id")
						.get<uint64_t>());
				const std::vector<float> samples = renderedFile(client, job);
				REQUIRE(samples.size() == size_t{2} * 4800);
				CHECK(samples.at(samples.size() / 2) == Catch::Approx(level).margin(1e-4));
				run(client, "history.undo");
			}
	};
	const auto sources = [](ObjectId channel)
	{ return Json::array({{{"input", 0}, {"channel", channel}, {"level", -20.0}}}); };
	run(client, "plugin.set", {{"slot", effect}, {"sideChain", sources(kick.channel)}});
	check(bass);
	// As a source through a group, which plays into the main mix as well.
	const Added drums = addTrack(client, "group");
	const Json mainMix = channelOf(client, drums.channel).at("output");
	run(client, "channel.set", {{"channel", kick.channel}, {"output", drums.channel}});
	run(client, "plugin.set", {{"slot", effect}, {"sideChain", sources(drums.channel)}});
	check(bass);
	run(client, "plugin.set", {{"slot", effect}, {"sideChain", Json::array()}});
	run(client, "channel.set", {{"channel", kick.channel}, {"output", mainMix}});
	run(client, "instrument.setSideChain", {{"channel", instrument.channel}, {"sideChain", sources(kick.channel)}});
	check(instrument);
	run(client, "instrument.setSideChain", {{"channel", instrument.channel}, {"sideChain", Json::array()}});
	// By a send.
	run(client, "channel.set", {{"channel", kick.channel}, {"sends", send(1, effect, -20.0)}});
	check(bass);
	run(client, "channel.set", {{"channel", kick.channel}, {"sends", send(1, instrument.channel, -20.0)}});
	check(instrument);
}

TEST_CASE("a complete signal path through an instrument holds the notes that play the instrument", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	registerPlugin(engine, "gateinstrument", "instrument");
	registerPlugin(engine, "plaininstrument", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;
	const Added source = addTrack(client, "audio");
	addConstant(client, dir, source.track, 48000); // two beats
	const Added gate = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", gate.channel}, {"instrument", "test:gateinstrument"}});
	const Added tone = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", tone.channel}, {"instrument", "test:plaininstrument"}});
	const Added midi = addTrack(client, "midi");
	// Half a beat at the start of a beat, in a part of its own.
	const auto addNote = [&](ObjectId track, int beat)
	{
		const auto quarter = gnubase::time::g_ticksPerQuarter;
		const Json part =
			run(client, "midiPart.add", {{"track", track}, {"position", beat * quarter}, {"length", quarter}})
				.at("part")
				.at("id");
		run(client, "note.add",
			{{"part", part},
				{"notes",
					Json::array({{{"position", 0}, {"length", quarter / 2}, {"pitch", 60}, {"velocity", 0.8}}})}});
		return part;
	};
	const Json own = addNote(gate.track, 0);
	addNote(tone.track, 0);
	addNote(midi.track, 1);
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");

	Client remote(engine, "remote");
	// The levels in the middle of each half beat.
	const auto levels = [&](const char* mode, bool notesLocked)
	{
		const Json job = gnubase::test::whileHeld(engine, client, "track.renderInPlace",
			{{"tracks", {source.track}}, {"processing", "completeSignalPath"}, {"mode", mode}, {"tail", 0},
				{"folder", dir.path().u8string()}},
			[&](uint64_t)
			{ CHECK(remote.call("midiPart.set", {{"part", own}, {"transpose", 1}}).ok() != notesLocked); });
		const std::vector<float> samples = renderedFile(client, job);
		REQUIRE(samples.size() == size_t{2} * 48000);
		std::vector<double> result;
		result.reserve(4);
		for (size_t half = 0; half < 4; ++half)
			result.push_back(std::round(1000.0 * samples.at(2 * (6000 + (half * 12000)))) / 1000.0);
		run(client, "history.undo");
		return result;
	};
	const std::vector<double> silent{0.0, 0.0, 0.0, 0.0};
	const std::vector<double> ownNote{0.5, 0.0, 0.0, 0.0};
	const std::vector<double> bothNotes{0.5, 0.0, 0.5, 0.0};
	run(client, "channel.set", {{"channel", midi.channel}, {"output", tone.channel}});
	run(client, "channel.set", {{"channel", source.channel}, {"output", gate.channel}});
	CHECK(levels("oneEvent", true) == ownNote);
	CHECK(levels("separateEvents", true) == ownNote);

	// A MIDI track that plays the instrument by a MIDI send, not the other instrument that it plays.
	run(client, "channel.set",
		{{"channel", midi.channel},
			{"midiSends",
				{{"slots", Json::array({{{"effect", "transformer"}, {"output", gate.channel}, {"on", true}}})}}}});
	CHECK(levels("oneEvent", true) == bothNotes);
	run(client, "channel.set",
		{{"channel", midi.channel}, {"output", gate.channel},
			{"midiSends", {{"slots", Json::array({{{"effect", ""}}})}}}});
	CHECK(levels("oneEvent", true) == bothNotes);

	// Through a group, by a direct route, and as a side-chain source.
	const Added group = addTrack(client, "group");
	const Json mainMix = channelOf(client, group.channel).at("output");
	run(client, "channel.set", {{"channel", group.channel}, {"output", gate.channel}});
	run(client, "channel.set", {{"channel", source.channel}, {"output", group.channel}});
	CHECK(levels("oneEvent", true) == bothNotes);
	run(client, "channel.set", {{"channel", group.channel}, {"output", mainMix}, {"mute", true}});
	Json summing = route(2, gate.channel);
	summing["routes"][0]["active"] = true;
	run(client, "channel.set", {{"channel", source.channel}, {"directRouting", summing}});
	CHECK(levels("oneEvent", true) == bothNotes);
	// An inactive route plays nothing into it.
	summing["routes"][0] = {{"slot", 1}, {"active", true}};
	run(client, "channel.set", {{"channel", source.channel}, {"directRouting", summing}});
	CHECK(levels("oneEvent", false) == silent);
	run(client, "history.undo"); // the transpose that the unlocked render let through
	run(client, "instrument.setSideChain",
		{{"channel", gate.channel}, {"sideChain", Json::array({{{"channel", source.channel}}})}});
	CHECK(levels("oneEvent", true) == bothNotes);
}
#endif
