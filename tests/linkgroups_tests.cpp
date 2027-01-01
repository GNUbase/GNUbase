// SPDX-License-Identifier: GPL-3.0-or-later
// Link groups and VCA faders (#110, docs/features/link-groups.md).
#include "engine/document/document.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase;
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

	double gain(double decibels)
	{
		return std::pow(10.0, decibels / 20.0);
	}

	ObjectId add(Client& client, const std::string& type)
	{
		return run(client, "track.add", {{"type", type}, {"timeBase", "linear"}})
			.at("channel")
			.at("id")
			.get<ObjectId>();
	}

	Json channelJson(Client& client, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == id)
				return item;
		FAIL("no channel " << id);
	}

	// The last event of that name the client received, or null. Takes every event waiting.
	Json lastEvent(Client& client, const std::string& name)
	{
		Json found;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message); event != nullptr && event->name == name)
				found = event->data;
		return found;
	}

	Json groups(Client& client)
	{
		return run(client, "project.get").at("linkGroups");
	}

	ObjectId groupOf(const Json& added)
	{
		return added.at("group").at("id").get<ObjectId>();
	}

	ObjectId trackOf(Client& client, ObjectId channel)
	{
		const Json project = run(client, "project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == channel)
				return item.at("track").get<ObjectId>();
		FAIL("no channel " << channel);
	}

	// Audio tracks that pass a sine from the dummy device's input to the stereo output, so the output shows their
	// faders and the VCA faders that control them.
	class Mixer
	{
	public:
		explicit Mixer(int blockSize = 64)
		{
			run(client, "audio.setDevice",
				{{"blockSize", blockSize}, {"inputChannels", 2}, {"outputChannels", 2}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			track = add(client, "audio");
			run(client, "channel.set", {{"channel", track}, {"monitor", true}});
		}

		void automate(ObjectId channelId, const Json& points)
		{
			const ObjectId lane = run(
				client, "automationLane.add", {{"track", trackOf(client, channelId)}, {"target", {{"type", "volume"}}}})
									  .at("lane")
									  .at("id")
									  .get<ObjectId>();
			run(client, "automationPoint.add", {{"lane", lane}, {"points", points}});
		}

		std::vector<float> render(int64_t frames)
		{
			run(client, "audio.render", {{"frames", frames}});
			return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
	};

	// The output of the track at 0 dB without VCA faders, playing.
	const std::vector<float>& sine()
	{
		static const std::vector<float> samples = []
		{
			Mixer mixer;
			run(mixer.client, "transport.play");
			return mixer.render(5000);
		}();
		return samples;
	}

	void checkGain(const std::vector<float>& output, const std::function<double(int64_t)>& gainAt, double tolerance)
	{
		size_t wrong = 0;
		size_t first = 0;
		for (size_t i = 0; i < output.size(); ++i)
			if (std::abs(output[i] - (sine()[i] * gainAt(static_cast<int64_t>(i)))) > tolerance && wrong++ == 0)
				first = i;
		INFO(wrong << " wrong frames, the first at " << first << ": " << output[first] << " instead of "
				   << sine()[first] * gainAt(static_cast<int64_t>(first)));
		CHECK(wrong == 0);
	}

	// A straight ramp of the gain from a dB value at a position to another at a later one, level before and after.
	double ramp(int64_t at, int64_t from, double fromDecibels, int64_t to, double toDecibels)
	{
		const double x = std::clamp(static_cast<double>(at - from) / static_cast<double>(to - from), 0.0, 1.0);
		return gain(fromDecibels) + ((gain(toDecibels) - gain(fromDecibels)) * x);
	}
}

TEST_CASE("linked channels pass on the settings their group links, unless linked is false, in one undo step", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId c = add(client, "instrument");
	const ObjectId other = add(client, "audio");
	run(client, "channel.set", {{"channel", b}, {"volume", -10.0}, {"pan", 0.5}});

	const Json added = run(client, "linkGroup.add", {{"channels", {a, b, c}}, {"pan", true}});
	const ObjectId group = groupOf(added);
	// By default a group links the volume, the sends, the routing and the selection (reference manual p. 458).
	CHECK(added.at("group") ==
		Json({{"id", group}, {"name", "Link Group 1"}, {"channels", {a, b, c}}, {"volume", true}, {"pan", true},
			{"mute", false}, {"record", false}, {"eq", false}, {"dynamics", false}, {"sends", true}, {"inserts", false},
			{"automation", false}, {"routing", true}, {"selection", true}, {"vca", 0}}));
	CHECK(groups(client).size() == 1);

	// The fader and the pan move by as much as the channel's, and stop at their ends.
	run(client, "channel.set", {{"channel", a}, {"volume", -4.0}, {"pan", 0.75}});
	CHECK(channelJson(client, b).at("volume") == -14.0);
	CHECK(channelJson(client, b).at("pan") == 1.0);
	CHECK(channelJson(client, c).at("volume") == -4.0);
	CHECK(channelJson(client, other).at("volume") == 0.0);
	// The group doesn't link mute; one undo takes every fader back.
	run(client, "channel.set", {{"channel", a}, {"mute", true}});
	CHECK(channelJson(client, b).at("mute") == false);
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(channelJson(client, a).at("volume") == 0.0);
	CHECK(channelJson(client, b).at("volume") == -10.0);
	CHECK(channelJson(client, b).at("pan") == 0.5);

	// Mute, solo and listen, record enable and monitor go on as they are; exclusive solo leaves the group soloed.
	run(client, "linkGroup.set", {{"group", group}, {"mute", true}, {"record", true}, {"name", "Drums"}});
	CHECK(groups(client).at(0).at("name") == "Drums");
	run(client, "channel.set", {{"channel", other}, {"solo", true}});
	run(client, "channel.set", {{"channel", b}, {"solo", true}, {"exclusive", true}, {"listen", true}});
	for (const ObjectId id : {a, b, c})
		CHECK(channelJson(client, id).at("solo") == true);
	CHECK(channelJson(client, other).at("solo") == false);
	CHECK(channelJson(client, a).at("listen") == true);
	run(client, "channel.set", {{"channel", c}, {"recordEnable", true}});
	CHECK(channelJson(client, a).at("recordEnable") == true);

	// linked false changes only the channel (Sus, reference manual p. 460).
	run(client, "channel.set", {{"channel", a}, {"volume", -20.0}, {"mute", true}, {"linked", false}});
	CHECK(channelJson(client, b).at("volume") == -10.0);
	CHECK(channelJson(client, b).at("mute") == false);

	// A channel is in one group at most: a new group takes it from the old one.
	const ObjectId second = groupOf(run(client, "linkGroup.add", {{"channels", {c, other}}}));
	CHECK(groups(client).at(0).at("channels") == Json({a, b}));
	CHECK(groups(client).at(1).at("name") == "Link Group 2");
	run(client, "channel.set", {{"channel", other}, {"volume", -3.0}});
	CHECK(channelJson(client, c).at("volume") == -3.0);

	// Removing a track takes its channel out of its group; unlinking removes the group, and undo brings it back.
	run(client, "track.remove", {{"track", trackOf(client, other)}});
	CHECK(groups(client).at(1).at("channels") == Json({c}));
	run(client, "linkGroup.remove", {{"group", second}});
	CHECK(groups(client).size() == 1);
	run(client, "history.undo");
	CHECK(groups(client).size() == 2);

	CHECK_THAT(reject(client, "linkGroup.add", {{"channels", Json::array()}}), ContainsSubstring("needs a channel"));
	CHECK_THAT(reject(client, "linkGroup.add", {{"channels", {a, a}}}), ContainsSubstring("twice"));
	CHECK_THAT(reject(client, "linkGroup.add", {{"channels", {999}}}), ContainsSubstring("no channel 999"));
	CHECK_THAT(reject(client, "linkGroup.set", {{"group", 999}}), ContainsSubstring("no link group 999"));
	CHECK_THAT(reject(client, "linkGroup.add", {{"channels", {a}}, {"vca", b}}), ContainsSubstring("VCA track"));
}

TEST_CASE("parameter.set passes on what its channel's link group links, unless linked is false", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId midi = add(client, "midi");
	const ObjectId other = add(client, "audio");
	run(client, "channel.set", {{"channel", b}, {"volume", -10.0}, {"pan", 0.5}});
	const ObjectId group = groupOf(run(client, "linkGroup.add", {{"channels", {a, b, midi}}, {"pan", true}}));
	const auto set = [&client](ObjectId channel, const Json& target, double value, const Json& linked = Json())
	{
		Json parameters{{"channel", channel}, {"target", target}, {"value", value}};
		if (!linked.is_null())
			parameters["linked"] = linked;
		run(client, "parameter.set", std::move(parameters));
	};
	const auto section = [](uint32_t parameter) { return Json{{"type", "strip"}, {"parameter", parameter}}; };
	const Json volume{{"type", "volume"}};
	const Json pan{{"type", "pan"}};
	const Json mute{{"type", "mute"}};

	// The fader and the pan move by as much as the channel's, and stop at their ends; a channel outside the group
	// keeps its own, and a MIDI channel has no fader to move.
	set(a, volume, -4.0);
	set(a, pan, 0.75);
	CHECK(channelJson(client, b).at("volume") == -14.0);
	CHECK(channelJson(client, b).at("pan") == 1.0);
	CHECK(channelJson(client, midi).at("volume") == 0.0);
	CHECK(channelJson(client, other).at("volume") == 0.0);

	// The group links neither the equalizer nor the dynamics yet, and never the pre section, which channel.set
	// doesn't pass on either.
	set(a, section(14), 6.0);   // EQ 1's gain
	set(a, section(51), -30.0); // the gate's threshold
	set(a, section(0), -6.0);   // the pre gain
	CHECK(channelJson(client, b).at("eq").at("bands").at(0).at("gain") == 0.0);
	CHECK(channelJson(client, b).at("strip").at("gate").at("threshold") == -40.0);
	CHECK(channelJson(client, b).at("pre").at("gain") == 0.0);
	CHECK(channelJson(client, midi).at("eq").at("bands").at(0).at("gain") == 0.0);

	run(client, "linkGroup.set", {{"group", group}, {"eq", true}, {"dynamics", true}, {"mute", true}});
	set(a, section(24), 3.0); // EQ 2's gain
	set(a, section(70), 1.0); // the limiter's switch
	set(a, section(0), -12.0);
	CHECK(channelJson(client, b).at("eq").at("bands").at(1).at("gain") == 3.0);
	CHECK(channelJson(client, b).at("strip").at("limiter").at("on") == true);
	CHECK(channelJson(client, b).at("pre").at("gain") == 0.0); // the pre gain stays the channel's own

	// The mute goes on as it is now, to the MIDI channel too, and one undo step takes it back everywhere.
	set(a, mute, 1.0);
	CHECK(channelJson(client, b).at("mute") == true);
	CHECK(channelJson(client, midi).at("mute") == true);
	run(client, "history.undo");
	CHECK(channelJson(client, a).at("mute") == false);
	CHECK(channelJson(client, b).at("mute") == false);
	CHECK(channelJson(client, midi).at("mute") == false);

	// linked false changes only the channel (Sus, reference manual p. 460).
	set(a, volume, 0.0, false);
	CHECK(channelJson(client, a).at("volume") == 0.0);
	CHECK(channelJson(client, b).at("volume") == -14.0);

	// The parameters of an instrument aren't linked: two instrument tracks in the group keep their own.
	const ObjectId one = add(client, "instrument");
	const ObjectId two = add(client, "instrument");
	run(client, "linkGroup.set", {{"group", group}, {"channels", {one, two}}});
	for (const ObjectId id : {one, two})
		run(client, "channel.set", {{"channel", id}, {"instrument", "testSynth"}});
	set(one, Json{{"type", "instrument"}, {"parameter", 0}}, 0.5);
	const Json level = Json::array({{{"parameter", 0}, {"value", 0.5}}});
	CHECK(channelJson(client, one).at("instrumentParameters") == level);
	CHECK(channelJson(client, two).at("instrumentParameters") == Json::array());
}

TEST_CASE("channel.set and parameter.set pass a fader and pan move on alike", "[unit]")
{
	// Both go through followLinkedMove: a channel with audio follows the fader and the pan, stopping at their ends, a
	// VCA fader's channel only the fader, a MIDI channel neither (#1384).
	for (const bool throughParameters : {false, true})
	{
		INFO((throughParameters ? "parameter.set" : "channel.set"));
		Engine engine;
		Client client(engine);
		const ObjectId a = add(client, "audio");
		const ObjectId b = add(client, "audio");
		const ObjectId midi = add(client, "midi");
		const ObjectId vca = add(client, "vca");
		run(client, "channel.set", {{"channel", b}, {"volume", 4.0}, {"pan", -0.5}});
		run(client, "channel.set", {{"channel", vca}, {"volume", -3.0}});
		run(client, "linkGroup.add", {{"channels", {a, b, midi, vca}}, {"pan", true}});
		const auto set = [&](const std::string& key, double value)
		{
			if (throughParameters)
				run(client, "parameter.set", {{"channel", a}, {"target", {{"type", key}}}, {"value", value}});
			else
				run(client, "channel.set", {{"channel", a}, {key, value}});
		};
		set("volume", 5.0);
		set("pan", -0.75);
		CHECK(channelJson(client, b).at("volume") == 6.0); // stops at the top of the fader
		CHECK(channelJson(client, b).at("pan") == -1.0);
		CHECK(channelJson(client, vca).at("volume") == 2.0);
		CHECK(channelJson(client, vca).at("pan") == 0.0);
		CHECK(channelJson(client, midi).at("volume") == 0.0);
		CHECK(channelJson(client, midi).at("pan") == 0.0);
	}

	// The fader stops at its bottom too, and at the project's top.
	Project project;
	project.maxVolume = 12.0;
	Channel to;
	to.volume = -140.0;
	to.pan = 0.5;
	followLinkedMove(project, to, "volume", -10.0);
	followLinkedMove(project, to, "pan", 0.25);
	CHECK(to.volume == g_minChannelVolume);
	CHECK(to.pan == 0.75);
	followLinkedMove(project, to, "volume", 200.0);
	CHECK(to.volume == 12.0);
}

TEST_CASE("linked faders and send levels keep their offsets through silence", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	run(client, "cue.add");
	const bool parameter = GENERATE(false, true);
	const std::string level = GENERATE("volume", "send", "cue");
	if (level == "cue" && parameter)
		return; // parameter.set has no cue sends
	CAPTURE(parameter, level);
	if (level != "cue")
		run(client, "linkGroup.add", {{"channels", {a, b}}, {"volume", true}, {"sends", true}});
	const auto levelOf = [&](ObjectId channel)
	{
		const Json json = channelJson(client, channel);
		if (level == "volume")
			return json.at("volume").get<double>();
		return json.at(level == "send" ? "sends" : "cueSends").at(0).at("level").get<double>();
	};
	const auto set = [&](ObjectId channel, double value, Json more = Json::object())
	{
		more["channel"] = channel;
		if (level == "cue" && channel == a)
			more["quickLink"] = Json::array({b}); // which no group links
		if (parameter)
		{
			more["target"] = level == "volume" ? Json{{"type", "volume"}} : Json{{"type", "sendLevel"}, {"number", 1}};
			more["value"] = value;
		}
		else if (level == "volume")
		{
			more["volume"] = value;
		}
		else if (level == "send")
		{
			more["sends"] = Json::array({Json{{"send", 1}, {"level", value}}});
		}
		else
		{
			more["cueSends"] = Json::array({Json{{"cue", 1}, {"level", value}}});
		}
		run(client, parameter ? "parameter.set" : "channel.set", std::move(more));
	};

	// Down to silence and back, at once and in steps: silence counts as -60 dB, the lowest step of the faders.
	set(b, -10.0, {{"linked", false}});
	set(a, g_minChannelVolume);
	CHECK(levelOf(b) == -70.0);
	set(a, 0.0);
	CHECK(levelOf(b) == -10.0);
	for (const double value : {-30.0, -60.0, -100.0, g_minChannelVolume, -80.0, -60.0, -20.0, 0.0})
		set(a, value);
	CHECK(levelOf(b) == -10.0);

	// A step out of silence isn't a move of 84 dB.
	set(a, g_minChannelVolume);
	set(b, -20.0, {{"linked", false}});
	set(a, -60.0);
	CHECK(levelOf(b) == -20.0);
	set(a, -59.0);
	CHECK(levelOf(b) == -19.0);

	// With absolute the linked ones take silence as it is, also from -60 dB.
	set(a, -60.0, {{"absolute", true}});
	set(a, g_minChannelVolume, {{"absolute", true}});
	CHECK(levelOf(b) == g_minChannelVolume);
}

TEST_CASE("VCA faders control one link group each, pass their buttons on and never control themselves", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json vcaTrack = run(client, "track.add", {{"type", "vca"}});
	CHECK(vcaTrack.at("track").at("name") == "VCA 01");
	const ObjectId vca = vcaTrack.at("channel").at("id").get<ObjectId>();
	CHECK(vcaTrack.at("channel").at("format") == "none");
	CHECK(vcaTrack.at("channel").at("output") == 0);
	const ObjectId main = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId c = add(client, "midi");

	// A VCA fader has a fader and buttons, but no pan, routing or audio.
	run(client, "channel.set", {{"channel", vca}, {"volume", -10.0}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", vca}, {"pan", 0.5}}), ContainsSubstring("no pan"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", vca}, {"output", 0}}), ContainsSubstring("no input"));
	CHECK_THAT(reject(client, "track.add", {{"type", "vca"}, {"format", "mono"}}), ContainsSubstring("no audio"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", vca}, {"format", "stereo"}}), ContainsSubstring("no audio"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", vca}, {"channels", 2}}), ContainsSubstring("no audio"));
	const Json parameters = run(client, "parameter.list", {{"channel", vca}}).at("parameters");
	REQUIRE(parameters.size() == 1);
	CHECK(parameters[0].at("target") == Json({{"type", "volume"}}));
	// A refusal of the strip's sections names the VCA track, not a MIDI one (#878).
	const Json preGain{{"type", "strip"}, {"parameter", 0}};
	CHECK_THAT(reject(client, "automationLane.add", {{"track", vcaTrack.at("track").at("id")}, {"target", preGain}}),
		ContainsSubstring("a VCA track has no channel strip sections"));
	CHECK_THAT(reject(client, "parameter.get", {{"channel", vca}, {"target", preGain}}),
		ContainsSubstring("a VCA channel has no channel strip sections"));

	// With a VCA fader, the group doesn't link the volume (reference manual p. 517).
	const ObjectId group = groupOf(run(client, "linkGroup.add", {{"channels", {a, b, c}}, {"vca", vca}}));
	CHECK(groups(client).at(0).at("volume") == false);
	CHECK_THAT(reject(client, "linkGroup.set", {{"group", group}, {"volume", true}}),
		ContainsSubstring("doesn't link the volume"));
	run(client, "channel.set", {{"channel", a}, {"volume", -6.0}});
	CHECK(channelJson(client, b).at("volume") == 0.0);

	// Its buttons go on to the group's channels, those that have them, and through nested VCA faders.
	const ObjectId top = groupOf(run(client, "linkGroup.add", {{"channels", {vca}}, {"vca", main}}));
	run(client, "channel.set", {{"channel", main}, {"mute", true}, {"solo", true}, {"listen", true}});
	for (const ObjectId id : {vca, a, b, c})
	{
		CHECK(channelJson(client, id).at("mute") == true);
		CHECK(channelJson(client, id).at("solo") == true);
	}
	CHECK(channelJson(client, a).at("listen") == true);
	CHECK(channelJson(client, c).at("listen") == false); // a MIDI channel has no listen
	run(client, "channel.set", {{"channel", vca}, {"recordEnable", true}, {"monitor", true}});
	CHECK(channelJson(client, b).at("recordEnable") == true);
	CHECK(channelJson(client, c).at("monitor") == true);
	// One undo step: the VCA fader's change and what it passed on.
	run(client, "history.undo");
	CHECK(channelJson(client, b).at("recordEnable") == false);

	// No loops, nor a VCA fader in the group it controls.
	CHECK_THAT(reject(client, "linkGroup.set", {{"group", group}, {"channels", {a, main}}}),
		ContainsSubstring("would control itself"));
	CHECK_THAT(reject(client, "linkGroup.set", {{"group", group}, {"channels", {a, vca}}}),
		ContainsSubstring("can't control a link group it is in"));

	// A VCA fader assigned to another group leaves the one it controlled, whose volume link comes back.
	const ObjectId other = groupOf(run(client, "linkGroup.add", {{"channels", {a}}, {"vca", main}}));
	CHECK(groups(client).at(1).at("vca") == 0);
	CHECK(groups(client).at(1).at("volume") == true);
	CHECK(groups(client).at(1).at("id") == top);
	CHECK(groups(client).at(0).at("channels") == Json({b, c})); // a went to the new group
	run(client, "linkGroup.set", {{"group", other}, {"vca", 0}});
	CHECK(groups(client).at(2).at("volume") == true);

	// Removing a VCA track leaves its group without a VCA fader; the group it was the only channel of goes.
	run(client, "track.remove", {{"track", trackOf(client, vca)}});
	REQUIRE(groups(client).size() == 2);
	CHECK(groups(client).at(0).at("vca") == 0);
	CHECK(groups(client).at(1).at("id") == other);
}

TEST_CASE("removing a VCA track turns its group's volume link back on, in one undo step", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId a = add(client, "audio");
	run(client, "linkGroup.add", {{"channels", {a}}, {"vca", vca}});
	CHECK(groups(client).at(0).at("volume") == false);

	// As when the group loses its VCA fader through linkGroup.set (reference manual p. 518).
	run(client, "track.remove", {{"track", trackOf(client, vca)}});
	CHECK(groups(client).at(0).at("vca") == 0);
	CHECK(groups(client).at(0).at("volume") == true);
	CHECK(lastEvent(client, "linkGroup.changed").at("group").at("volume") == true);
	run(client, "history.undo");
	CHECK(groups(client).at(0).at("vca") == vca);
	CHECK(groups(client).at(0).at("volume") == false);
}

TEST_CASE("a link group that loses all its channels goes, and its VCA fader stays", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId c = add(client, "audio");

	// Its channels move to another group, as linkGroup.add refuses a group without channels.
	const ObjectId first = groupOf(run(client, "linkGroup.add", {{"channels", {a, b}}, {"vca", vca}}));
	lastEvent(client, "linkGroup.removed");
	const ObjectId second = groupOf(run(client, "linkGroup.add", {{"channels", {a, b}}}));
	REQUIRE(groups(client).size() == 1);
	CHECK(groups(client).at(0).at("id") == second);
	CHECK(lastEvent(client, "linkGroup.removed") == Json({{"group", first}}));
	// Redo takes it away again.
	run(client, "history.undo");
	CHECK(groups(client).at(0).at("id") == first);
	run(client, "history.redo");
	REQUIRE(groups(client).size() == 1);
	CHECK(groups(client).at(0).at("id") == second);
	CHECK(lastEvent(client, "linkGroup.removed") == Json({{"group", first}}));
	// The VCA fader controls nothing now and can take another group.
	run(client, "linkGroup.set", {{"group", second}, {"vca", vca}});
	CHECK(groups(client).at(0).at("vca") == vca);
	run(client, "history.undo");
	run(client, "history.undo");
	REQUIRE(groups(client).size() == 1);
	CHECK(groups(client).at(0).at("id") == first);
	CHECK(groups(client).at(0).at("channels") == Json({a, b}));
	CHECK(groups(client).at(0).at("vca") == vca);

	// linkGroup.set taking a group's last channel.
	const ObjectId third = groupOf(run(client, "linkGroup.add", {{"channels", {c}}}));
	run(client, "linkGroup.set", {{"group", first}, {"channels", {a, b, c}}});
	REQUIRE(groups(client).size() == 1);
	CHECK(lastEvent(client, "linkGroup.removed") == Json({{"group", third}}));
	run(client, "history.undo");
	REQUIRE(groups(client).size() == 2);

	// Removing the tracks of its channels.
	run(client, "track.remove", {{"track", trackOf(client, c)}});
	REQUIRE(groups(client).size() == 1);
	CHECK(groups(client).at(0).at("id") == first);
	CHECK(lastEvent(client, "linkGroup.removed") == Json({{"group", third}}));
	run(client, "track.remove", {{"track", trackOf(client, a)}});
	run(client, "track.remove", {{"track", trackOf(client, b)}});
	CHECK(groups(client).empty());
	CHECK(channelJson(client, vca).at("id") == vca);
	run(client, "history.undo"); // b's track comes back, and the group with it
	REQUIRE(groups(client).size() == 1);
	CHECK(groups(client).at(0).at("channels") == Json({b}));
	CHECK(groups(client).at(0).at("vca") == vca);
	run(client, "history.redo");
	CHECK(groups(client).empty());

	// Turning off a folder's group channel takes it out of its group too.
	const Json folder = run(client, "track.add", {{"type", "folder"}, {"groupChannel", true}});
	const ObjectId folderChannel = folder.at("channel").at("id").get<ObjectId>();
	const ObjectId alone = groupOf(run(client, "linkGroup.add", {{"channels", {folderChannel}}}));
	const ObjectId d = add(client, "audio");
	const ObjectId withAudio = groupOf(run(client, "linkGroup.add", {{"channels", {d}}}));
	lastEvent(client, "linkGroup.removed");
	run(client, "track.set", {{"track", folder.at("track").at("id")}, {"groupChannel", false}});
	REQUIRE(groups(client).size() == 1);
	CHECK(lastEvent(client, "linkGroup.removed") == Json({{"group", alone}}));
	run(client, "history.undo");
	REQUIRE(groups(client).size() == 2);
	run(client, "linkGroup.set", {{"group", withAudio}, {"channels", {d, folderChannel}}});
	run(client, "track.set", {{"track", folder.at("track").at("id")}, {"groupChannel", false}});
	REQUIRE(groups(client).size() == 1);
	CHECK(groups(client).at(0).at("channels") == Json({d}));

	// Removing empty tracks takes their channels out of their groups, and a group without channels goes.
	lastEvent(client, "linkGroup.removed");
	REQUIRE(run(client, "track.removeEmpty").at("tracks").size() == 2); // d's track and the folder
	CHECK(groups(client).empty());
	CHECK(lastEvent(client, "linkGroup.removed") == Json({{"group", withAudio}}));
}

TEST_CASE("a VCA track added for tracks controls a new link group of their channels", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json audio = run(client, "track.add", {{"type", "audio"}});
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	const Json folder = run(client, "track.add", {{"type", "folder"}});
	const auto track = [](const Json& added) { return added.at("track").at("id").get<ObjectId>(); };

	// Add VCA Track to Selected Tracks (reference manual p. 517): the tracks' channels are linked, and the new VCA
	// fader controls them; a folder without a group channel has no channel to link. Add to Project 'VCA' Folder
	// (p. 154) puts it into the project's VCA folder.
	const Json vca = run(client, "track.add",
		{{"type", "vca"}, {"projectFolder", true}, {"tracks", {track(audio), track(midi), track(folder)}}});
	const Json group = groups(client).at(0);
	CHECK(group.at("channels") == Json{audio.at("channel").at("id"), midi.at("channel").at("id")});
	CHECK(group.at("vca") == vca.at("channel").at("id"));
	CHECK(group.at("volume") == false);
	const Json tracks = run(client, "project.get").at("tracks");
	const auto vcaFolder = std::find_if(tracks.begin(), tracks.end(),
		[&vca](const Json& item) { return item.at("id") == vca.at("track").at("parent"); });
	REQUIRE(vcaFolder != tracks.end());
	CHECK(vcaFolder->at("name") == "VCA");

	// One undo step takes back the track, its folder and the group.
	run(client, "history.undo");
	CHECK(groups(client).empty());
	CHECK(run(client, "project.get").at("tracks").size() == 3);
	CHECK_THAT(reject(client, "track.add", {{"type", "vca"}, {"tracks", {track(audio), track(audio)}}}),
		ContainsSubstring("twice"));
	CHECK_THAT(reject(client, "track.add", {{"type", "vca"}, {"tracks", {track(audio)}}, {"send", 1}}),
		ContainsSubstring("only effect tracks take a send"));
	CHECK(groups(client).empty());
}

TEST_CASE("new link groups get a name no other group has", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId c = add(client, "audio");
	const ObjectId d = add(client, "audio");
	const ObjectId first = groupOf(run(client, "linkGroup.add", {{"channels", {a}}}));
	run(client, "linkGroup.add", {{"channels", {b}}});
	run(client, "linkGroup.remove", {{"group", first}});

	// With one group, the next one would be Link Group 2, which that one is called.
	CHECK(run(client, "linkGroup.add", {{"channels", {c}}}).at("group").at("name") == "Link Group 3");
	// A name the user gave counts too.
	run(client, "linkGroup.set", {{"group", groups(client).at(0).at("id")}, {"name", "Link Group 4"}});
	CHECK(run(client, "linkGroup.add", {{"channels", {d}}}).at("group").at("name") == "Link Group 5");
	// A given name stays as it is, even one that is taken.
	CHECK(run(client, "linkGroup.add", {{"channels", {a}}, {"name", "Link Group 3"}}).at("group").at("name") ==
		"Link Group 3");
}

TEST_CASE("link groups link the routing, the inserts, the automation read/write and the selection (p. 458)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId midi = add(client, "midi");
	const Json added = run(client, "linkGroup.add", {{"channels", {a, b, midi}}});
	const ObjectId group = groupOf(added);
	CHECK(added.at("group") ==
		Json({{"id", group}, {"name", "Link Group 1"}, {"channels", {a, b, midi}}, {"volume", true}, {"pan", false},
			{"mute", false}, {"record", false}, {"eq", false}, {"dynamics", false}, {"sends", true}, {"inserts", false},
			{"automation", false}, {"routing", true}, {"selection", true}, {"vca", 0}}));

	const auto busNamed = [&client](const std::string& name)
	{
		const Json project = run(client, "project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("direction") == "output" && bus.at("name") == name)
				return bus.at("id").get<ObjectId>();
		FAIL("no output bus " << name);
	};
	const ObjectId stereoOut = busNamed("Stereo Out");
	const ObjectId other =
		run(client, "bus.add", {{"direction", "output"}, {"name", "Other"}}).at("bus").at("id").get<ObjectId>();

	// Routing: the output goes on as it is given; a MIDI channel keeps its own, as its output must be an instrument's.
	run(client, "channel.set", {{"channel", a}, {"output", other}});
	CHECK(channelJson(client, a).at("output") == other);
	CHECK(channelJson(client, b).at("output") == other);
	CHECK(channelJson(client, midi).at("output") == 0);
	run(client, "linkGroup.set", {{"group", group}, {"routing", false}});
	run(client, "channel.set", {{"channel", a}, {"output", stereoOut}});
	CHECK(channelJson(client, b).at("output") == other);
	run(client, "linkGroup.set", {{"group", group}, {"routing", true}});
	run(client, "channel.set", {{"channel", a}, {"output", stereoOut}, {"linked", false}});
	CHECK(channelJson(client, b).at("output") == other);
	run(client, "channel.set", {{"channel", a}, {"output", stereoOut}});
	CHECK(channelJson(client, b).at("output") == stereoOut);

	// Inserts, at the slot level (p. 460): one slot's settings go on to the same slot of the others, other slots stay.
	const auto insert = [&client](ObjectId channel, const char* plugin, int64_t index = -1)
	{
		Json parameters = {{"channel", channel}, {"plugin", plugin}};
		if (index >= 0)
			parameters["index"] = index;
		return run(client, "plugin.insert", std::move(parameters)).at("slot").at("id").get<ObjectId>();
	};
	const ObjectId eqA = insert(a, "builtin:eq");
	const ObjectId limiterA = insert(a, "builtin:limiter");
	const ObjectId eqB = insert(b, "builtin:eq");
	const ObjectId limiterB = insert(b, "builtin:limiter");
	const auto slot = [&client](ObjectId id) { return run(client, "plugin.get", {{"slot", id}}).at("slot"); };
	run(client, "plugin.set", {{"slot", eqA}, {"bypass", true}});
	CHECK(slot(eqB).at("bypass") == false); // the group doesn't link the inserts yet
	run(client, "linkGroup.set", {{"group", group}, {"inserts", true}});
	run(client, "plugin.set", {{"slot", eqA}, {"bypass", true}});
	CHECK(slot(eqA).at("bypass") == true);
	CHECK(slot(eqB).at("bypass") == true);       // slot 1 of b
	CHECK(slot(limiterB).at("bypass") == false); // its slot 2 stays
	CHECK(slot(limiterA).at("bypass") == false);
	run(client, "plugin.set", {{"slot", eqA}, {"bypass", false}, {"linked", false}});
	CHECK(slot(eqA).at("bypass") == false);
	CHECK(slot(eqB).at("bypass") == true);
	// Only the switch that was given goes on: bypassing A's slot leaves B's slot deactivated, and activating A's
	// leaves B's bypass alone.
	run(client, "plugin.set", {{"slot", eqB}, {"active", false}, {"linked", false}});
	CHECK(slot(eqA).at("active") == true);
	run(client, "plugin.set", {{"slot", eqA}, {"bypass", true}});
	CHECK(slot(eqB).at("bypass") == true);
	CHECK(slot(eqB).at("active") == false);
	CHECK(slot(eqA).at("active") == true);
	run(client, "plugin.set", {{"slot", eqA}, {"active", true}});
	CHECK(slot(eqB).at("active") == true);
	CHECK(slot(eqB).at("bypass") == true);
	// A plugin's parameter in a slot goes on to the same slot of the others by as much as it moved, stopping at its
	// ends (p. 460, without Abs).
	const Json targetA = {{"type", "plugin"}, {"slot", eqA}, {"parameter", 0}};
	const Json targetB = {{"type", "plugin"}, {"slot", eqB}, {"parameter", 0}};
	const auto valueOf = [&client](ObjectId channel, const Json& target)
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", target}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	run(client, "parameter.set", {{"channel", b}, {"target", targetB}, {"value", 0.2}, {"linked", false}});
	run(client, "parameter.set", {{"channel", a}, {"target", targetA}, {"value", 0.7}});
	CHECK(valueOf(a, targetA) == 0.7);
	CHECK(valueOf(b, targetB) == Catch::Approx(0.9)); // 0.2 + (0.7 - 0), not 0.7
	run(client, "parameter.set", {{"channel", a}, {"target", targetA}, {"value", 24.0}});
	CHECK(valueOf(b, targetB) == 24.0); // 0.9 + (24 - 0.7), stopped at the parameter's top
	// A slot with another plugin in it takes the switch, not the parameter.
	const ObjectId c = add(client, "audio");
	const ObjectId otherPlugin = insert(c, "builtin:gainPan");
	run(client, "linkGroup.set", {{"group", group}, {"channels", {a, b, c, midi}}});
	run(client, "plugin.set", {{"slot", eqA}, {"active", false}});
	CHECK(slot(otherPlugin).at("active") == false); // slot 1 of c, whatever plugin is in it
	const Json otherTarget = {{"type", "plugin"}, {"slot", otherPlugin}, {"parameter", 0}};
	const double otherBefore = valueOf(c, otherTarget);
	run(client, "parameter.set", {{"channel", a}, {"target", targetA}, {"value", 0.2}});
	CHECK(valueOf(c, otherTarget) == otherBefore); // a different plugin's slot keeps its own parameter

	// Automation read/write: a lane's read goes on to the linked channels' lanes for the same target.
	const auto laneOf = [&client](ObjectId channel)
	{
		return run(
			client, "automationLane.add", {{"track", trackOf(client, channel)}, {"target", {{"type", "volume"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	};
	const ObjectId laneA = laneOf(a);
	const ObjectId laneB = laneOf(b);
	const auto readOf = [&client](ObjectId lane)
	{
		const Json listed = run(client, "automationLane.list");
		for (const Json& item : listed.at("lanes"))
			if (item.at("id") == lane)
				return item.at("read").get<bool>();
		FAIL("no lane " << lane);
	};
	run(client, "automationLane.set", {{"lane", laneA}, {"read", false}});
	CHECK(readOf(laneB) == true); // the group doesn't link the automation read/write yet
	run(client, "linkGroup.set", {{"group", group}, {"automation", true}});
	run(client, "automationLane.set", {{"lane", laneA}, {"read", false}});
	CHECK(readOf(laneA) == false);
	CHECK(readOf(laneB) == false);
	run(client, "automationLane.set", {{"lane", laneA}, {"read", true}, {"linked", false}});
	CHECK(readOf(laneA) == true);
	CHECK(readOf(laneB) == false);
	// The write flag goes on the same way as the read flag.
	const auto writeOf = [&client](ObjectId lane)
	{
		const Json listed = run(client, "automationLane.list");
		for (const Json& item : listed.at("lanes"))
			if (item.at("id") == lane)
				return item.at("write").get<bool>();
		FAIL("no lane " << lane);
	};
	run(client, "automationLane.set", {{"lane", laneA}, {"write", true}});
	CHECK(writeOf(laneA) == true);
	CHECK(writeOf(laneB) == true);
	run(client, "automationLane.set", {{"lane", laneA}, {"write", false}, {"linked", false}});
	CHECK(writeOf(laneA) == false);
	CHECK(writeOf(laneB) == true);
	// Adding a lane with the write flag on passes it on too (a MIDI track's lanes are its mute and controllers).
	const ObjectId muteA =
		run(client, "automationLane.add", {{"track", trackOf(client, a)}, {"target", {{"type", "mute"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	CHECK(writeOf(muteA) == false);
	run(client, "automationLane.add",
		{{"track", trackOf(client, midi)}, {"target", {{"type", "mute"}}}, {"write", true}});
	CHECK(writeOf(muteA) == true);

	// Selection is a flag the views read (p. 460): on by default, changed by linkGroup.set.
	CHECK(groups(client).at(0).at("selection") == true);
	run(client, "linkGroup.set", {{"group", group}, {"selection", false}});
	CHECK(groups(client).at(0).at("selection") == false);
}

TEST_CASE("linked channels follow every input source, and a loop leaves one channel's own", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json busses = run(client, "project.get").at("busses");
	const ObjectId in = busses[0].at("id").get<ObjectId>();  // an input bus
	const ObjectId out = busses[1].at("id").get<ObjectId>(); // an output bus
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId group = add(client, "group");
	const ObjectId effect = add(client, "effect");
	const ObjectId other =
		run(client, "bus.add", {{"direction", "output"}, {"name", "Other"}}).at("bus").at("id").get<ObjectId>();
	groupOf(run(client, "linkGroup.add", {{"channels", {a, b}}})); // routing on by default

	// Both tracks play nowhere, so no audio of theirs can come back to them.
	run(client, "channel.set", {{"channel", a}, {"output", 0}});
	CHECK(channelJson(client, b).at("output") == 0);

	// The input goes on as it is given, to every source an audio track can record (reference manual pp. 472-473):
	// an input bus, an output bus, a group or an effect channel.
	for (const ObjectId source : {in, out, group, effect, other})
	{
		run(client, "channel.set", {{"channel", a}, {"input", source}});
		CHECK(channelJson(client, a).at("input") == source);
		CHECK(channelJson(client, b).at("input") == source);
	}
	run(client, "channel.set", {{"channel", a}, {"input", 0}});
	CHECK(channelJson(client, b).at("input") == 0);

	// b plays into the group, so a linked change that records the group would bring b's audio back to it: b keeps
	// its own input, a's changes, all in one undo step.
	run(client, "channel.set", {{"channel", b}, {"output", group}, {"linked", false}});
	run(client, "channel.set", {{"channel", a}, {"input", group}});
	CHECK(channelJson(client, a).at("input") == group);
	CHECK(channelJson(client, b).at("input") == 0);
	CHECK(channelJson(client, b).at("output") == group);
	run(client, "history.undo"); // one undo step takes the whole pass-on back
	CHECK(channelJson(client, a).at("input") == 0);
	CHECK(channelJson(client, b).at("output") == group);

	// The same through an output bus: b plays into it, so it keeps its own input while a records it.
	run(client, "channel.set", {{"channel", b}, {"output", other}, {"linked", false}});
	run(client, "channel.set", {{"channel", a}, {"input", other}});
	CHECK(channelJson(client, a).at("input") == other);
	CHECK(channelJson(client, b).at("input") == 0);
	CHECK(channelJson(client, b).at("output") == other);
}

TEST_CASE("linked equalizer, dynamics and send changes go on by as much as they moved, stopping at their ends (p. 460)",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	// channel.set's eq with one band's gain, and its send 1 with the given fields.
	const auto setEqGain = [&client](ObjectId channel, double gain)
	{
		Json bands = Json::array();
		bands.push_back(Json{{"band", 1}, {"gain", gain}});
		run(client, "channel.set", {{"channel", channel}, {"eq", {{"bands", std::move(bands)}}}});
	};
	const auto setSend = [&client](ObjectId channel, const Json& fields)
	{
		Json item = Json{{"send", 1}};
		item.merge_patch(fields);
		Json sends = Json::array();
		sends.push_back(std::move(item));
		run(client, "channel.set", {{"channel", channel}, {"sends", std::move(sends)}});
	};
	setEqGain(b, 2.0);
	setSend(b, Json{{"level", -6.0}});
	groupOf(run(client, "linkGroup.add", {{"channels", {a, b}}, {"eq", true}, {"dynamics", true}}));
	const auto gainOf = [&client](ObjectId channel)
	{ return channelJson(client, channel).at("eq").at("bands").at(0).at("gain").get<double>(); };
	const auto thresholdOf = [&client](ObjectId channel)
	{ return channelJson(client, channel).at("strip").at("gate").at("threshold").get<double>(); };
	const auto sendOf = [&client](ObjectId channel) { return channelJson(client, channel).at("sends").at(0); };

	// channel.set's eq: by as much as the band's gain moved.
	setEqGain(a, 5.0);
	CHECK(gainOf(a) == 5.0);
	CHECK(gainOf(b) == 7.0); // 2 + (5 - 0)
	// Stopping at the end.
	setEqGain(a, 24.0);
	CHECK(gainOf(b) == 24.0); // 7 + (24 - 5), stopped at the gain's top
	setEqGain(a, 10.0);
	CHECK(gainOf(b) == 10.0); // 24 + (10 - 24)
	// The pre section isn't linked, as channel.set doesn't pass it on either.
	run(client, "channel.set", {{"channel", a}, {"pre", {{"gain", -6.0}}}});
	CHECK(channelJson(client, b).at("pre").at("gain") == 0.0);

	// parameter.set passes a section's parameter on the same way.
	run(client, "parameter.set",
		{{"channel", a}, {"target", {{"type", "strip"}, {"parameter", 14}}}, {"value", 8.0}}); // EQ 1's gain
	CHECK(gainOf(a) == 8.0);
	CHECK(gainOf(b) == 8.0); // 10 + (8 - 10)
	// A switch goes on as it is.
	run(client, "parameter.set",
		{{"channel", a}, {"target", {{"type", "strip"}, {"parameter", 70}}}, {"value", 1.0}}); // the limiter's
	CHECK(channelJson(client, b).at("strip").at("limiter").at("on") == true);
	// The dynamics' numeric parameters move alike: the gate's threshold from -40 to -30 moves b's by 10.
	run(client, "channel.set", {{"channel", a}, {"strip", {{"gate", Json{{"threshold", -30.0}}}}}});
	CHECK(thresholdOf(a) == -30.0);
	CHECK(thresholdOf(b) == -30.0);

	// Sends: the level moves by as much as it did, stopping at its ends; on and pre-fader go on as given.
	setSend(a, Json{{"level", -3.0}, {"on", false}});
	CHECK(sendOf(a).at("level") == -3.0);
	CHECK(sendOf(b).at("level") == -9.0); // -6 + (-3 - 0)
	CHECK(sendOf(b).at("on") == false);
	run(client, "channel.set", {{"channel", b}, {"sends", {{{"send", 1}, {"level", -100.0}}}}, {"linked", false}});
	setSend(a, Json{{"level", -200.0}});
	CHECK(sendOf(b).at("level") == g_minChannelVolume); // stopped at the bottom

	// linked false changes only the channel (Sus, p. 460).
	Json bands = Json::array();
	bands.push_back(Json{{"band", 1}, {"gain", 0.0}});
	run(client, "channel.set", {{"channel", a}, {"eq", {{"bands", std::move(bands)}}}, {"linked", false}});
	CHECK(gainOf(a) == 0.0);
	CHECK(gainOf(b) == 8.0);
}

TEST_CASE("linked channels take a send panner's settings as given, except on a send that follows its channel's pan "
		  "(pp. 556-557)",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	groupOf(run(client, "linkGroup.add", {{"channels", {a, b}}}));
	const auto send = [&client](ObjectId channel, int number)
	{ return channelJson(client, channel).at("sends").at(number - 1); };
	const auto set = [&client](ObjectId channel, const Json& fields, bool linked = true, bool absolute = false)
	{
		run(client, "channel.set",
			{{"channel", channel}, {"sends", {fields}}, {"linked", linked}, {"absolute", absolute}});
	};

	// Send 2 of b follows b's pan, a's does not.
	set(b, {{"send", 2}, {"linkPan", true}}, false);
	set(a, {{"send", 1}, {"panner", "combined"}, {"panLeft", -0.5}, {"panRight", 0.25}, {"pan", 0.5}});
	CHECK(send(b, 1).at("panner") == "combined");
	CHECK(send(b, 1).at("panLeft") == -0.5);
	CHECK(send(b, 1).at("panRight") == 0.25);
	CHECK(send(b, 1).at("pan") == 0.5);
	const Json muted = {{"solo", false}, {"mute", true}, {"disabled", false}};
	set(a, {{"send", 1}, {"speakerStates", {{"Ls", {{"mute", true}}}}}});
	CHECK(send(b, 1).at("speakerStates") == Json{{"Ls", muted}});
	set(a, {{"send", 2}, {"speakerStates", {{"Ls", {{"mute", true}}}}}});
	CHECK(!send(b, 2).contains("speakerStates"));
	// With absolute, a linked send takes the whole state, not only the flags given.
	set(b, {{"send", 1}, {"speakerStates", {{"C", {{"disabled", true}}}}}}, false);
	set(a, {{"send", 1}, {"speakerStates", {{"Ls", {{"solo", true}, {"mute", false}}}}}}, true, true);
	CHECK(send(b, 1).at("speakerStates") == Json{{"Ls", {{"solo", true}, {"mute", false}, {"disabled", false}}}});

	// A send that follows its channel's pan keeps its settings, and takes the link switch.
	set(a, {{"send", 2}, {"pan", -0.75}});
	CHECK(send(b, 2).at("pan") == 0.0);
	CHECK(send(b, 2).at("linkPan") == true);
	set(a, {{"send", 3}, {"linkPan", true}});
	CHECK(send(b, 3).at("linkPan") == true);

	// One undo step, and linked false changes the channel alone.
	run(client, "history.undo");
	CHECK(send(b, 3).at("linkPan") == false);
	run(client, "channel.set", {{"channel", a}, {"sends", {{{"send", 1}, {"pan", -0.25}}}}, {"linked", false}});
	CHECK(send(b, 1).at("pan") == 0.5);
}

TEST_CASE("linked send pans move by as much as the channel's moved, or take its value with absolute (p. 460)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	groupOf(run(client, "linkGroup.add", {{"channels", {a, b}}}));
	const auto pan = [&client](ObjectId channel, int number)
	{ return channelJson(client, channel).at("sends").at(number - 1).at("pan").get<double>(); };
	const auto set = [&client](ObjectId channel, const Json& fields, bool linked = true, bool absolute = false)
	{
		run(client, "channel.set",
			{{"channel", channel}, {"sends", {fields}}, {"linked", linked}, {"absolute", absolute}});
	};

	// b's send 1 pan starts at 0.25: a's moving from 0 to 0.5 moves it to 0.75, then it stops at 1.
	set(b, {{"send", 1}, {"pan", 0.25}}, false);
	set(a, {{"send", 1}, {"pan", 0.5}});
	CHECK(pan(a, 1) == 0.5);
	CHECK(pan(b, 1) == 0.75);
	set(a, {{"send", 1}, {"pan", 1.0}});
	CHECK(pan(b, 1) == 1.0);

	// With absolute b takes a's value as it is.
	set(b, {{"send", 2}, {"pan", 0.25}}, false);
	set(a, {{"send", 2}, {"pan", 0.5}}, true, true);
	CHECK(pan(b, 2) == 0.5);

	// A follower's send that follows its channel's pan takes the pan as soon as the command unlinks it, by as much
	// as the pan moved.
	set(b, {{"send", 3}, {"linkPan", true}}, false);
	set(a, {{"send", 3}, {"linkPan", false}, {"pan", -0.5}});
	CHECK(channelJson(client, b).at("sends").at(2).at("linkPan") == false);
	CHECK(pan(b, 3) == -0.5);
}

TEST_CASE("with absolute, linked channels take the values as given (Abs, p. 460)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	run(client, "channel.set",
		{{"channel", b}, {"volume", -10.0}, {"pan", 0.5},
			{"eq", {{"bands", Json::array({Json{{"band", 1}, {"gain", 2.0}}})}}},
			{"sends", Json::array({Json{{"send", 1}, {"level", -6.0}}})}});
	run(client, "linkGroup.add", {{"channels", {a, b}}, {"pan", true}, {"eq", true}});
	const Json bands = Json::array({Json{{"band", 1}, {"gain", 5.0}}});
	const Json sends = Json::array({Json{{"send", 1}, {"level", -3.0}}});
	run(client, "channel.set",
		{{"channel", a}, {"volume", -4.0}, {"pan", -0.25}, {"eq", {{"bands", bands}}}, {"sends", sends},
			{"absolute", true}});
	const Json linked = channelJson(client, b);
	CHECK(linked.at("volume") == -4.0);
	CHECK(linked.at("pan") == -0.25);
	CHECK(linked.at("eq").at("bands").at(0).at("gain") == 5.0);
	CHECK(linked.at("sends").at(0).at("level") == -3.0);
	// Without it, by as much as they moved again.
	run(client, "channel.set", {{"channel", a}, {"volume", -6.0}});
	CHECK(channelJson(client, b).at("volume") == -6.0);
	run(client, "channel.set", {{"channel", b}, {"volume", -12.0}, {"linked", false}});
	run(client, "channel.set", {{"channel", a}, {"volume", -5.0}});
	CHECK(channelJson(client, b).at("volume") == -11.0);
}

TEST_CASE(
	"quickLink passes a change on to the channels given, as a group that links everything (Q-Link, p. 461)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId c = add(client, "audio");
	run(client, "channel.set", {{"channel", b}, {"volume", -10.0}});

	// By as much as it moved, the buttons as they are, in one undo step; channels not given stay.
	run(client, "channel.set", {{"channel", a}, {"volume", -4.0}, {"mute", true}, {"quickLink", {a, b}}});
	CHECK(channelJson(client, b).at("volume") == -14.0);
	CHECK(channelJson(client, b).at("mute") == true);
	CHECK(channelJson(client, c).at("volume") == 0.0);
	run(client, "history.undo");
	CHECK(channelJson(client, a).at("volume") == 0.0);
	CHECK(channelJson(client, b).at("volume") == -10.0);
	CHECK(channelJson(client, b).at("mute") == false);

	// With absolute, as given; also while linked is false (Sus only suspends the groups).
	run(client, "channel.set",
		{{"channel", a}, {"volume", -2.0}, {"quickLink", {b}}, {"absolute", true}, {"linked", false}});
	CHECK(channelJson(client, b).at("volume") == -2.0);

	CHECK_THAT(reject(client, "channel.set", {{"channel", a}, {"volume", -1.0}, {"quickLink", {999}}}),
		ContainsSubstring("no channel 999"));
	CHECK(channelJson(client, a).at("volume") == -2.0);
}

TEST_CASE("quickLink also passes on the pre section, the combined panner and the MIDI pan, and reaches the groups of "
		  "the channels given (Q-Link, p. 461)",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId c = add(client, "audio");
	run(client, "channel.set",
		{{"channel", b}, {"pre", {{"gain", 2.0}, {"lowCut", {{"frequency", 100.0}}}}}, {"panLeft", -0.5}});

	// Values by as much as they moved, switches as they are.
	run(client, "channel.set",
		{{"channel", a}, {"pre", {{"gain", 3.0}, {"phase", true}, {"lowCut", {{"on", true}, {"frequency", 50.0}}}}},
			{"panLeft", -0.25}, {"panRight", 0.5}, {"panBypass", true}, {"quickLink", {b}}});
	Json other = channelJson(client, b);
	CHECK(other.at("pre").at("gain") == 5.0);
	CHECK(other.at("pre").at("phase") == true);
	CHECK(other.at("pre").at("lowCut").at("on") == true);
	CHECK(other.at("pre").at("lowCut").at("frequency") == 130.0);
	CHECK(other.at("panLeft") == 0.25); // a's moved from -1 by 0.75
	CHECK(other.at("panRight") == 0.5);
	CHECK(other.at("panBypass") == true);
	// A group doesn't link them.
	run(client, "linkGroup.add", {{"channels", {a, c}}, {"pan", true}, {"eq", true}});
	run(client, "channel.set", {{"channel", a}, {"pre", {{"gain", 4.0}}}, {"panLeft", 0.0}});
	CHECK(channelJson(client, c).at("pre").at("gain") == 0.0);
	CHECK(channelJson(client, c).at("panLeft") == -1.0);

	// With absolute, as given.
	run(client, "channel.set",
		{{"channel", a}, {"pre", {{"gain", -6.0}}}, {"panRight", 0.25}, {"quickLink", {b}}, {"absolute", true}});
	other = channelJson(client, b);
	CHECK(other.at("pre").at("gain") == -6.0);
	CHECK(other.at("panRight") == 0.25);

	// A MIDI channel's pan.
	const ObjectId m = add(client, "midi");
	const ObjectId n = add(client, "midi");
	run(client, "channel.set", {{"channel", m}, {"midiPan", 64}});
	run(client, "channel.set", {{"channel", n}, {"midiPan", 64}, {"quickLink", {m}}});
	run(client, "channel.set", {{"channel", m}, {"midiPan", 40}});
	run(client, "channel.set", {{"channel", n}, {"midiPan", 74}, {"quickLink", {m}}});
	CHECK(channelJson(client, m).at("midiPan") == 50);

	// The channels given take their own groups along: d is linked to c on mute.
	const ObjectId d = add(client, "audio");
	run(client, "linkGroup.add", {{"channels", {c, d}}, {"mute", true}}); // takes c from a's group
	run(client, "channel.set", {{"channel", a}, {"mute", true}, {"quickLink", {c}}});
	CHECK(channelJson(client, c).at("mute") == true);
	CHECK(channelJson(client, d).at("mute") == true);
	CHECK(channelJson(client, b).at("mute") == false);
}

TEST_CASE("quickLink passes the cue sends on, which no group links (Q-Link, p. 461)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId m = add(client, "midi");
	run(client, "cue.add");
	run(client, "cue.add");
	const auto change = [&](ObjectId channel, Json send, Json more = Json::object())
	{
		more["channel"] = channel;
		more["cueSends"] = Json::array({std::move(send)});
		run(client, "channel.set", std::move(more));
	};
	const auto cue = [&](ObjectId channel, size_t slot)
	{ return channelJson(client, channel).at("cueSends").at(slot - 1); };
	change(b, {{"cue", 2}, {"level", -10.0}, {"pan", 0.5}});

	// Levels and pans by as much as they moved, stopping at their ends, the switches as they are, in one undo step.
	change(a, {{"cue", 2}, {"on", true}, {"level", -4.0}, {"pan", 0.75}, {"preFader", true}}, {{"quickLink", {b, m}}});
	CHECK(cue(b, 2) == Json{{"cue", 2}, {"on", true}, {"level", -14.0}, {"pan", 1.0}, {"preFader", true}});
	CHECK(cue(b, 1) == cue(a, 1));
	run(client, "history.undo");
	CHECK(cue(b, 2) == Json{{"cue", 2}, {"on", false}, {"level", -10.0}, {"pan", 0.5}, {"preFader", false}});
	// Only what the command gives goes on; with absolute as given.
	change(a, {{"cue", 2}, {"level", -3.0}}, {{"quickLink", {b}}, {"absolute", true}});
	CHECK(cue(b, 2) == Json{{"cue", 2}, {"on", false}, {"level", -3.0}, {"pan", 0.5}, {"preFader", false}});
	// Surround settings and speaker states go on as given.
	change(a, {{"cue", 2}, {"surround", {{"front", -1.0}}}, {"speakerStates", {{"Ls", {{"mute", true}}}}}},
		{{"quickLink", {b}}});
	CHECK(cue(b, 2).at("surround").at("front") == -1.0);
	CHECK(cue(b, 2).at("speakerStates") == Json{{"Ls", {{"solo", false}, {"mute", true}, {"disabled", false}}}});
	// A group doesn't link them.
	run(client, "linkGroup.add", {{"channels", {a, b}}, {"sends", true}});
	change(a, {{"cue", 2}, {"level", 0.0}});
	CHECK(cue(b, 2).at("level") == -3.0);
	// parameter.set passes a cue send's level on the same way, by as much as it moved, to the channels of Q-Link.
	run(client, "parameter.set",
		{{"channel", a}, {"target", {{"type", "cueSendLevel"}, {"number", 2}}}, {"value", -6.0}, {"quickLink", {b}}});
	CHECK(cue(a, 2).at("level") == -6.0);
	CHECK(cue(b, 2).at("level") == -9.0);
}

TEST_CASE("a link group with a VCA fader links only the sends and the routing (p. 458)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId c = add(client, "audio");
	// Giving the group a VCA fader turns the links it had off, except the sends and the routing.
	const ObjectId group =
		groupOf(run(client, "linkGroup.add", {{"channels", {a, b}}, {"mute", true}, {"eq", true}, {"pan", true}}));
	run(client, "linkGroup.set", {{"group", group}, {"vca", vca}});
	const Json linked = groups(client).at(0);
	CHECK(linked.at("sends") == true);
	CHECK(linked.at("routing") == true);
	for (const char* flag : {"volume", "pan", "mute", "record", "eq", "dynamics", "inserts", "automation", "selection"})
		CHECK(linked.at(flag) == false);

	// While the group has a VCA fader, the other links are refused when given, as the volume is; giving them false
	// is fine.
	for (const char* flag : {"volume", "pan", "mute", "record", "eq", "dynamics", "inserts", "automation", "selection"})
		CHECK_THAT(reject(client, "linkGroup.set", {{"group", group}, {flag, true}}), ContainsSubstring("VCA fader"));
	run(client, "linkGroup.set", {{"group", group}, {"mute", false}, {"eq", false}});
	CHECK(groups(client).at(0).at("mute") == false);
	// The same call that gives the group a VCA fader refuses them too, and the refused add leaves no group.
	CHECK_THAT(reject(client, "linkGroup.add", {{"channels", {c}}, {"vca", vca}, {"mute", true}}),
		ContainsSubstring("VCA fader"));
	CHECK(groups(client).size() == 1);

	// Taking the VCA fader away turns the volume link back on (p. 518); the rest stay off, and can be given again.
	run(client, "linkGroup.set", {{"group", group}, {"vca", 0}});
	CHECK(groups(client).at(0).at("volume") == true);
	CHECK(groups(client).at(0).at("eq") == false);
	CHECK(groups(client).at(0).at("routing") == true);
	CHECK(groups(client).at(0).at("sends") == true);
	run(client, "linkGroup.set", {{"group", group}, {"mute", true}});
	CHECK(groups(client).at(0).at("mute") == true);
}

TEST_CASE("link groups and VCA tracks are saved and loaded with the project", "[integration]")
{
	const test::TempDir dir;
	const std::string file = (dir.path() / "linked.dawproject").u8string();
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "group");
	const ObjectId c = add(client, "audio");
	run(client, "channel.set", {{"channel", vca}, {"volume", -4.5}});
	run(client, "linkGroup.add", {{"channels", {a, b}}, {"vca", vca}, {"name", "Strings"}});
	// A group without a VCA fader keeps the links it is given, the new ones too.
	run(client, "linkGroup.add",
		{{"channels", {c}}, {"name", "Horns"}, {"eq", true}, {"inserts", true}, {"automation", true},
			{"routing", false}, {"selection", true}, {"pan", true}});
	run(client, "channel.set", {{"channel", vca}, {"monitor", true}, {"recordEnable", true}, {"listen", true}});
	const Json vcaBefore = channelJson(client, vca);
	const Json before = run(client, "project.get");
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json after = run(client, "project.get");
	CHECK(after.at("linkGroups") == before.at("linkGroups"));
	CHECK(after.at("tracks").at(0).at("type") == "vca");
	CHECK(channelJson(client, vca).at("volume") == -4.5);
	CHECK(channelJson(client, vca) == vcaBefore); // its buttons too
	CHECK(channelJson(client, a).at("monitor") == true);
}

TEST_CASE("a VCA fader adds its volume to its channels', through nested VCA faders", "[integration]")
{
	Mixer mixer;
	const ObjectId vca = add(mixer.client, "vca");
	const ObjectId nested = add(mixer.client, "vca");
	run(mixer.client, "linkGroup.add", {{"channels", {mixer.track}}, {"vca", nested}});
	run(mixer.client, "linkGroup.add", {{"channels", {nested}}, {"vca", vca}});
	// The reference manual's example (p. 518): the channel at -3 dB, the nested VCA fader at -10 dB, the main one
	// from 0 to +4 dB: the channel plays at -9 dB.
	run(mixer.client, "channel.set", {{"channel", mixer.track}, {"volume", -3.0}});
	run(mixer.client, "channel.set", {{"channel", nested}, {"volume", -10.0}});
	run(mixer.client, "channel.set", {{"channel", vca}, {"volume", 4.0}});
	CHECK(channelJson(mixer.client, mixer.track).at("volume") == -3.0); // the channel's own fader stays
	// Combine Automation of VCA and Linked Channels (p. 516) on the nested VCA fader moves its -10 dB into the
	// channel's fader and resets it to 0 dB: the channel still plays at -9 dB.
	if (GENERATE(false, true))
	{
		run(mixer.client, "linkGroup.combineAutomation", {{"group", groups(mixer.client).at(0).at("id")}});
		CHECK(channelJson(mixer.client, mixer.track).at("volume") == -13.0);
		CHECK(channelJson(mixer.client, nested).at("volume") == 0.0);
		CHECK(channelJson(mixer.client, vca).at("volume") == 4.0);
	}
	run(mixer.client, "transport.play");
	checkGain(mixer.render(2000), [](int64_t) { return gain(-9.0); }, 1e-6);
}

TEST_CASE("a VCA fader's meter shows the summed level of its group's channels", "[integration]")
{
	// Two channels play the same sine; a VCA fader controls both, through a nested one, and another one nothing.
	Mixer mixer;
	const ObjectId second = add(mixer.client, "audio");
	run(mixer.client, "channel.set", {{"channel", second}, {"monitor", true}});
	const ObjectId nested = add(mixer.client, "vca");
	const ObjectId vca = add(mixer.client, "vca");
	const ObjectId alone = add(mixer.client, "vca");
	run(mixer.client, "linkGroup.add", {{"channels", {mixer.track, second}}, {"vca", nested}});
	run(mixer.client, "linkGroup.add", {{"channels", {nested}}, {"vca", vca}});
	run(mixer.client, "channel.set", {{"channel", nested}, {"volume", -6.0}});
	run(mixer.client, "transport.play");
	mixer.render(4800);
	const Json meters =
		run(mixer.client, "meter.get", {{"channels", {mixer.track, nested, vca, alone}}}).at("channels");
	REQUIRE(meters.size() == 4);
	const auto peak = [&meters](size_t meter) { return meters.at(meter).at("peak").at(0).get<double>(); };
	// After the faders, as the channels' meters: the sum of two equal sines is 6 dB louder.
	CHECK(peak(1) == Catch::Approx(peak(0) + 6.02).margin(0.05));
	CHECK(peak(2) == Catch::Approx(peak(1)).margin(1e-6));
	CHECK(meters.at(3).at("peak").empty());
	// meter.get lists the VCA channels too.
	const Json all = run(mixer.client, "meter.get").at("channels");
	CHECK(std::any_of(all.begin(), all.end(), [alone](const Json& meter) { return meter.at("channel") == alone; }));
}

TEST_CASE("VCA fader automation combines with the channels' own automation", "[integration]")
{
	// Combine Automation of VCA and Linked Channels (p. 516) writes the combined curve into the channel's volume
	// automation and resets the VCA fader: the output stays the same.
	const bool combine = GENERATE(false, true);
	const auto combineIf = [combine](Mixer& mixer, ObjectId vca)
	{
		if (!combine)
			return;
		run(mixer.client, "linkGroup.combineAutomation", {{"group", groups(mixer.client).at(0).at("id")}});
		CHECK(channelJson(mixer.client, vca).at("volume") == 0.0);
		const Json lanes = run(mixer.client, "automationLane.list").at("lanes");
		for (const Json& lane : lanes)
			CHECK(lane.at("points").empty() == (lane.at("track") == trackOf(mixer.client, vca)));
	};
	SECTION("a VCA ramp over a static channel fader")
	{
		Mixer mixer;
		const ObjectId vca = add(mixer.client, "vca");
		run(mixer.client, "linkGroup.add", {{"channels", {mixer.track}}, {"vca", vca}});
		run(mixer.client, "channel.set", {{"channel", mixer.track}, {"volume", -6.0}});
		mixer.automate(vca,
			{{{"position", 500}, {"value", 0.0}}, {{"position", 2500}, {"value", -12.0}, {"shape", "step"}},
				{{"position", 3000}, {"value", 3.0}}});
		combineIf(mixer, vca);
		run(mixer.client, "transport.play");
		checkGain(
			mixer.render(4000),
			[](int64_t at)
			{
				if (at >= 3000)
					return gain(-6.0) * gain(3.0);
				return gain(-6.0) * (at < 2500 ? ramp(at, 500, 0.0, 2500, -12.0) : gain(-12.0));
			},
			1e-6);
	}
	SECTION("a VCA ramp over a channel's own ramp")
	{
		Mixer mixer(100);
		const ObjectId vca = add(mixer.client, "vca");
		run(mixer.client, "linkGroup.add", {{"channels", {mixer.track}}, {"vca", vca}});
		run(mixer.client, "channel.set", {{"channel", vca}, {"volume", -20.0}}); // automation overrides it
		mixer.automate(vca, {{{"position", 0}, {"value", 0.0}}, {{"position", 4000}, {"value", -12.0}}});
		mixer.automate(mixer.track, {{{"position", 1000}, {"value", 0.0}}, {{"position", 3000}, {"value", -20.0}}});
		combineIf(mixer, vca);
		run(mixer.client, "transport.play");
		// Where both move, the product plays in straight pieces: close to the exact one.
		checkGain(
			mixer.render(4500),
			[](int64_t at) { return ramp(at, 0, 0.0, 4000, -12.0) * ramp(at, 1000, 0.0, 3000, -20.0); }, 1e-3);
	}
	SECTION("trim curves kept apart (#122): each lane plays its curve trimmed, and once combined it plays as before")
	{
		Mixer mixer;
		const ObjectId vca = add(mixer.client, "vca");
		run(mixer.client, "linkGroup.add", {{"channels", {mixer.track}}, {"vca", vca}});
		mixer.automate(vca, {{{"position", 0}, {"value", 0.0}, {"shape", "step"}}});
		mixer.automate(mixer.track, {{{"position", 0}, {"value", -3.0}, {"shape", "step"}}});
		const Json lanes = run(mixer.client, "automationLane.list").at("lanes");
		for (const Json& lane : lanes)
		{
			const bool ofVca = lane.at("track") == trackOf(mixer.client, vca);
			run(mixer.client, "automationLane.set",
				{{"lane", lane.at("id")},
					{"trim",
						Json::array({{{"position", ofVca ? 1000 : 2000}, {"value", ofVca ? -2.0 : -6.0},
							{"shape", "step"}}})}});
		}
		combineIf(mixer, vca);
		const Json combined = run(mixer.client, "automationLane.list").at("lanes");
		for (const Json& lane : combined)
			CHECK(lane.at("trim").empty() == combine);
		run(mixer.client, "transport.play");
		checkGain(
			mixer.render(4000),
			[](int64_t at) { return gain(-3.0 + (at < 1000 ? 0.0 : -2.0) + (at < 2000 ? 0.0 : -6.0)); }, 1e-6);
	}
	SECTION("virgin territory: the gaps of both play their static volumes")
	{
		Mixer mixer;
		const ObjectId vca = add(mixer.client, "vca");
		run(mixer.client, "linkGroup.add", {{"channels", {mixer.track}}, {"vca", vca}});
		run(mixer.client, "automation.set", {{"virginTerritory", true}});
		run(mixer.client, "channel.set", {{"channel", vca}, {"volume", -6.0}});
		mixer.automate(vca, {{{"position", 1000}, {"value", 0.0}}, {{"position", 2000}, {"value", 0.0}}});
		mixer.automate(mixer.track, {{{"position", 500}, {"value", -3.0}}, {{"position", 3500}, {"value", -3.0}}});
		combineIf(mixer, vca);
		run(mixer.client, "transport.play");
		checkGain(
			mixer.render(4000),
			[](int64_t at)
			{
				const double own = at < 500 || at >= 3500 ? 0.0 : -3.0;
				const double fader = at < 1000 || at >= 2000 ? -6.0 : 0.0;
				return gain(own + fader);
			},
			1e-6);
	}
}

TEST_CASE("combining a VCA fader's automation into its channels is one undo step (p. 516)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId midi = add(client, "midi");
	const ObjectId plain = groupOf(run(client, "linkGroup.add", {{"channels", {b}}}));
	const ObjectId group = groupOf(run(client, "linkGroup.add", {{"channels", {a, midi}}, {"vca", vca}}));
	CHECK_THAT(reject(client, "linkGroup.combineAutomation", {{"group", plain}}), ContainsSubstring("no VCA fader"));
	CHECK_THAT(reject(client, "linkGroup.combineAutomation", {{"group", 12345}}), ContainsSubstring("no link group"));

	run(client, "channel.set", {{"channel", a}, {"volume", -6.0}});
	run(client, "channel.set", {{"channel", vca}, {"volume", 3.0}});
	const ObjectId lane =
		run(client, "automationLane.add", {{"track", trackOf(client, vca)}, {"target", {{"type", "volume"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}, {{"position", 960}, {"value", 0.0}}}}});
	const Json before = run(client, "project.get");
	lastEvent(client, "");
	run(client, "linkGroup.combineAutomation", {{"group", group}});

	// The channel's volume lane takes the combined curve: its fader (-6 dB) plus the VCA fader's curve.
	CHECK(channelJson(client, vca).at("volume") == 0.0);
	CHECK(channelJson(client, a).at("volume") == -3.0); // with the VCA fader's static +3 dB, for its gaps
	const Json added = lastEvent(client, "automationLane.added");
	REQUIRE(!added.is_null());
	CHECK(added.at("lane").at("track") == trackOf(client, a));
	Json combined;
	const Json lanes = run(client, "automationLane.list").at("lanes");
	for (const Json& each : lanes)
		if (each.at("track") == trackOf(client, a))
			combined = each;
	REQUIRE(!combined.is_null());
	CHECK(combined.at("read") == true);
	REQUIRE(combined.at("points").size() == 2);
	CHECK(combined.at("points").at(0).at("value").get<double>() == Catch::Approx(-12.0).margin(1e-9));
	CHECK(combined.at("points").at(1).at("value").get<double>() == Catch::Approx(-6.0).margin(1e-9));
	CHECK(combined.at("points").at(1).at("position") == 960);
	// The MIDI channel has no volume, so no lane; the VCA fader's own lane is reset to its static value line.
	for (const Json& each : run(client, "automationLane.list").at("lanes").get<std::vector<Json>>())
	{
		CHECK(each.at("track") != trackOf(client, midi));
		if (each.at("id") == lane)
			CHECK(each.at("points").empty());
	}

	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
}

TEST_CASE(
	"combining a static VCA fader moves its channels' own volume curves and keeps silent channels silent (p. 516)",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId silent = add(client, "audio");
	const ObjectId group = groupOf(run(client, "linkGroup.add", {{"channels", {a, silent}}, {"vca", vca}}));
	run(client, "channel.set", {{"channel", silent}, {"volume", g_minChannelVolume}});
	run(client, "channel.set", {{"channel", vca}, {"volume", 3.0}});
	const ObjectId lane =
		run(client, "automationLane.add", {{"track", trackOf(client, a)}, {"target", {{"type", "volume"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}, {{"position", 960}, {"value", 0.0}}}}});
	run(client, "linkGroup.combineAutomation", {{"group", group}});

	CHECK(channelJson(client, vca).at("volume") == 0.0);
	CHECK(channelJson(client, silent).at("volume") == g_minChannelVolume); // not -141 dB
	Json combined;
	const Json lanes = run(client, "automationLane.list").at("lanes");
	for (const Json& each : lanes)
		if (each.at("id") == lane)
			combined = each;
	REQUIRE(!combined.is_null());
	REQUIRE(combined.at("points").size() == 2);
	CHECK(combined.at("points").at(0).at("value").get<double>() == Catch::Approx(-3.0).margin(1e-9));
	CHECK(combined.at("points").at(1).at("value").get<double>() == Catch::Approx(3.0).margin(1e-9));
	CHECK(combined.at("points").at(1).at("position") == 960);
}

TEST_CASE("channels leaving a VCA fader keep the combined automation with keepAutomation (pp. 461, 516, 518)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId group = groupOf(run(client, "linkGroup.add", {{"channels", {a, b}}, {"vca", vca}}));
	run(client, "channel.set", {{"channel", a}, {"volume", -6.0}});
	run(client, "channel.set", {{"channel", vca}, {"volume", 3.0}});
	const ObjectId vcaLane =
		run(client, "automationLane.add", {{"track", trackOf(client, vca)}, {"target", {{"type", "volume"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", vcaLane}, {"points", {{{"position", 0}, {"value", -6.0}}, {{"position", 960}, {"value", 0.0}}}}});
	const auto laneOf = [&client](ObjectId channel)
	{
		const Json lanes = run(client, "automationLane.list").at("lanes");
		for (const Json& each : lanes)
			if (each.at("track") == trackOf(client, channel))
				return each;
		return Json();
	};
	// a plays its -6 dB plus the VCA fader's curve: -12 dB, then -6 dB.
	const auto checkCombined = [&](ObjectId channel, double own)
	{
		CHECK(channelJson(client, channel).at("volume") == own + 3.0);
		const Json lane = laneOf(channel);
		REQUIRE(!lane.is_null());
		REQUIRE(lane.at("points").size() == 2);
		CHECK(lane.at("points").at(0).at("value").get<double>() == Catch::Approx(own - 6.0).margin(1e-9));
		CHECK(lane.at("points").at(1).at("value").get<double>() == Catch::Approx(own).margin(1e-9));
	};
	const auto checkOwn = [&](ObjectId channel, double own)
	{
		CHECK(channelJson(client, channel).at("volume") == own);
		CHECK(laneOf(channel).is_null());
	};
	const Json before = run(client, "project.get");
	const bool keep = GENERATE(false, true);
	SECTION("a channel leaves the group")
	{
		run(client, "linkGroup.set", {{"group", group}, {"channels", {b}}, {"keepAutomation", keep}});
		if (keep)
			checkCombined(a, -6.0);
		else
			checkOwn(a, -6.0);
		checkOwn(b, 0.0); // still under the VCA fader
	}
	SECTION("a channel moves into another group")
	{
		run(client, "linkGroup.add", {{"channels", {a}}, {"keepAutomation", keep}});
		if (keep)
			checkCombined(a, -6.0);
		else
			checkOwn(a, -6.0);
	}
	SECTION("the VCA fader leaves the group, or the group goes")
	{
		if (GENERATE(false, true))
			run(client, "linkGroup.set", {{"group", group}, {"vca", 0}, {"keepAutomation", keep}});
		else
			run(client, "linkGroup.remove", {{"group", group}, {"keepAutomation", keep}});
		if (keep)
		{
			checkCombined(a, -6.0);
			checkCombined(b, 0.0);
		}
		else
		{
			checkOwn(a, -6.0);
			checkOwn(b, 0.0);
		}
	}
	// The VCA fader keeps its own automation and fader.
	CHECK(channelJson(client, vca).at("volume") == 3.0);
	CHECK(laneOf(vca).at("points").size() == 2);
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
}

TEST_CASE(
	"a channel leaving nested VCA faders keeps what all of them add, a nested fader leaving only its own", "[unit]")
{
	// The reference manual's example (p. 518): the channel at -3 dB, the nested VCA fader at -10 dB, the main one at
	// +4 dB.
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId nested = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId inner = groupOf(run(client, "linkGroup.add", {{"channels", {a}}, {"vca", nested}}));
	const ObjectId outer = groupOf(run(client, "linkGroup.add", {{"channels", {nested}}, {"vca", vca}}));
	run(client, "channel.set", {{"channel", a}, {"volume", -3.0}});
	run(client, "channel.set", {{"channel", nested}, {"volume", -10.0}});
	run(client, "channel.set", {{"channel", vca}, {"volume", 4.0}});
	SECTION("the channel leaves")
	{
		run(client, "linkGroup.remove", {{"group", inner}, {"keepAutomation", true}});
		CHECK(channelJson(client, a).at("volume") == -9.0);
		CHECK(channelJson(client, nested).at("volume") == -10.0);
	}
	SECTION("the nested VCA fader leaves: it takes the main one's, which the channel then plays through it")
	{
		run(client, "linkGroup.remove", {{"group", outer}, {"keepAutomation", true}});
		CHECK(channelJson(client, a).at("volume") == -3.0);
		CHECK(channelJson(client, nested).at("volume") == -6.0);
	}
	// The nested VCA fader was made first, so it has the smaller id: the channel still takes in the faders as they
	// were before the change, not the nested one after it took in the main one.
	SECTION("the main VCA fader takes the inner group: the channel keeps the nested one's, which keeps the main one's")
	{
		run(client, "linkGroup.set", {{"group", inner}, {"vca", vca}, {"keepAutomation", true}});
		CHECK(channelJson(client, a).at("volume") == -13.0);
		CHECK(channelJson(client, nested).at("volume") == -6.0);
	}
	SECTION("the channel and the nested VCA fader are linked in a new group")
	{
		run(client, "linkGroup.add", {{"channels", {a, nested}}, {"keepAutomation", true}});
		CHECK(channelJson(client, a).at("volume") == -9.0);
		CHECK(channelJson(client, nested).at("volume") == -6.0);
	}
}

TEST_CASE("newVca makes a new VCA track control the link group, in the same undo step (p. 517)", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const auto vcaChannels = [&client]()
	{
		std::vector<ObjectId> found;
		const Json project = run(client, "project.get");
		for (const Json& track : project.at("tracks"))
			if (track.at("type") == "vca")
				found.push_back(track.at("channel").get<ObjectId>());
		return found;
	};
	const Json before = run(client, "project.get");
	const Json added =
		run(client, "linkGroup.add", {{"channels", {a}}, {"name", "Drums"}, {"newVca", true}}).at("group");
	REQUIRE(vcaChannels().size() == 1);
	CHECK(added.at("vca") == vcaChannels().at(0));
	CHECK(added.at("name") == "Drums");
	CHECK(added.at("volume") == false);
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);

	const ObjectId plain = groupOf(run(client, "linkGroup.add", {{"channels", {b}}}));
	const Json changed = run(client, "linkGroup.set", {{"group", plain}, {"newVca", true}}).at("group");
	REQUIRE(vcaChannels().size() == 1);
	CHECK(changed.at("vca") == vcaChannels().at(0));
	CHECK_THAT(reject(client, "linkGroup.set", {{"group", plain}, {"newVca", true}, {"vca", 0}}),
		ContainsSubstring("not both"));
	CHECK(vcaChannels().size() == 1); // a refused command adds no track
}

TEST_CASE("parameter.set and quickControl.set take absolute and quickLink as channel.set does (Abs, Q-Link, "
		  "pp. 460-461)",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = add(client, "audio");
	const ObjectId b = add(client, "audio");
	const ObjectId c = add(client, "audio");
	const ObjectId d = add(client, "audio");
	run(client, "channel.set", {{"channel", b}, {"volume", -10.0}});
	run(client, "linkGroup.add", {{"channels", {a, b}}, {"eq", true}, {"inserts", true}});
	run(client, "linkGroup.add", {{"channels", {c, d}}}); // links the volume
	const auto set = [&client](ObjectId channel, const Json& target, double value, const Json& more = Json::object())
	{
		Json parameters = {{"channel", channel}, {"target", target}, {"value", value}};
		parameters.update(more);
		run(client, "parameter.set", std::move(parameters));
	};
	const auto valueOf = [&client](ObjectId channel, const Json& target)
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", target}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const Json volume = {{"type", "volume"}};
	const Json eqGain = {{"type", "strip"}, {"parameter", 14}}; // EQ 1's gain
	const Json preGain = {{"type", "strip"}, {"parameter", 0}};

	// Abs: the linked channels take the value as given.
	set(a, volume, -4.0, {{"absolute", true}});
	CHECK(valueOf(b, volume) == -4.0);
	set(b, eqGain, 2.0, {{"linked", false}});
	set(a, eqGain, 5.0, {{"absolute", true}});
	CHECK(valueOf(b, eqGain) == 5.0);
	const auto insert = [&client](ObjectId channel)
	{
		return run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	};
	const Json pluginA = {{"type", "plugin"}, {"slot", insert(a)}, {"parameter", 0}};
	const Json pluginB = {{"type", "plugin"}, {"slot", insert(b)}, {"parameter", 0}};
	const Json pluginC = {{"type", "plugin"}, {"slot", insert(c)}, {"parameter", 0}};
	set(b, pluginB, 0.2, {{"linked", false}});
	set(a, pluginA, 0.7, {{"absolute", true}});
	CHECK(valueOf(b, pluginB) == 0.7);

	// Q-Link: the channels given take the change by as much as it moved, with their own group mates, in one undo
	// step; the plugin's parameter in the same slot, and the pre section, which no group links.
	set(a, volume, -6.0, {{"quickLink", {c}}});
	CHECK(valueOf(b, volume) == -6.0);
	CHECK(valueOf(c, volume) == -2.0);
	CHECK(valueOf(d, volume) == -2.0);
	run(client, "history.undo");
	CHECK(valueOf(a, volume) == -4.0);
	CHECK(valueOf(c, volume) == 0.0);
	CHECK(valueOf(d, volume) == 0.0);
	set(a, pluginA, 0.9, {{"quickLink", {c}}});
	CHECK(valueOf(c, pluginC) == Catch::Approx(0.2)); // 0 + (0.9 - 0.7)
	set(a, preGain, 3.0, {{"quickLink", {c}}});
	CHECK(valueOf(c, preGain) == 3.0);
	CHECK(valueOf(b, preGain) == 0.0); // the group doesn't link the pre section
	// Also while linked is false, which suspends only the groups; with absolute, as given.
	set(a, volume, -8.0, {{"quickLink", {c}}, {"linked", false}, {"absolute", true}});
	CHECK(valueOf(c, volume) == -8.0);
	CHECK(valueOf(b, volume) == -4.0);
	CHECK(valueOf(d, volume) == 0.0);
	CHECK_THAT(
		reject(client, "parameter.set", {{"channel", a}, {"target", volume}, {"value", 0.0}, {"quickLink", {999}}}),
		ContainsSubstring("no channel 999"));
	CHECK(valueOf(a, volume) == -8.0);

	// A send's level goes on like the fader: to the group, which links the sends, and to the Q-Link channels, by as
	// much as it moved and stopping at its ends, or as given with absolute; a channel without sends is left out.
	const Json send = {{"type", "sendLevel"}, {"number", 1}};
	const ObjectId midi = add(client, "midi");
	set(a, send, -20.0, {{"linked", false}});
	set(b, send, -10.0, {{"linked", false}});
	set(a, send, -14.0, {{"quickLink", {c, midi}}});
	CHECK(valueOf(b, send) == -4.0);
	CHECK(valueOf(c, send) == 6.0);
	CHECK(valueOf(d, send) == 6.0); // c's group mate
	const double top =
		run(client, "parameter.get", {{"channel", a}, {"target", send}}).at("parameter").at("maximum").get<double>();
	set(a, send, top); // b would go 20 dB up, beyond its end
	CHECK(valueOf(b, send) == top);
	set(a, send, -30.0, {{"absolute", true}, {"quickLink", {c}}});
	CHECK(valueOf(b, send) == -30.0);
	CHECK(valueOf(c, send) == -30.0);

	// The combined panner's sides, which no group links, go on only to the Q-Link channels.
	const Json panLeft = {{"type", "panLeft"}};
	set(a, panLeft, -0.5, {{"quickLink", {c}}});
	CHECK(valueOf(c, panLeft) == -0.5); // -1 + 0.5
	CHECK(valueOf(b, panLeft) == -1.0);
	set(c, panLeft, -0.75, {{"linked", false}});
	set(a, panLeft, 0.0, {{"quickLink", {c}}});
	CHECK(valueOf(c, panLeft) == -0.25); // by as much as it moved
	set(a, panLeft, 0.25, {{"quickLink", {c}}, {"absolute", true}});
	CHECK(valueOf(c, panLeft) == 0.25);
	CHECK(valueOf(b, panLeft) == -1.0);

	// quickControl.set alike.
	const ObjectId track = trackOf(client, a);
	run(client, "quickControl.assign", {{"track", track}, {"slot", 0}, {"target", volume}});
	run(client, "quickControl.set",
		{{"track", track}, {"slot", 0}, {"value", -1.0}, {"quickLink", {c}}, {"absolute", true}});
	CHECK(valueOf(c, volume) == -1.0);
	CHECK(valueOf(b, volume) == -1.0);
}

TEST_CASE("automationLane.combined gives the volume curve a channel plays through the VCA faders that control it "
		  "(p. 519)",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId vca = add(client, "vca");
	const ObjectId outer = add(client, "vca");
	const ObjectId a = add(client, "audio");
	const ObjectId free = add(client, "audio");
	const ObjectId midi = add(client, "midi");
	run(client, "linkGroup.add", {{"channels", {a, midi}}, {"vca", vca}});
	run(client, "linkGroup.add", {{"channels", {vca}}, {"vca", outer}}); // nested (p. 518)
	run(client, "channel.set", {{"channel", a}, {"volume", -6.0}});
	run(client, "channel.set", {{"channel", outer}, {"volume", 2.0}});
	const auto combined = [&client](ObjectId channel)
	{ return run(client, "automationLane.combined", {{"track", trackOf(client, channel)}}).at("points"); };

	// Static faders only: no curve.
	CHECK(combined(a).empty());
	const ObjectId lane =
		run(client, "automationLane.add", {{"track", trackOf(client, vca)}, {"target", {{"type", "volume"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}, {{"position", 960}, {"value", 0.0}}}}});

	// A channel without automation shows the VCA fader's curve, moved by its fader and the outer VCA fader's.
	Json points = combined(a);
	REQUIRE(points.size() == 2);
	CHECK(points.at(0).at("position") == 0);
	CHECK(points.at(0).at("value").get<double>() == Catch::Approx(-10.0).margin(1e-9)); // -6 - 6 + 2
	CHECK(points.at(1).at("position") == 960);
	CHECK(points.at(1).at("value").get<double>() == Catch::Approx(-4.0).margin(1e-9)); // -6 + 0 + 2
	// A channel with its own automation shows both combined.
	const ObjectId own =
		run(client, "automationLane.add", {{"track", trackOf(client, a)}, {"target", {{"type", "volume"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", own}, {"points", {{{"position", 0}, {"value", 0.0}}, {{"position", 960}, {"value", 0.0}}}}});
	points = combined(a);
	REQUIRE(points.size() >= 2);
	CHECK(points.front().at("value").get<double>() == Catch::Approx(-4.0).margin(1e-9)); // 0 - 6 + 2
	CHECK(points.back().at("value").get<double>() == Catch::Approx(2.0).margin(1e-9));   // 0 + 0 + 2
	// A nested VCA fader's through the one above.
	points = combined(vca);
	REQUIRE(points.size() == 2);
	CHECK(points.at(0).at("value").get<double>() == Catch::Approx(-4.0).margin(1e-9)); // -6 + 2
	CHECK(points.at(1).at("value").get<double>() == Catch::Approx(2.0).margin(1e-9));
	CHECK(points.at(0).at("shape") == "linear");
	CHECK_FALSE(points.at(0).contains("curve"));
	// A bent segment of the VCA fader's over a static channel fader keeps its shape and its curve value.
	run(client, "automationLane.remove", {{"lane", own}});
	const Json first = run(client, "project.get").at("automation");
	ObjectId bent = 0;
	for (const Json& each : first)
		if (each.at("id") == lane)
			bent = each.at("points").at(0).at("id").get<ObjectId>();
	run(client, "automationPoint.set",
		{{"lane", lane}, {"points", {{{"id", bent}, {"shape", "curve"}, {"curve", 0.5}}}}});
	points = combined(a);
	REQUIRE(points.size() == 2);
	CHECK(points.at(0).at("shape") == "curve");
	CHECK(points.at(0).at("curve").get<double>() == 0.5);
	// No curve for a channel no VCA fader controls, or for a MIDI channel, which has no volume.
	CHECK(combined(free).empty());
	CHECK(combined(midi).empty());
	CHECK_THAT(reject(client, "automationLane.combined", {{"track", 12345}}), ContainsSubstring("no track"));
	// A query: the project stays as it is.
	const Json before = run(client, "project.get");
	combined(a);
	CHECK(run(client, "project.get") == before);
}
