// SPDX-License-Identifier: GPL-3.0-or-later
// The mixer Functions menu's items that change channels (#542, docs/features/mixer-window.md, reference manual
// pp. 461-463): mixer.resetChannels, mixer.saveChannels and mixer.loadChannels. tests/mixerfunctions_ui_tests.cpp
// drives the menu items themselves.
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;
using engine::ObjectId;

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

		ObjectId channel(const std::string& type)
		{
			return call("track.add", {{"type", type}}).at("channel").at("id").get<ObjectId>();
		}

		Json find(const char* list, ObjectId id)
		{
			const Json project = call("project.get");
			for (const Json& item : project.at(list))
				if (item.at("id") == id)
					return item;
			FAIL("no " << list << " entry " << id);
		}

		std::vector<std::string> plugins(ObjectId id)
		{
			std::vector<std::string> result;
			const Json list = call("plugin.list", {{"channel", id}});
			for (const Json& slot : list.at("slots"))
				result.push_back(slot.at("plugin").get<std::string>());
			return result;
		}

		engine::Engine engine;
		engine::Client client{engine};
	};
}

TEST_CASE("mixer.resetChannels resets the given channels and busses in one undo step", "[unit]")
{
	Fixture f;
	const ObjectId audio = f.channel("audio");
	const ObjectId midi = f.channel("midi");
	const ObjectId vca = f.channel("vca");
	const ObjectId output = f.call("project.get").at("busses").at(1).at("id").get<ObjectId>();
	const ObjectId effect = f.channel("effect");
	f.call("channel.set",
		{{"channel", audio}, {"volume", -6.0}, {"pan", -0.5}, {"surround", {{"front", -1.0}, {"lfe", 50.0}}},
			{"speakerStates", {{"C", {{"solo", true}}}, {"L", {{"disabled", true}}}}}, {"mute", true}, {"solo", true},
			{"pre", {{"gain", 3.0}}}, {"eq", {{"bands", {{{"band", 1}, {"on", true}, {"gain", 4.0}}}}}},
			{"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -10.0}}}}});
	f.call("plugin.insert", {{"channel", audio}, {"plugin", "builtin:eq"}});
	f.call("channel.set", {{"channel", midi}, {"mute", true}, {"solo", true}});
	f.call("channel.set", {{"channel", vca}, {"volume", -3.0}, {"mute", true}});
	f.call("bus.set",
		{{"bus", output}, {"volume", -2.0}, {"eq", {{"bands", {{{"band", 1}, {"on", true}, {"gain", 5.0}}}}}}});

	const Json reset = f.call("mixer.resetChannels", {{"channels", {audio, midi, vca, output}}});
	CHECK(reset.at("channels") == Json::array({audio, midi, vca, output}));
	const Json channel = f.find("channels", audio);
	CHECK(channel.at("volume") == 0.0);
	CHECK(channel.at("pan") == 0.0);
	CHECK(channel.at("surround") == f.find("channels", effect).at("surround")); // the defaults
	CHECK(channel.at("surround").at("front") == 1.0);
	CHECK(channel.at("speakerStates") == Json::object());
	CHECK(channel.at("mute") == false);
	CHECK(channel.at("solo") == false);
	CHECK(channel.at("pre").at("gain") == 3.0); // the pre section stays
	CHECK(channel.at("eq").at("bands").at(0).at("gain") == 0.0);
	CHECK(channel.at("eq").at("bands").at(0).at("on") == false);
	CHECK(channel.at("eq").at("bypass") == false);
	CHECK(channel.at("sends").at(0).at("destination") == 0);
	CHECK(channel.at("sends").at(0).at("on") == false);
	CHECK(f.plugins(audio).empty());
	CHECK(f.find("channels", midi).at("mute") == false);
	CHECK(f.find("channels", midi).at("solo") == false);
	const Json vcaChannel = f.find("channels", vca);
	CHECK(vcaChannel.at("volume") == 0.0);
	CHECK(vcaChannel.at("mute") == false);
	const Json bus = f.find("busses", output);
	CHECK(bus.at("volume") == 0.0);
	CHECK(bus.at("eq").at("bands").at(0).at("gain") == 0.0);
	// The effect channel wasn't given: it keeps its insert's settings.
	CHECK(f.find("channels", effect).at("volume") == 0.0);

	// One undo step takes the reset back.
	f.call("history.undo");
	const Json back = f.find("channels", audio);
	CHECK(back.at("volume") == -6.0);
	CHECK(back.at("pan") == -0.5);
	CHECK(back.at("surround").at("front") == -1.0);
	CHECK(back.at("speakerStates").at("C").at("solo") == true);
	CHECK(back.at("speakerStates").at("L").at("disabled") == true);
	CHECK(back.at("mute") == true);
	CHECK(back.at("eq").at("bands").at(0).at("gain") == 4.0);
	CHECK(back.at("sends").at(0).at("destination") == effect);
	CHECK(f.plugins(audio) == std::vector<std::string>{"builtin:eq"});
	CHECK(f.find("busses", output).at("volume") == -2.0);

	CHECK_THAT(f.fails("mixer.resetChannels", {{"channels", {12345}}}), ContainsSubstring("no channel or bus 12345"));
}

TEST_CASE("mixer.resetChannels without channels resets every channel and bus", "[unit]")
{
	Fixture f;
	const ObjectId first = f.channel("audio");
	const ObjectId second = f.channel("audio");
	const ObjectId output = f.call("project.get").at("busses").at(1).at("id").get<ObjectId>();
	for (const ObjectId id : {first, second})
	{
		f.call("channel.set", {{"channel", id}, {"volume", -6.0}, {"pan", 0.5}, {"mute", true}});
		f.call("plugin.insert", {{"channel", id}, {"plugin", "builtin:limiter"}});
	}
	f.call("bus.set", {{"bus", output}, {"volume", -4.0}});

	CHECK(f.call("mixer.resetChannels").at("channels").size() >= 3);
	for (const ObjectId id : {first, second})
	{
		const Json channel = f.find("channels", id);
		CHECK(channel.at("volume") == 0.0);
		CHECK(channel.at("pan") == 0.0);
		CHECK(channel.at("mute") == false);
		CHECK(f.plugins(id).empty());
	}
	CHECK(f.find("busses", output).at("volume") == 0.0);
}

TEST_CASE("mixer.saveChannels and mixer.loadChannels keep the channels' settings in a file, in order", "[unit]")
{
	Fixture f;
	const ObjectId first = f.channel("audio");
	const ObjectId second = f.channel("audio");
	const ObjectId third = f.channel("audio");
	const ObjectId effect = f.channel("effect");
	f.call("channel.set",
		{{"channel", first}, {"volume", -6.0}, {"pan", -0.5}, {"preFaderSlots", 1}, {"pre", {{"gain", 3.0}}},
			{"eq", {{"bands", {{{"band", 1}, {"on", true}, {"gain", 4.0}}}}}},
			{"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -10.0}}}}});
	f.call("plugin.insert", {{"channel", first}, {"plugin", "builtin:eq"}});
	f.call("channel.set", {{"channel", second}, {"volume", -3.0}, {"pan", 0.25}});

	const test::TempDir dir;
	const std::string file = (dir.path() / "channels.mcs").u8string();
	CHECK(f.call("mixer.saveChannels", {{"channels", {first, second}}, {"path", file}}) ==
		Json{{"path", file}, {"channels", Json::array({first, second})}});

	// The file is JSON of its own format, with the channels in the order given.
	std::ifstream in(dir.path() / "channels.mcs", std::ios::binary);
	const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	const Json saved = Json::parse(text);
	CHECK(saved.at("format") == "gnubase-mixer-channels");
	CHECK(saved.at("channels").size() == 2);
	CHECK(saved.at("channels").at(0).at("volume") == -6.0);
	CHECK(saved.at("channels").at(1).at("volume") == -3.0);
	CHECK(saved.at("channels").at(0).at("slots").size() == 1);

	// Everything changes, then the load gives it back, in one undo step.
	f.call("channel.set",
		{{"channel", first}, {"volume", 0.0}, {"pan", 0.0}, {"preFaderSlots", 0}, {"pre", {{"gain", 0.0}}},
			{"eq", {{"bands", {{{"band", 1}, {"gain", 0.0}}}}}},
			{"sends", {{{"send", 1}, {"destination", 0}, {"on", false}, {"level", 0.0}}}}});
	f.call("plugin.remove", {{"slot", f.call("plugin.list", {{"channel", first}}).at("slots").at(0).at("id")}});
	f.call("channel.set", {{"channel", second}, {"volume", 0.0}, {"pan", 0.0}});
	CHECK(f.call("mixer.loadChannels", {{"channels", {first, second}}, {"path", file}}).at("channels") ==
		Json::array({first, second}));
	const Json loaded = f.find("channels", first);
	CHECK(loaded.at("volume") == -6.0);
	CHECK(loaded.at("pan") == -0.5);
	CHECK(loaded.at("preFaderSlots") == 1);
	CHECK(loaded.at("pre").at("gain") == 3.0);
	CHECK(loaded.at("eq").at("bands").at(0).at("gain") == 4.0);
	CHECK(loaded.at("sends").at(0).at("destination") == effect);
	CHECK(loaded.at("sends").at(0).at("level") == -10.0);
	CHECK(f.plugins(first) == std::vector<std::string>{"builtin:eq"});
	CHECK(f.find("channels", second).at("volume") == -3.0);
	CHECK(f.find("channels", second).at("pan") == 0.25);
	// The routing stays as it is.
	CHECK(f.find("channels", third).at("volume") == 0.0);

	f.call("history.undo");
	CHECK(f.find("channels", first).at("volume") == 0.0);
	CHECK(f.plugins(first).empty());
	CHECK(f.find("channels", second).at("volume") == 0.0);

	// Loaded onto other channels, the settings apply in order: the first saved channel's to the first given one (p.
	// 463).
	f.call("mixer.loadChannels", {{"channels", {third, first}}, {"path", file}});
	CHECK(f.find("channels", third).at("volume") == -6.0);
	CHECK(f.find("channels", third).at("pan") == -0.5);
	CHECK(f.plugins(third) == std::vector<std::string>{"builtin:eq"});
	CHECK(f.find("channels", first).at("volume") == -3.0); // the second saved channel's settings

	// Fewer channels than saved: the rightmost saved settings are not applied (p. 463).
	f.call("channel.set", {{"channel", third}, {"volume", 0.0}});
	CHECK(f.call("mixer.loadChannels", {{"channels", {third}}, {"path", file}}).at("channels") == Json::array({third}));
	CHECK(f.find("channels", third).at("volume") == -6.0);

	// A send whose destination is gone can't take sends any more.
	f.call("track.remove", {{"track", f.find("channels", effect).at("track")}});
	f.call("channel.set", {{"channel", third}, {"volume", 0.0}, {"sends", {{{"send", 1}, {"destination", 0}}}}});
	f.call("mixer.loadChannels", {{"channels", {third}}, {"path", file}});
	CHECK(f.find("channels", third).at("sends").at(0).at("destination") == 0);
	CHECK(f.find("channels", third).at("sends").at(0).at("level") == -10.0);

	// Refused: no settings to save or load on MIDI and VCA channels and busses, and files that aren't one's.
	const ObjectId midi = f.channel("midi");
	const ObjectId vca = f.channel("vca");
	const ObjectId output = f.call("project.get").at("busses").at(1).at("id").get<ObjectId>();
	CHECK_THAT(f.fails("mixer.saveChannels", {{"channels", {midi}}, {"path", file}}),
		ContainsSubstring("MIDI and VCA channels have no channel settings"));
	CHECK_THAT(f.fails("mixer.saveChannels", {{"channels", {vca}}, {"path", file}}),
		ContainsSubstring("MIDI and VCA channels have no channel settings"));
	CHECK_THAT(f.fails("mixer.saveChannels", {{"channels", {output}}, {"path", file}}),
		ContainsSubstring("busses have no channel settings"));
	CHECK_THAT(f.fails("mixer.saveChannels", {{"channels", {first}}, {"path", dir.path().u8string()}}),
		ContainsSubstring("can't write"));
	CHECK_THAT(f.fails("mixer.loadChannels", {{"channels", {midi}}, {"path", file}}),
		ContainsSubstring("MIDI and VCA channels have no channel settings"));
	CHECK_THAT(f.fails("mixer.loadChannels", {{"channels", {first}}, {"path", (dir.path() / "none.mcs").u8string()}}),
		ContainsSubstring("can't open"));
	const std::string junk = (dir.path() / "junk.mcs").u8string();
	{
		std::ofstream out(dir.path() / "junk.mcs", std::ios::binary | std::ios::trunc);
		out << R"({"format": "something else"})";
	}
	CHECK_THAT(f.fails("mixer.loadChannels", {{"channels", {first}}, {"path", junk}}),
		ContainsSubstring("is not a mixer channel settings file"));
}

TEST_CASE("a loaded send's destination resolves by name, not by the saved id, in another project", "[unit]")
{
	Fixture f;
	const ObjectId guitar =
		f.call("track.add", {{"type", "audio"}, {"name", "Guitar"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId reverb =
		f.call("track.add", {{"type", "effect"}, {"name", "Reverb"}}).at("channel").at("id").get<ObjectId>();
	f.call("channel.set",
		{{"channel", guitar}, {"sends", {{{"send", 1}, {"destination", reverb}, {"on", true}, {"level", -10.0}}}}});
	const test::TempDir dir;
	const std::string file = (dir.path() / "channels.mcs").u8string();
	f.call("mixer.saveChannels", {{"channels", {guitar}}, {"path", file}});

	// The file keeps the destination's name with its id.
	std::ifstream in(dir.path() / "channels.mcs", std::ios::binary);
	const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	CHECK(Json::parse(text).at("channels").at(0).at("sends").at(0).at("destinationName") == "Reverb");

	// A new project reuses the ids: the saved destination's id belongs to another, sendable channel there.
	f.call("project.new");
	const ObjectId keys =
		f.call("track.add", {{"type", "audio"}, {"name", "Keys"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId drums =
		f.call("track.add", {{"type", "group"}, {"name", "Drums"}}).at("channel").at("id").get<ObjectId>();
	CHECK(drums == reverb); // the id the send saved is the group's now
	const ObjectId reverbAgain =
		f.call("track.add", {{"type", "effect"}, {"name", "Reverb"}}).at("channel").at("id").get<ObjectId>();
	CHECK(reverbAgain != reverb);
	f.call("mixer.loadChannels", {{"channels", {keys}}, {"path", file}});
	// The send goes to the channel of the saved name, not to the one that has the saved id.
	const Json loaded = f.find("channels", keys).at("sends").at(0);
	CHECK(loaded.at("destination") == reverbAgain);
	CHECK(loaded.at("on") == true);
	CHECK(loaded.at("level") == -10.0);

	// Without a channel of the saved name, the send has no destination.
	f.call("project.new");
	const ObjectId bass =
		f.call("track.add", {{"type", "audio"}, {"name", "Bass"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId group =
		f.call("track.add", {{"type", "group"}, {"name", "Drums"}}).at("channel").at("id").get<ObjectId>();
	CHECK(group == reverb); // the same id again, of a channel with another name
	f.call("mixer.loadChannels", {{"channels", {bass}}, {"path", file}});
	const Json noDestination = f.find("channels", bass).at("sends").at(0);
	CHECK(noDestination.at("destination") == 0);
	CHECK(noDestination.at("level") == -10.0);
}

TEST_CASE("a loaded send's destination by name skips channels of that name the send can't go to", "[unit]")
{
	Fixture f;
	const ObjectId guitar =
		f.call("track.add", {{"type", "audio"}, {"name", "Guitar"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId reverb =
		f.call("track.add", {{"type", "effect"}, {"name", "Reverb"}}).at("channel").at("id").get<ObjectId>();
	f.call("channel.set",
		{{"channel", guitar}, {"sends", {{{"send", 1}, {"destination", reverb}, {"on", true}, {"level", -10.0}}}}});
	const test::TempDir dir;
	const std::string file = (dir.path() / "channels.mcs").u8string();
	f.call("mixer.saveChannels", {{"channels", {guitar}}, {"path", file}});

	// The saved id is another channel's now, and an audio track named "Reverb" comes before the effect channel.
	f.call("project.new");
	const ObjectId keys =
		f.call("track.add", {{"type", "audio"}, {"name", "Keys"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId drums =
		f.call("track.add", {{"type", "group"}, {"name", "Drums"}}).at("channel").at("id").get<ObjectId>();
	CHECK(drums == reverb);
	f.call("track.add", {{"type", "audio"}, {"name", "Reverb"}});
	const ObjectId reverbAgain =
		f.call("track.add", {{"type", "effect"}, {"name", "Reverb"}}).at("channel").at("id").get<ObjectId>();
	f.call("mixer.loadChannels", {{"channels", {keys}}, {"path", file}});
	CHECK(f.find("channels", keys).at("sends").at(0).at("destination") == reverbAgain);
}

TEST_CASE("Save and Load Selected Channels carry the channel panner's choice, as the pan does", "[unit]")
{
	// The Channel Panner submenu's choice is part of the pan (reference manual pp. 831-833, 835): a stereo channel on
	// a 5.1 group has the panner and the format converter as its alternatives.
	Fixture f;
	const ObjectId room = f.call("track.add", {{"type", "group"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("channel")
							  .at("id")
							  .get<ObjectId>();
	const ObjectId guitar =
		f.call("track.add", {{"type", "audio"}, {"name", "Guitar"}}).at("channel").at("id").get<ObjectId>();
	f.call("channel.set", {{"channel", guitar}, {"output", room}, {"channelPanner", "converter"}});
	CHECK(f.find("channels", guitar).at("channelPanner") == "converter");

	const test::TempDir dir;
	const std::string file = (dir.path() / "channels.mcs").u8string();
	f.call("mixer.saveChannels", {{"channels", {guitar}}, {"path", file}});
	{
		std::ifstream in(dir.path() / "channels.mcs", std::ios::binary);
		const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
		CHECK(Json::parse(text).at("channels").at(0).at("channelPanner") == "converter");
	}

	// The load gives the choice back with the pan, on the channel and on another one it loads onto.
	f.call("channel.set", {{"channel", guitar}, {"channelPanner", "panner"}});
	f.call("mixer.loadChannels", {{"channels", {guitar}}, {"path", file}});
	CHECK(f.find("channels", guitar).at("channelPanner") == "converter");
	const ObjectId keys =
		f.call("track.add", {{"type", "audio"}, {"name", "Keys"}}).at("channel").at("id").get<ObjectId>();
	f.call("channel.set", {{"channel", keys}, {"output", room}});
	f.call("mixer.loadChannels", {{"channels", {keys}}, {"path", file}});
	CHECK(f.find("channels", keys).at("channelPanner") == "converter");

	// A file with another name for the panner is refused, as its other values out of range are.
	{
		std::ofstream out(dir.path() / "unknown.mcs", std::ios::binary | std::ios::trunc);
		out << R"({"format": "gnubase-mixer-channels", "version": 1, "channels": [{"name": "Guitar",
			"channelPanner": "surround"}]})";
	}
	CHECK_THAT(
		f.fails("mixer.loadChannels", {{"channels", {guitar}}, {"path", (dir.path() / "unknown.mcs").u8string()}}),
		ContainsSubstring("channelPanner must be \"panner\" or \"converter\""));
}
