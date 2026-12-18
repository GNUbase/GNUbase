// SPDX-License-Identifier: GPL-3.0-or-later
// Plugin slots in the document (#282): plugin.insert, plugin.remove, plugin.move, plugin.set, plugin.list and
// plugin.get, the parameters of the plugins in them, and how they are saved.
#include "engine/audiofile/audiofile.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/processors/gainpan.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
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

	struct TestTrack
	{
		ObjectId track = 0;
		ObjectId channel = 0;
	};

	TestTrack addTrack(Client& client, const char* type)
	{
		const Json added = run(client, "track.add", {{"type", type}});
		return {added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
	}

	ObjectId insert(Client& client, ObjectId channel, const char* plugin, Json index = nullptr)
	{
		Json parameters = {{"channel", channel}, {"plugin", plugin}};
		if (!index.is_null())
			parameters["index"] = std::move(index);
		return run(client, "plugin.insert", parameters).at("slot").at("id").get<ObjectId>();
	}

	// The ids of a channel's slots, from top to bottom.
	std::vector<ObjectId> slotIds(Client& client, ObjectId channel)
	{
		std::vector<ObjectId> result;
		const Json slots = run(client, "plugin.list", {{"channel", channel}}).at("slots");
		for (const Json& slot : slots)
			result.push_back(slot.at("id").get<ObjectId>());
		return result;
	}

	Json pluginTarget(ObjectId slot, uint32_t parameter)
	{
		return {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}};
	}

	// The data of the events since the last call, by name.
	std::map<std::string, std::vector<Json>> events(Client& client)
	{
		std::map<std::string, std::vector<Json>> found;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				found[event->name].push_back(event->data);
		return found;
	}

	std::vector<std::string> keys(const Json& object)
	{
		std::vector<std::string> result;
		for (const auto& item : object.items())
			result.push_back(item.key());
		return result;
	}

	// The index of the first graph.get node of a kind with an object, or nodes.size() if there is none.
	size_t nodeOf(const Json& nodes, const char* kind, ObjectId object)
	{
		for (size_t i = 0; i < nodes.size(); ++i)
			if (nodes[i].at("kind") == kind && nodes[i].at("object") == object)
				return i;
		return nodes.size();
	}
}

TEST_CASE("plugin.insert puts a plugin into a channel's slot and moves the slots below down", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");

	const Json first = run(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "builtin:eq"}}).at("slot");
	CHECK(first.at("channel") == audio.channel);
	CHECK(first.at("index") == 0);
	CHECK(first.at("plugin") == "builtin:eq");
	CHECK(first.at("name") == "Parametric EQ");
	CHECK(first.at("bypass") == false);
	CHECK(first.at("active") == true);
	const ObjectId eq = first.at("id").get<ObjectId>();
	const ObjectId gate = insert(client, audio.channel, "builtin:gate");
	const ObjectId limiter = insert(client, audio.channel, "builtin:limiter", 1);
	CHECK(slotIds(client, audio.channel) == std::vector<ObjectId>{eq, limiter, gate});
	CHECK(run(client, "plugin.get", {{"slot", gate}}).at("slot").at("index") == 2);
	CHECK(run(client, "project.get").at("channels").at(0).at("slots") == Json::array({eq, limiter, gate}));
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Insert plugin");

	// Undo takes the plugin out again, redo puts it back with the same id.
	run(client, "history.undo");
	CHECK(slotIds(client, audio.channel) == std::vector<ObjectId>{eq, gate});
	run(client, "history.redo");
	CHECK(slotIds(client, audio.channel) == std::vector<ObjectId>{eq, limiter, gate});

	// Group, effect and instrument channels have slots too; MIDI channels have none.
	for (const char* type : {"group", "effect", "instrument"})
		insert(client, addTrack(client, type).channel, "builtin:eq");
	const TestTrack midi = addTrack(client, "midi");

	// Wrong arguments change nothing.
	const Json before = run(client, "project.get");
	const auto refused = [&](const Json& arguments, const std::string& expected)
	{ CHECK_THAT(reject(client, "plugin.insert", arguments), ContainsSubstring(expected)); };
	refused({{"channel", midi.channel}, {"plugin", "builtin:eq"}}, "MIDI");
	refused({{"channel", 9999}, {"plugin", "builtin:eq"}}, "9999");
	refused({{"channel", audio.channel}, {"plugin", "builtin:nothing"}}, "builtin:nothing");
	refused({{"channel", audio.channel}, {"plugin", "eq"}}, "eq");
	refused({{"channel", audio.channel}, {"plugin", "builtin:testSynth"}}, "instrument");
	refused({{"channel", audio.channel}, {"plugin", "builtin:eq"}, {"index", 4}}, "index");
	refused({{"channel", audio.channel}, {"plugin", "builtin:eq"}, {"index", -1}}, "index");
	// Other formats come with the plugin scan; until then, no plugin of theirs is known.
	refused({{"channel", audio.channel}, {"plugin", "vst3:0123456789ABCDEF0123456789ABCDEF"}}, "vst3:");
	CHECK(run(client, "project.get") == before);

	// A channel has at most 16 slots.
	for (int i = 3; i < 16; ++i)
		insert(client, audio.channel, "builtin:gainPan");
	CHECK_THAT(reject(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "builtin:eq"}}),
		ContainsSubstring("16"));
}

TEST_CASE("plugin.move and plugin.remove rearrange slots within and between channels", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const TestTrack group = addTrack(client, "group");
	const ObjectId a = insert(client, audio.channel, "builtin:eq");
	const ObjectId b = insert(client, audio.channel, "builtin:gate");
	const ObjectId c = insert(client, audio.channel, "builtin:limiter");

	// The index counts the slots without the moved one, as track.move's does.
	run(client, "plugin.move", {{"slot", a}, {"index", 2}});
	CHECK(slotIds(client, audio.channel) == std::vector<ObjectId>{b, c, a});
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Move plugin");
	run(client, "plugin.move", {{"slot", c}, {"channel", group.channel}, {"index", 0}});
	CHECK(slotIds(client, audio.channel) == std::vector<ObjectId>{b, a});
	CHECK(slotIds(client, group.channel) == std::vector<ObjectId>{c});
	CHECK(run(client, "plugin.get", {{"slot", c}}).at("slot").at("channel") == group.channel);
	run(client, "history.undo");
	CHECK(slotIds(client, audio.channel) == std::vector<ObjectId>{b, c, a});
	CHECK(slotIds(client, group.channel).empty());

	run(client, "plugin.remove", {{"slot", b}});
	CHECK(slotIds(client, audio.channel) == std::vector<ObjectId>{c, a});
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Remove plugin");
	CHECK_THAT(reject(client, "plugin.get", {{"slot", b}}), ContainsSubstring("no slot"));
	run(client, "history.undo");
	CHECK(slotIds(client, audio.channel) == std::vector<ObjectId>{b, c, a});

	const Json before = run(client, "project.get");
	CHECK_THAT(reject(client, "plugin.move", {{"slot", a}, {"index", 3}}), ContainsSubstring("index"));
	CHECK_THAT(reject(client, "plugin.move", {{"slot", a}, {"channel", group.channel}, {"index", 1}}),
		ContainsSubstring("index"));
	const TestTrack midi = addTrack(client, "midi");
	const Json withMidi = run(client, "project.get");
	CHECK_THAT(reject(client, "plugin.move", {{"slot", a}, {"channel", midi.channel}, {"index", 0}}),
		ContainsSubstring("MIDI"));
	CHECK_THAT(reject(client, "plugin.remove", {{"slot", 9999}}), ContainsSubstring("9999"));
	CHECK(run(client, "project.get") == withMidi);
	run(client, "track.remove", {{"track", midi.track}});
	CHECK(run(client, "project.get").at("slots") == before.at("slots"));
}

TEST_CASE("plugin.set bypasses or deactivates a slot's plugin as one undo step", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const ObjectId eq = insert(client, audio.channel, "builtin:eq");

	Json slot = run(client, "plugin.set", {{"slot", eq}, {"bypass", true}}).at("slot");
	CHECK(slot.at("bypass") == true);
	CHECK(slot.at("active") == true);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Change plugin");
	slot = run(client, "plugin.set", {{"slot", eq}, {"active", false}}).at("slot");
	CHECK(slot.at("active") == false);
	while (client.poll())
	{
	}
	run(client, "history.undo");
	CHECK(run(client, "plugin.get", {{"slot", eq}}).at("slot").at("active") == true);
	// Undo announces the slot as plugin.set does.
	std::optional<Json> announced;
	while (const auto message = client.poll())
		if (const auto* event = std::get_if<Event>(&*message); event != nullptr && event->name == "plugin.changed")
			announced = event->data.at("slot");
	REQUIRE(announced.has_value());
	const Json changed = announced.value_or(Json());
	CHECK(changed.at("id") == eq);
	CHECK(changed.at("active") == true);
	CHECK(changed.at("index") == 0);
	CHECK_THAT(reject(client, "plugin.set", {{"slot", 9999}, {"bypass", true}}), ContainsSubstring("9999"));
}

TEST_CASE("the parameters of a slot's plugin are a channel's parameters", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const ObjectId gain = insert(client, audio.channel, "builtin:gainPan");
	const Json target = pluginTarget(gain, processors::GainPan::Gain);

	bool listed = false;
	const Json parameters = run(client, "parameter.list", {{"channel", audio.channel}}).at("parameters");
	for (const Json& parameter : parameters)
		if (parameter.at("target") == target)
		{
			listed = true;
			CHECK(parameter.at("name") == "Gain");
			CHECK(parameter.at("value") == 0.0);
		}
	CHECK(listed);

	const Json changed =
		run(client, "parameter.set", {{"channel", audio.channel}, {"target", target}, {"text", "-6 dB"}});
	CHECK(changed.at("parameter").at("value") == -6.0);
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("parameters") ==
		Json::array({{{"parameter", processors::GainPan::Gain}, {"value", -6.0}}}));
	run(client, "history.undo");
	CHECK(run(client, "parameter.get", {{"channel", audio.channel}, {"target", target}}).at("parameter").at("value") ==
		0.0);

	// A slot of another channel and an unknown parameter; the target automates (automation_tests.cpp).
	const TestTrack other = addTrack(client, "audio");
	CHECK_THAT(
		reject(client, "parameter.get", {{"channel", other.channel}, {"target", target}}), ContainsSubstring("slot"));
	CHECK_THAT(reject(client, "parameter.get", {{"channel", audio.channel}, {"target", pluginTarget(gain, 77)}}),
		ContainsSubstring("77"));
	CHECK(client.call("automationLane.add", {{"track", audio.track}, {"target", target}}).ok());
}

TEST_CASE("removing or duplicating a track removes or copies its slots", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const ObjectId gain = insert(client, audio.channel, "builtin:gainPan");
	run(client, "parameter.set",
		{{"channel", audio.channel}, {"target", pluginTarget(gain, processors::GainPan::Gain)}, {"value", -3.0}});
	run(client, "plugin.set", {{"slot", gain}, {"bypass", true}});

	const Json copy = run(client, "track.duplicate", {{"track", audio.track}}).at("track");
	const ObjectId copyChannel = copy.at("channel").get<ObjectId>();
	const Json copied = run(client, "plugin.list", {{"channel", copyChannel}}).at("slots");
	REQUIRE(copied.size() == 1);
	CHECK(copied[0].at("id") != gain);
	CHECK(copied[0].at("channel") == copyChannel);
	CHECK(copied[0].at("bypass") == true);
	CHECK(copied[0].at("parameters") == run(client, "plugin.get", {{"slot", gain}}).at("slot").at("parameters"));

	run(client, "track.remove", {{"track", audio.track}});
	CHECK_THAT(reject(client, "plugin.get", {{"slot", gain}}), ContainsSubstring("no slot"));
	CHECK(run(client, "project.get").at("slots").size() == 1);
	run(client, "history.undo");
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("bypass") == true);
}

TEST_CASE("slots are saved with their plugin's state, and files from before them or newer builds load", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const ObjectId gain = insert(client, audio.channel, "builtin:gainPan");
	run(client, "parameter.set",
		{{"channel", audio.channel}, {"target", pluginTarget(gain, processors::GainPan::Gain)}, {"value", -3.0}});
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "slots.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("slots") == saved.at("slots"));

	// A state from a file (here one of another application's plugin) is kept as it is, base64 in the project.
	Json withState = saved;
	withState["slots"][0]["plugin"] = "vst3:0123456789ABCDEF0123456789ABCDEF";
	withState["slots"][0]["state"] = "AAEC/w==";
	const Project loaded = projectFromJson(withState);
	const Slot& slot = loaded.slots.at(gain);
	REQUIRE(slot.state != nullptr);
	CHECK(*slot.state == std::vector<uint8_t>{0, 1, 2, 255});
	CHECK(toJson(loaded) == withState);

	// A file from before slots, and a plugin this build doesn't know, which stays in its slot.
	Json old = saved;
	old.erase("slots");
	old["channels"][0].erase("slots");
	CHECK(projectFromJson(old).slots.empty());
	Json unknown = saved;
	unknown["slots"][0]["plugin"] = "future:plugin";
	CHECK(projectFromJson(unknown).slots.at(gain).plugin == "future:plugin");
	unknown["slots"][0]["plugin"] = "builtin:future";
	CHECK(toJson(projectFromJson(unknown)) == unknown); // with its parameter values

	const auto refused = [&saved](const std::function<void(Json&)>& change)
	{
		Json bad = saved;
		change(bad);
		CHECK_THROWS_AS(projectFromJson(bad), std::invalid_argument);
	};
	refused([](Json& p) { p["slots"][0]["channel"] = 9999; });
	refused([](Json& p) { p["channels"][0]["slots"] = Json::array({9999}); });
	refused([](Json& p) { p["channels"][0]["slots"].push_back(p["channels"][0]["slots"][0]); });
	refused([](Json& p) { p["slots"][0]["plugin"] = "noFormat"; });
	refused([](Json& p) { p["slots"][0]["state"] = "not base64!"; });
	refused([](Json& p) { p["slots"][0]["parameters"][0]["value"] = std::numeric_limits<double>::infinity(); });
	refused([](Json& p) { p["slots"][0]["plugin"] = "builtin:testSynth"; }); // an instrument
	refused([](Json& p) { p["slots"].push_back(p["slots"][0]); });           // the same slot twice
	refused(
		[](Json& p)
		{
			Json extra = p["slots"][0];
			extra["id"] = 9000;
			p["slots"].push_back(extra); // a slot no channel lists
		});
	refused(
		[](Json& p)
		{
			// 17 slots
			for (int i = 0; i < 16; ++i)
			{
				Json extra = p["slots"][0];
				extra["id"] = 9000 + i;
				p["slots"].push_back(extra);
				p["channels"][0]["slots"].push_back(9000 + i);
			}
		});
	Json sixteen = saved; // the most a channel has
	for (int i = 0; i < 15; ++i)
	{
		Json extra = sixteen["slots"][0];
		extra["id"] = 9000 + i;
		sixteen["slots"].push_back(extra);
		sixteen["channels"][0]["slots"].push_back(9000 + i);
	}
	CHECK(projectFromJson(sixteen).channels.at(audio.channel).slots.size() == 16);
}

TEST_CASE("plugin states of any length are saved as base64, and texts that aren't base64 are refused", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	insert(client, audio.channel, "builtin:gainPan");
	const Json saved = run(client, "project.get");

	const std::vector<std::string> texts{"", "AA==", "AAE=", "AAEC", "AAECAw==", "AAECAwQ="};
	for (size_t length = 0; length < texts.size(); ++length)
	{
		Json withState = saved;
		withState["slots"][0]["state"] = texts[length];
		const Project loaded = projectFromJson(withState);
		const Slot& slot = loaded.slots.begin()->second;
		REQUIRE(slot.state != nullptr);
		std::vector<uint8_t> expected(length);
		for (size_t i = 0; i < length; ++i)
			expected[i] = static_cast<uint8_t>(i);
		CHECK(*slot.state == expected);
		CHECK(toJson(loaded) == withState);
	}
	for (const char* text :
		{"A", "AA", "AAA", "AA=", "A===", "=AAA", "AA=A", "AA==AA==", "Zg==Zg==", "AB==", "AAF=", "AA\nA"})
	{
		INFO(text);
		Json bad = saved;
		bad["slots"][0]["state"] = text;
		CHECK_THROWS_AS(projectFromJson(bad), std::invalid_argument);
	}
}

TEST_CASE("the plugin.* commands, parameter.set, undo and redo announce slots alike", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	events(client);

	const ObjectId gain = insert(client, audio.channel, "builtin:gainPan");
	std::map<std::string, std::vector<Json>> announced = events(client);
	REQUIRE(announced["plugin.added"].size() == 1);
	CHECK(announced["plugin.added"][0].at("slot") == run(client, "plugin.get", {{"slot", gain}}).at("slot"));
	CHECK(announced["channel.changed"].size() == 1);

	// plugin.changed has the slot as plugin.get describes it, whatever changed it.
	run(client, "plugin.set", {{"slot", gain}, {"bypass", true}});
	const Json set = events(client)["plugin.changed"].at(0).at("slot");
	CHECK(set == run(client, "plugin.get", {{"slot", gain}}).at("slot"));
	run(client, "parameter.set",
		{{"channel", audio.channel}, {"target", pluginTarget(gain, processors::GainPan::Gain)}, {"value", -6.0}});
	const Json parameter = events(client)["plugin.changed"].at(0).at("slot");
	CHECK(keys(parameter) == keys(set));
	CHECK(parameter == run(client, "plugin.get", {{"slot", gain}}).at("slot"));
	for (const char* command : {"history.undo", "history.undo", "history.redo", "history.redo"})
	{
		INFO(command);
		run(client, command);
		const std::vector<Json> changed = events(client)["plugin.changed"];
		REQUIRE(changed.size() == 1);
		CHECK(keys(changed[0].at("slot")) == keys(set));
		CHECK(changed[0].at("slot") == run(client, "plugin.get", {{"slot", gain}}).at("slot"));
	}

	// Removing it, and undo and redo of that.
	run(client, "plugin.remove", {{"slot", gain}});
	announced = events(client);
	REQUIRE(announced["plugin.removed"].size() == 1);
	CHECK(announced["plugin.removed"][0].at("slot") == gain);
	CHECK(announced["channel.changed"].size() == 1);
	run(client, "history.undo");
	announced = events(client);
	REQUIRE(announced["plugin.added"].size() == 1);
	CHECK(announced["plugin.added"][0].at("slot") == run(client, "plugin.get", {{"slot", gain}}).at("slot"));
	run(client, "history.redo");
	CHECK(events(client)["plugin.removed"].size() == 1);

	// The slots of a track that goes or comes back are in its channel's events.
	run(client, "history.undo");
	run(client, "track.remove", {{"track", audio.track}});
	announced = events(client);
	CHECK(announced["plugin.removed"].empty());
	run(client, "history.undo");
	announced = events(client);
	CHECK(announced["plugin.added"].empty());
	CHECK(!announced["channel.added"].empty());
}

namespace
{
	// The events since the last call, in order, each as [name, data], without those of the undo history.
	std::vector<Json> eventSequence(Client& client)
	{
		std::vector<Json> found;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message); event != nullptr && event->name != "history.changed")
				found.push_back({event->name, event->data});
		return found;
	}

	// A channel as project.get has it.
	Json channelJson(Client& client, ObjectId channel)
	{
		const Json channels = run(client, "project.get").at("channels");
		for (const Json& found : channels)
			if (found.at("id") == channel)
				return found;
		return nullptr;
	}
}

TEST_CASE("plugin.move announces a move as its undo and redo do", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack first = addTrack(client, "audio");
	const TestTrack second = addTrack(client, "group");
	const ObjectId eq = insert(client, first.channel, "builtin:eq");
	const ObjectId gain = insert(client, first.channel, "builtin:gainPan");
	const ObjectId limiter = insert(client, second.channel, "builtin:limiter");
	for (const uint32_t parameter : {0U, 1U})
		run(client, "automationLane.add", {{"track", first.track}, {"target", pluginTarget(gain, parameter)}});
	eventSequence(client);

	// To another channel: both channels, by id, the slot with its new channel and index, then the automation
	// lanes that stay behind, whichever way it moves.
	struct Move
	{
		ObjectId slot;
		TestTrack from;
		TestTrack to;
		int64_t index;
		size_t lanes;
	};
	for (const Move& move : {Move{gain, first, second, 0, 2}, Move{limiter, second, first, 2, 0}})
	{
		INFO("slot " << move.slot);
		run(client, "plugin.move", {{"slot", move.slot}, {"channel", move.to.channel}, {"index", move.index}});
		const std::vector<Json> moved = eventSequence(client);
		REQUIRE(moved.size() == 3 + move.lanes);
		CHECK(moved[0] == Json{"channel.changed", {{"channel", channelJson(client, first.channel)}}});
		CHECK(moved[1] == Json{"channel.changed", {{"channel", channelJson(client, second.channel)}}});
		CHECK(moved[2] == Json{"plugin.changed", run(client, "plugin.get", {{"slot", move.slot}})});
		CHECK(moved[2].at(1).at("slot").at("channel") == move.to.channel);
		CHECK(moved[2].at(1).at("slot").at("index") == move.index);
		for (size_t lane = 3; lane < moved.size(); ++lane)
			CHECK(moved[lane].at(0) == "automationLane.removed");

		run(client, "history.undo");
		const std::vector<Json> undone = eventSequence(client);
		REQUIRE(undone.size() == moved.size());
		CHECK(undone[0] == Json{"channel.changed", {{"channel", channelJson(client, first.channel)}}});
		CHECK(undone[1] == Json{"channel.changed", {{"channel", channelJson(client, second.channel)}}});
		CHECK(undone[2] == Json{"plugin.changed", run(client, "plugin.get", {{"slot", move.slot}})});
		CHECK(undone[2].at(1).at("slot").at("channel") == move.from.channel);
		for (size_t lane = 3; lane < undone.size(); ++lane)
			CHECK(undone[lane].at(0) == "automationLane.added");

		run(client, "history.redo");
		CHECK(eventSequence(client) == moved);
		run(client, "history.undo");
		eventSequence(client);
	}

	// Within its channel the slot stays the same: the channel has the new order, for this slot and those it passed.
	run(client, "plugin.move", {{"slot", gain}, {"index", 0}});
	const std::vector<Json> moved = eventSequence(client);
	CHECK(moved == std::vector<Json>{Json{"channel.changed", {{"channel", channelJson(client, first.channel)}}}});
	CHECK(run(client, "plugin.get", {{"slot", eq}}).at("slot").at("index") == 1);
	run(client, "history.undo");
	CHECK(eventSequence(client) ==
		std::vector<Json>{Json{"channel.changed", {{"channel", channelJson(client, first.channel)}}}});
	run(client, "history.redo");
	CHECK(eventSequence(client) == moved);
}

namespace
{
	// A mono track of the given type, as an audio track with format mono.
	TestTrack monoTrack(Client& client, const char* type = "audio")
	{
		const Json added = run(client, "track.add", {{"type", type}, {"format", "mono"}});
		return {added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
	}
}

TEST_CASE("plugin.set split routes a slot's stereo output to two mono channels", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const TestTrack stereo = addTrack(client, "audio");
	const TestTrack midi = addTrack(client, "midi");
	const ObjectId gain = insert(client, audio.channel, "builtin:gainPan");
	const TestTrack left = monoTrack(client);
	const TestTrack right = monoTrack(client);
	events(client);

	// Off by default.
	CHECK(!run(client, "plugin.get", {{"slot", gain}}).at("slot").contains("split"));

	// The destinations must be mono channels with audio: not unknown, a stereo or a MIDI one, the slot's own channel,
	// and both of them.
	CHECK_THAT(reject(client, "plugin.set", {{"slot", gain}, {"split", {{"left", 9999}, {"right", right.channel}}}}),
		ContainsSubstring("no channel 9999"));
	CHECK_THAT(
		reject(client, "plugin.set", {{"slot", gain}, {"split", {{"left", stereo.channel}, {"right", right.channel}}}}),
		ContainsSubstring("mono"));
	CHECK_THAT(
		reject(client, "plugin.set", {{"slot", gain}, {"split", {{"left", midi.channel}, {"right", right.channel}}}}),
		ContainsSubstring("mono"));
	CHECK_THAT(
		reject(client, "plugin.set", {{"slot", gain}, {"split", {{"left", audio.channel}, {"right", right.channel}}}}),
		ContainsSubstring("loop"));
	CHECK_THAT(reject(client, "plugin.set", {{"slot", gain}, {"split", {{"left", left.channel}}}}),
		ContainsSubstring("right"));

	// A destination whose audio would come back to the slot's channel is refused: the source records a mono group
	// the destination is.
	const TestTrack group = monoTrack(client, "group");
	run(client, "channel.set", {{"channel", audio.channel}, {"input", group.channel}});
	CHECK_THAT(
		reject(client, "plugin.set", {{"slot", gain}, {"split", {{"left", group.channel}, {"right", right.channel}}}}),
		ContainsSubstring("loop"));
	run(client, "channel.set", {{"channel", audio.channel}, {"input", 0}});

	// Set: announced as plugin.get describes the slot, and in the project.
	run(client, "plugin.set", {{"slot", gain}, {"split", {{"left", left.channel}, {"right", right.channel}}}});
	const Json split = Json{{"left", left.channel}, {"right", right.channel}};
	const Json described = run(client, "plugin.get", {{"slot", gain}}).at("slot");
	CHECK(described.at("split") == split);
	CHECK(events(client)["plugin.changed"] == std::vector<Json>{Json{{"slot", described}}});
	CHECK(run(client, "project.get").at("slots").at(0).at("split") == split);

	// Undo and redo.
	run(client, "history.undo");
	CHECK(!run(client, "plugin.get", {{"slot", gain}}).at("slot").contains("split"));
	run(client, "history.redo");
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("split") == split);

	// Both sides may go to the same channel, which then carries their sum.
	run(client, "plugin.set", {{"slot", gain}, {"split", {{"left", left.channel}, {"right", left.channel}}}});
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("split") ==
		Json{{"left", left.channel}, {"right", left.channel}});

	// Off again with null.
	run(client, "plugin.set", {{"slot", gain}, {"split", nullptr}});
	CHECK(!run(client, "plugin.get", {{"slot", gain}}).at("slot").contains("split"));

	// A loop through another slot's split is refused, whichever end is set last: a mono source whose slot splits to a
	// mono group that plays into an effect channel whose own slot splits back to the source.
	const TestTrack source = monoTrack(client);
	const ObjectId sourceSlot = insert(client, source.channel, "builtin:gainPan");
	const TestTrack into = monoTrack(client, "group");
	const TestTrack effect = monoTrack(client, "effect");
	const ObjectId effectSlot = insert(client, effect.channel, "builtin:gainPan");
	run(client, "plugin.set", {{"slot", effectSlot}, {"split", {{"left", source.channel}, {"right", source.channel}}}});
	run(client, "channel.set", {{"channel", into.channel}, {"output", effect.channel}});
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", sourceSlot}, {"split", {{"left", into.channel}, {"right", into.channel}}}}),
		ContainsSubstring("loop"));
	// The other end, whichever is set last: the source's output into the group, whose audio the effect channel's slot
	// splits back to it.
	CHECK_THAT(reject(client, "channel.set", {{"channel", source.channel}, {"output", into.channel}}),
		ContainsSubstring("loop"));

	// A destination that goes clears the split; a format change away from mono on a destination is refused.
	run(client, "plugin.set", {{"slot", gain}, {"split", {{"left", left.channel}, {"right", right.channel}}}});
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", left.channel}, {"format", "stereo"}}), ContainsSubstring("split"));
	events(client);
	run(client, "track.remove", {{"track", right.track}});
	const Json cleared = run(client, "plugin.get", {{"slot", gain}}).at("slot");
	CHECK(!cleared.contains("split"));
	const std::map<std::string, std::vector<Json>> announced = events(client);
	REQUIRE(announced.count("plugin.changed") == 1);
	CHECK(announced.at("plugin.changed").at(0).at("slot").at("id") == gain);
	CHECK(!announced.at("plugin.changed").at(0).at("slot").contains("split"));
	run(client, "history.undo"); // the removal
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("split") == split);
}

TEST_CASE("a slot's split is saved with the project, and a file's invalid ones are dropped", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const ObjectId gain = insert(client, audio.channel, "builtin:gainPan");
	const TestTrack left = monoTrack(client);
	const TestTrack right = monoTrack(client);
	run(client, "plugin.set", {{"slot", gain}, {"split", {{"left", left.channel}, {"right", right.channel}}}});
	const Json saved = run(client, "project.get");
	const Json split = saved.at("slots").at(0).at("split");
	CHECK(toJson(projectFromJson(saved)) == saved);

	// Saved to a file and loaded back, as the project's own entry has it.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "split.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("slots").at(0).at("split") == split);

	// A hand-edited entry's split to a channel that isn't there or isn't mono loses it, like a send's destination.
	for (const Json& destination : {Json(9999), Json(saved.at("channels").at(0).at("id")), Json(left.track)})
	{
		Json bad = saved;
		bad["slots"][0]["split"] = {{"left", destination}, {"right", right.channel}};
		CHECK(!toJson(projectFromJson(bad)).at("slots").at(0).contains("split"));
	}
	// One that would close a loop through another slot's split, too.
	const TestTrack source = monoTrack(client);
	insert(client, source.channel, "builtin:gainPan");
	const TestTrack into = monoTrack(client, "group");
	const TestTrack effect = monoTrack(client, "effect");
	const ObjectId effectSlot = insert(client, effect.channel, "builtin:gainPan");
	run(client, "plugin.set", {{"slot", effectSlot}, {"split", {{"left", source.channel}, {"right", source.channel}}}});
	run(client, "channel.set", {{"channel", into.channel}, {"output", effect.channel}});
	Json looped = run(client, "project.get");
	for (Json& item : looped["slots"])
		if (item.at("channel") == source.channel)
			item["split"] = {{"left", into.channel}, {"right", into.channel}};
	const Project loaded = projectFromJson(looped);
	for (const auto& [id, slot] : loaded.slots)
		if (slot.channel == source.channel)
			CHECK(!toJson(slot).contains("split"));
	CHECK(toJson(loaded).at("slots").size() == looped.at("slots").size());
}

TEST_CASE("plugin.set routes side-chain sources from other channels", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack source = addTrack(client, "effect");
	const TestTrack destination = addTrack(client, "audio");
	const ObjectId gain = insert(client, destination.channel, "builtin:gainPan");
	const Json sources =
		Json::array({{{"input", 0}, {"channel", source.channel}, {"level", -3.0}, {"preFader", true}}});

	events(client);
	Json slot = run(client, "plugin.set", {{"slot", gain}, {"sideChain", sources}}).at("slot");
	REQUIRE(slot.contains("sideChain"));
	CHECK(slot.at("sideChain") == sources);
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("sideChain") == sources);

	// It is announced.
	const std::map<std::string, std::vector<Json>> announced = events(client);
	REQUIRE(announced.at("plugin.changed").size() == 1);
	CHECK(announced.at("plugin.changed")[0].at("slot").at("id") == gain);

	// The graph has no cycle: the send comes from the source channel's node, not the slot's own channel's, and the
	// slot's side-chain input is listed apart from its main audio inputs.
	const Json graph = run(client, "graph.get");
	const Json& nodes = graph.at("nodes");
	const size_t slotNode = nodeOf(nodes, "pluginSlot", gain);
	REQUIRE(slotNode < nodes.size());
	REQUIRE(nodes[slotNode].at("sideChainInputs").size() == 1);
	CHECK(nodes[slotNode].at("sideChainInputs")[0].at("input") == 0);
	const size_t sendNode = nodes[slotNode].at("sideChainInputs")[0].at("from").get<size_t>();
	REQUIRE(sendNode < nodes.size());
	CHECK(nodes[sendNode].at("kind") == "send");
	CHECK(nodes[sendNode].at("object") == source.channel);
	const size_t fromNode = nodeOf(nodes, "channel", source.channel);
	REQUIRE(fromNode < nodes.size());
	CHECK(nodes[sendNode].at("eventInputs") == Json::array({fromNode}));

	// It is one undo step, as the slot's other settings are.
	run(client, "history.undo");
	CHECK(!run(client, "plugin.get", {{"slot", gain}}).at("slot").contains("sideChain"));
	run(client, "history.redo");
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("sideChain") == sources);

	// It is saved with the project and loaded back, as the project's own entry has it.
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "sidechain.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("sideChain") == sources);

	// The graph's loop check knows the side-chain edge: the destination channel cannot play into the source, and with
	// that routing a side-chain from the source is refused too.
	CHECK_THAT(reject(client, "channel.set", {{"channel", destination.channel}, {"output", source.channel}}),
		ContainsSubstring("would make a loop"));
	run(client, "plugin.set", {{"slot", gain}, {"sideChain", nullptr}});
	run(client, "channel.set", {{"channel", destination.channel}, {"output", source.channel}});
	CHECK_THAT(
		reject(client, "plugin.set", {{"slot", gain}, {"sideChain", sources}}), ContainsSubstring("would make a loop"));
	run(client, "channel.set", {{"channel", destination.channel}, {"output", 0}});

	// A MIDI channel has no audio to send, and a level outside the fader's range is refused.
	const TestTrack midi = addTrack(client, "midi");
	CHECK_THAT(
		reject(client, "plugin.set", {{"slot", gain}, {"sideChain", Json::array({{{"channel", midi.channel}}})}}),
		ContainsSubstring("MIDI channel"));
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", gain}, {"sideChain", Json::array({{{"channel", source.channel}, {"level", -200.0}}})}}),
		ContainsSubstring("level"));

	// An empty array or null turns side-chaining off.
	slot = run(client, "plugin.set", {{"slot", gain}, {"sideChain", Json::array()}}).at("slot");
	CHECK(!slot.contains("sideChain"));
	run(client, "plugin.set", {{"slot", gain}, {"sideChain", sources}});
	slot = run(client, "plugin.set", {{"slot", gain}, {"sideChain", nullptr}}).at("slot");
	CHECK(!slot.contains("sideChain"));

	// A hand-edited source from a channel that isn't there or would close a loop is dropped, like a send's
	// destination.
	Json bad = saved;
	bad["slots"][0]["sideChain"] = Json::array({{{"channel", 9999}}});
	CHECK(!toJson(projectFromJson(bad)).at("slots").at(0).contains("sideChain"));
	bad["slots"][0]["sideChain"] = Json::array({{{"channel", source.channel}}});
	for (Json& channel : bad["channels"])
		if (channel.at("id") == destination.channel)
			channel["output"] = source.channel;
	const Project looped = projectFromJson(bad);
	for (const auto& [id, each] : looped.slots)
		if (each.id == gain)
			CHECK(!toJson(each).contains("sideChain"));
}

TEST_CASE("plugin.set routes a side-chain source via a send or an output route", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack source = addTrack(client, "effect");
	const TestTrack destination = addTrack(client, "audio");
	const TestTrack sent = addTrack(client, "effect");
	run(client, "channel.set",
		{{"channel", source.channel},
			{"sends",
				Json::array({{{"send", 1}, {"destination", sent.channel}, {"on", true}, {"level", -6.0},
					{"preFader", false}}})}});
	run(client, "channel.set", {{"channel", source.channel}, {"output", 0}});
	const ObjectId slot = insert(client, destination.channel, "builtin:gainPan");
	const Json sendSource = {
		{"input", 0}, {"channel", source.channel}, {"level", 0.0}, {"preFader", false}, {"via", "send"}, {"send", 0}};

	events(client);
	Json slotJson = run(client, "plugin.set", {{"slot", slot}, {"sideChain", Json::array({sendSource})}}).at("slot");
	REQUIRE(slotJson.contains("sideChain"));
	CHECK(slotJson.at("sideChain") == Json::array({sendSource}));
	CHECK(run(client, "plugin.get", {{"slot", slot}}).at("slot").at("sideChain") == Json::array({sendSource}));
	CHECK(events(client)["plugin.changed"].at(0).at("slot").at("sideChain") == Json::array({sendSource}));

	// The side-chain input comes from the channel's send node, with no side-chain send node of its own.
	Json graph = run(client, "graph.get");
	const Json& nodes = graph.at("nodes");
	const size_t slotNode = nodeOf(nodes, "pluginSlot", slot);
	REQUIRE(slotNode < nodes.size());
	REQUIRE(nodes[slotNode].at("sideChainInputs").size() == 1);
	CHECK(nodes[slotNode].at("sideChainInputs")[0].at("input") == 0);
	size_t sendNodes = 0;
	size_t sendNode = nodes.size();
	for (size_t i = 0; i < nodes.size(); ++i)
		if (nodes[i].at("kind") == "send" && nodes[i].at("object") == source.channel)
		{
			++sendNodes;
			sendNode = i;
		}
	CHECK(sendNodes == 1);
	CHECK(nodes[slotNode].at("sideChainInputs")[0].at("from") == sendNode);

	// Undo and redo it.
	run(client, "history.undo");
	CHECK(!run(client, "plugin.get", {{"slot", slot}}).at("slot").contains("sideChain"));
	run(client, "history.redo");
	CHECK(run(client, "plugin.get", {{"slot", slot}}).at("slot").at("sideChain") == Json::array({sendSource}));

	// It is saved with the project and loaded back, natively and in a project file.
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "sidechain-via.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "plugin.get", {{"slot", slot}}).at("slot").at("sideChain") == Json::array({sendSource}));

	// An output route source takes the channel's audio after its fader, from its output node.
	run(client, "channel.set", {{"channel", source.channel}, {"output", sent.channel}});
	const Json outputSource = {{"input", 0}, {"channel", source.channel}, {"level", 0.0}, {"preFader", false},
		{"via", "output"}, {"output", sent.channel}};
	slotJson = run(client, "plugin.set", {{"slot", slot}, {"sideChain", Json::array({outputSource})}}).at("slot");
	CHECK(slotJson.at("sideChain") == Json::array({outputSource}));
	graph = run(client, "graph.get");
	const size_t routeSlotNode = nodeOf(graph.at("nodes"), "pluginSlot", slot);
	REQUIRE(routeSlotNode < graph.at("nodes").size());
	CHECK(graph.at("nodes").at(routeSlotNode).at("sideChainInputs").at(0).at("from") ==
		nodeOf(graph.at("nodes"), "channel", source.channel));

	// Missing sends and output routes are refused, and so is a loop through routingLoops.
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", slot},
					   {"sideChain", Json::array({{{"channel", source.channel}, {"via", "send"}, {"send", 1}}})}}),
		ContainsSubstring("send"));
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", slot},
					   {"sideChain", Json::array({{{"channel", source.channel}, {"via", "send"}, {"send", 8}}})}}),
		ContainsSubstring("send"));
	run(client, "channel.set", {{"channel", source.channel}, {"output", 0}});
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", slot},
					   {"sideChain",
						   Json::array({{{"channel", source.channel}, {"via", "output"}, {"output", sent.channel}}})}}),
		ContainsSubstring("output route"));
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", slot}, {"sideChain", Json::array({{{"channel", source.channel}, {"via", "nowhere"}}})}}),
		ContainsSubstring("via"));
	run(client, "channel.set", {{"channel", source.channel}, {"output", sent.channel}});
	run(client, "plugin.set", {{"slot", slot}, {"sideChain", nullptr}});
	run(client, "channel.set", {{"channel", destination.channel}, {"output", source.channel}});
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", slot},
					   {"sideChain", Json::array({{{"channel", source.channel}, {"via", "send"}, {"send", 0}}})}}),
		ContainsSubstring("would make a loop"));
	run(client, "channel.set", {{"channel", destination.channel}, {"output", 0}});

	// A file's sources with a missing send, a missing output route or an unknown via are dropped or refused.
	Json badSend = saved;
	for (Json& channel : badSend["channels"])
		if (channel.at("id") == source.channel)
			for (Json& send : channel.at("sends"))
				send["destination"] = 0;
	const Project loaded = projectFromJson(badSend);
	for (const auto& [id, each] : loaded.slots)
		if (each.id == slot)
			CHECK(!toJson(each).contains("sideChain"));
	Json badOutput = saved;
	badOutput["slots"][0]["sideChain"] = Json::array({outputSource});
	const Project noRoute = projectFromJson(badOutput);
	for (const auto& [id, each] : noRoute.slots)
		if (each.id == slot)
			CHECK(!toJson(each).contains("sideChain"));
	Json badIndex = saved;
	badIndex["slots"][0]["sideChain"] = Json::array({{{"channel", source.channel}, {"via", "send"}, {"send", 8}}});
	CHECK_THROWS_AS(projectFromJson(badIndex), std::invalid_argument);
	Json badVia = saved;
	badVia["slots"][0]["sideChain"] = Json::array({{{"channel", source.channel}, {"via", "nowhere"}}});
	CHECK_THROWS_AS(projectFromJson(badVia), std::invalid_argument);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("channel.set divides a channel's insert slots between pre-fader and post-fader", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const ObjectId first = insert(client, audio.channel, "builtin:eq");
	const ObjectId second = insert(client, audio.channel, "builtin:gate");
	const ObjectId third = insert(client, audio.channel, "builtin:limiter");
	const auto channelOf = [&client](ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return channel;
		return Json();
	};
	const auto preFaders = [&client, &audio]
	{
		std::vector<bool> pre;
		const Json list = run(client, "plugin.list", {{"channel", audio.channel}});
		for (const Json& slot : list.at("slots"))
			pre.push_back(slot.at("preFader").get<bool>());
		return pre;
	};
	CHECK(channelOf(audio.channel).at("preFaderSlots") == g_maxSlots);
	CHECK(preFaders() == std::vector<bool>{true, true, true});
	CHECK(run(client, "plugin.get", {{"slot", third}}).at("slot").at("preFader") == true);

	events(client);
	const Json changed = run(client, "channel.set", {{"channel", audio.channel}, {"preFaderSlots", 1}});
	CHECK(changed.at("channel").at("preFaderSlots") == 1);
	const std::map<std::string, std::vector<Json>> announced = events(client);
	REQUIRE(announced.at("channel.changed").size() == 1);
	CHECK(announced.at("channel.changed")[0].at("channel").at("preFaderSlots") == 1);
	CHECK(preFaders() == std::vector<bool>{true, false, false});
	CHECK(run(client, "plugin.get", {{"slot", second}}).at("slot").at("preFader") == false);

	// Undo and redo restore the divider.
	run(client, "history.undo");
	CHECK(channelOf(audio.channel).at("preFaderSlots") == g_maxSlots);
	CHECK(preFaders() == std::vector<bool>{true, true, true});
	run(client, "history.redo");
	CHECK(channelOf(audio.channel).at("preFaderSlots") == 1);
	CHECK(preFaders() == std::vector<bool>{true, false, false});

	// A new slot takes the position of its index: after the divider at the end, before it at the top.
	const ObjectId end = insert(client, audio.channel, "builtin:eq");
	CHECK(run(client, "plugin.get", {{"slot", end}}).at("slot").at("index") == 3);
	CHECK(run(client, "plugin.get", {{"slot", end}}).at("slot").at("preFader") == false);
	const ObjectId top = insert(client, audio.channel, "builtin:eq", 0);
	CHECK(run(client, "plugin.get", {{"slot", top}}).at("slot").at("preFader") == true);
	CHECK(run(client, "plugin.get", {{"slot", first}}).at("slot").at("index") == 1);
	CHECK(run(client, "plugin.get", {{"slot", first}}).at("slot").at("preFader") == false);

	CHECK_THAT(reject(client, "channel.set", {{"channel", audio.channel}, {"preFaderSlots", -1}}),
		ContainsSubstring("preFaderSlots"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio.channel}, {"preFaderSlots", g_maxSlots + 1}}),
		ContainsSubstring("preFaderSlots"));
	const TestTrack midi = addTrack(client, "midi");
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", midi.channel}, {"preFaderSlots", 1}}), ContainsSubstring("MIDI"));
	CHECK(channelOf(audio.channel).at("preFaderSlots") == 1);

	// It is kept with the project, in GNUbase's entry; files without it have every slot before the fader.
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "divider.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(channelOf(audio.channel).at("preFaderSlots") == 1);
	CHECK(run(client, "plugin.get", {{"slot", first}}).at("slot").at("preFader") == false);
	Json old = run(client, "project.get");
	old["channels"][0].erase("preFaderSlots");
	CHECK(projectFromJson(old).channels.at(audio.channel).preFaderSlots == g_maxSlots);
}

TEST_CASE("plugin.insert accepts a scanned effect plugin and follows its kind and selectors", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const gnubase::test::TempDir dir;
	const auto writePlugin = [&dir](const std::string& name)
	{
		const std::filesystem::path file = dir.path() / name;
		std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
		return file.u8string();
	};
	const std::string gain = writePlugin("gain.test");
	const std::string synth = writePlugin("synth.test");
	run(client, "plugins.scan", {{"paths", Json::array({gain, synth})}, {"timeout", 30000}});
	const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	const TestTrack audio = addTrack(client, "audio");

	// The scan knows the test effect: plugin.insert takes it, names the slot after it, and undo removes it.
	const Json slot = run(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "test:gain"}}).at("slot");
	CHECK(slot.at("plugin") == "test:gain");
	CHECK(slot.at("name") == "GNUbase Test Gain");
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Insert plugin");
	run(client, "history.undo");
	CHECK(slotIds(client, audio.channel).empty());

	// A scanned instrument is not an effect.
	CHECK_THAT(reject(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "test:synth"}}),
		ContainsSubstring("instrument"));
	// The selectors leave a hidden plugin out.
	run(client, "plugins.setHidden", {{"plugin", "test:gain"}, {"hidden", true}});
	CHECK_THAT(reject(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "test:gain"}}),
		ContainsSubstring("hidden"));
	run(client, "plugins.setHidden", {{"plugin", "test:gain"}, {"hidden", false}});
	// And the safe mode refuses third-party effects, as it refuses third-party instruments.
	engine.pluginHosts().setDeactivated(true);
	CHECK_THAT(reject(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "test:gain"}}),
		ContainsSubstring("deactivated"));
	engine.pluginHosts().setDeactivated(false);
	run(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "test:gain"}});
}

namespace
{
	// Saves the project, names the slot's plugin in the native entry and loads it back, so that the render factory
	// makes a test plugin in that slot.
	void replaceSlotPlugin(Client& client, const gnubase::test::TempDir& dir, ObjectId slot, const char* plugin)
	{
		const std::string saved = (dir.path() / "replace.dawproject").u8string();
		run(client, "project.save", {{"path", saved}, {"embedMedia", false}});
		std::map<std::string, std::string> entries = gnubase::test::readZip(saved);
		Json extension = Json::parse(entries.at("gnubase.json"));
		for (Json& item : extension.at("project").at("slots"))
			if (item.at("id") == slot)
				item["plugin"] = plugin;
		entries["gnubase.json"] = extension.dump();
		const std::string loaded = (dir.path() / "replaced.dawproject").u8string();
		gnubase::test::writeZip(loaded, entries);
		run(client, "project.load", {{"path", loaded}});
	}
}

TEST_CASE("a side-chain source reaches a plugin's side-chain input in a mixdown", "[integration]")
{
	Engine engine;
	// The test side-chain plugin adds its side-chain input to its main input, so its output is what reached it. The
	// project names it: the render factory makes it in process.
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;

	const TestTrack source = addTrack(client, "audio");
	run(client, "track.set", {{"track", source.track}, {"timeBase", "linear"}});
	gnubase::test::Audio audio;
	audio.samples.assign(4800, 0.5f);
	const std::filesystem::path file = dir.path() / "source.wav";
	gnubase::test::writeWav(file, audio);
	const ObjectId media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	run(client, "audioEvent.add",
		{{"track", source.track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});

	const TestTrack destination = addTrack(client, "audio");
	// Neither the source's direct output nor the destination's own input plays into the mix: what plays is the
	// side-chain.
	run(client, "channel.set", {{"channel", source.channel}, {"output", 0}});
	const ObjectId slot = insert(client, destination.channel, "builtin:gainPan");

	// Save the project and make its slot the test side-chain plugin, then load it back.
	const std::string saved = (dir.path() / "sidechain.dawproject").u8string();
	run(client, "project.save", {{"path", saved}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = gnubase::test::readZip(saved);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& item : extension.at("project").at("slots"))
		if (item.at("id") == slot)
			item["plugin"] = "test:sidechain";
	entries["gnubase.json"] = extension.dump();
	const std::string loaded = (dir.path() / "loaded.dawproject").u8string();
	gnubase::test::writeZip(loaded, entries);
	run(client, "project.load", {{"path", loaded}});

	const auto exportedPeak = [&client, &dir](const char* name)
	{
		const Json started = run(client, "mixdown.export",
			{{"folder", dir.path().u8string()}, {"name", name}, {"start", 0}, {"end", 4000},
				{"sampleFormat", "float32"}});
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		const std::unique_ptr<AudioFileReader> reader =
			AudioFileReader::open(job.at("result").at("files").at(0).at("path").get<std::string>());
		std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
		REQUIRE(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) ==
			static_cast<size_t>(reader->info().frames));
		float peak = 0.0f;
		for (const float sample : samples)
			peak = std::max(peak, std::abs(sample));
		return peak;
	};

	run(client, "plugin.set",
		{{"slot", slot},
			{"sideChain",
				Json::array({{{"input", 0}, {"channel", source.channel}, {"level", 0.0}, {"preFader", false}}})}});
	CHECK(exportedPeak("sidechain") > 0.1);
	run(client, "plugin.set", {{"slot", slot}, {"sideChain", nullptr}});
	CHECK(exportedPeak("silent") == 0.0f);
}

TEST_CASE("a side-chain source via a send or an output route plays that route's audio", "[integration]")
{
	Engine engine;
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;

	const TestTrack source = addTrack(client, "audio");
	run(client, "track.set", {{"track", source.track}, {"timeBase", "linear"}});
	gnubase::test::Audio audio;
	audio.samples.assign(4800, 0.5f);
	const std::filesystem::path file = dir.path() / "source.wav";
	gnubase::test::writeWav(file, audio);
	const ObjectId media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	run(client, "audioEvent.add",
		{{"track", source.track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
	run(client, "channel.set", {{"channel", source.channel}, {"output", 0}});

	const TestTrack destination = addTrack(client, "audio");
	const TestTrack sent = addTrack(client, "effect");
	run(client, "channel.set", {{"channel", sent.channel}, {"output", 0}});
	run(client, "channel.set",
		{{"channel", source.channel},
			{"sends",
				Json::array({{{"send", 1}, {"destination", sent.channel}, {"on", true}, {"level", 0.0},
					{"preFader", false}}})}});
	const ObjectId slot = insert(client, destination.channel, "builtin:gainPan");
	replaceSlotPlugin(client, dir, slot, "test:sidechain");

	const auto exportedPeak = [&client, &dir](const char* name)
	{
		const Json started = run(client, "mixdown.export",
			{{"folder", dir.path().u8string()}, {"name", name}, {"start", 0}, {"end", 4000},
				{"sampleFormat", "float32"}});
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		const std::unique_ptr<AudioFileReader> reader =
			AudioFileReader::open(job.at("result").at("files").at(0).at("path").get<std::string>());
		std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
		REQUIRE(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) ==
			static_cast<size_t>(reader->info().frames));
		float peak = 0.0f;
		for (const float sample : samples)
			peak = std::max(peak, std::abs(sample));
		return peak;
	};

	// The send's audio reaches the side-chain at the send's level: -6.02 dB halves it.
	run(client, "plugin.set",
		{{"slot", slot},
			{"sideChain",
				Json::array({{{"input", 0}, {"channel", source.channel}, {"level", 0.0}, {"preFader", false},
					{"via", "send"}, {"send", 0}}})}});
	const float full = exportedPeak("send-full");
	CHECK(full > 0.1f);
	run(client, "channel.set",
		{{"channel", source.channel}, {"sends", Json::array({{{"send", 1}, {"level", -6.0206}}})}});
	const float half = exportedPeak("send-half");
	CHECK(half > 0.1f);
	CHECK(std::abs((half / full) - 0.5f) < 0.01f);

	// The channel's output route directly into the side-chain carries its post-fader audio, at the send level or not.
	run(client, "channel.set", {{"channel", source.channel}, {"output", sent.channel}});
	run(client, "plugin.set",
		{{"slot", slot},
			{"sideChain",
				Json::array({{{"input", 0}, {"channel", source.channel}, {"level", 0.0}, {"preFader", false},
					{"via", "output"}, {"output", sent.channel}}})}});
	const float routed = exportedPeak("output-route");
	CHECK(std::abs((routed / full) - 1.0f) < 0.01f);
	run(client, "plugin.set", {{"slot", slot}, {"sideChain", nullptr}});
	CHECK(exportedPeak("route-off") == 0.0f);
}

TEST_CASE("a side-chain via a send renders bit-identically at any number of processing threads", "[integration]")
{
	const auto render = [](int threads)
	{
		Engine engine;
		engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
										  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
			{ return gnubase::testformat::createTestPlugin(plugin, host); });
		Client client(engine);
		run(client, "audio.setDevice",
			{{"blockSize", 64}, {"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		const gnubase::test::TempDir dir;
		const TestTrack source = addTrack(client, "audio");
		run(client, "channel.set", {{"channel", source.channel}, {"monitor", true}});
		run(client, "channel.set", {{"channel", source.channel}, {"output", 0}});
		const TestTrack sent = addTrack(client, "effect");
		run(client, "channel.set", {{"channel", sent.channel}, {"output", 0}});
		run(client, "channel.set",
			{{"channel", source.channel},
				{"sends", Json::array({{{"send", 1}, {"destination", sent.channel}, {"on", true}, {"level", -6.0}}})}});
		const TestTrack destination = addTrack(client, "audio");
		const ObjectId slot = insert(client, destination.channel, "builtin:gainPan");
		replaceSlotPlugin(client, dir, slot, "test:sidechain");
		run(client, "plugin.set",
			{{"slot", slot},
				{"sideChain",
					Json::array({{{"input", 0}, {"channel", source.channel}, {"level", 0.0}, {"preFader", false},
						{"via", "send"}, {"send", 0}}})}});
		gnubase::test::waitForPlugin(client, slot, "active");
		run(client, "audio.setProcessing", {{"threads", threads}});
		run(client, "audio.render", {{"frames", 4800}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 4800}}).at("samples");
	};
	const Json single = render(1);
	CHECK(single == render(4));
	CHECK(single.at(4799).get<double>() != 0.0);
}

namespace
{
	void registerTestInstrument(Engine& engine, const std::string& name)
	{
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = "test:" + name;
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test." + name;
		descriptor.name = "GNUbase Test " + name;
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {"instrument"};
		engine.pluginManager().noteLoaded({"test:" + name, "", "GNUbase"}, descriptor);
	}

	const Json* channelJson(const Json& project, ObjectId id)
	{
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return &channel;
		return nullptr;
	}
}

TEST_CASE("instrument.setSideChain routes side-chain sources into a hosted instrument", "[unit]")
{
	Engine engine;
	Client client(engine);
	registerTestInstrument(engine, "sidechaininstrument");
	registerTestInstrument(engine, "synth");
	const TestTrack source = addTrack(client, "effect");
	const TestTrack destination = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", destination.channel}, {"instrument", "test:sidechaininstrument"}});
	const Json sources =
		Json::array({{{"input", 0}, {"channel", source.channel}, {"level", -3.0}, {"preFader", true}}});

	events(client);
	Json channel = run(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", sources}})
					   .at("channel");
	REQUIRE(channel.contains("instrumentSideChain"));
	CHECK(channel.at("instrumentSideChain") == sources);

	// It is announced and is one undo step.
	const std::map<std::string, std::vector<Json>> announced = events(client);
	REQUIRE(announced.at("channel.changed").size() == 1);
	CHECK(announced.at("channel.changed")[0].at("channel").at("id") == destination.channel);
	run(client, "history.undo");
	const Json afterUndo = run(client, "project.get");
	const Json* undone = channelJson(afterUndo, destination.channel);
	REQUIRE(undone != nullptr);
	CHECK(!undone->contains("instrumentSideChain"));
	run(client, "history.redo");
	const Json afterRedo = run(client, "project.get");
	const Json* redone = channelJson(afterRedo, destination.channel);
	REQUIRE(redone != nullptr);
	CHECK(redone->at("instrumentSideChain") == sources);

	// The graph has no cycle: the send comes from the source channel and reaches the instrument's channel node as its
	// side-chain input.
	const Json graph = run(client, "graph.get");
	const Json& nodes = graph.at("nodes");
	const size_t instrumentNode = nodeOf(nodes, "channel", destination.channel);
	REQUIRE(instrumentNode < nodes.size());
	REQUIRE(nodes[instrumentNode].at("sideChainInputs").size() == 1);
	CHECK(nodes[instrumentNode].at("sideChainInputs")[0].at("input") == 0);
	const size_t sendNode = nodes[instrumentNode].at("sideChainInputs")[0].at("from").get<size_t>();
	REQUIRE(sendNode < nodes.size());
	CHECK(nodes[sendNode].at("kind") == "send");
	CHECK(nodes[sendNode].at("object") == source.channel);
	CHECK(nodes[sendNode].at("eventInputs") == Json::array({nodeOf(nodes, "channel", source.channel)}));

	// With an insert slot, the instrument runs on the channel's source node, which receives the side-chain.
	const ObjectId gain = insert(client, destination.channel, "builtin:gainPan");
	const Json withSlot = run(client, "graph.get").at("nodes");
	const size_t sourceNode = nodeOf(withSlot, "channelSource", destination.channel);
	REQUIRE(sourceNode < withSlot.size());
	CHECK(withSlot[sourceNode].at("sideChainInputs").size() == 1);
	run(client, "plugin.remove", {{"slot", gain}});

	// It is saved in the project and loaded back.
	const Json saved = run(client, "project.get");
	CHECK(toJson(projectFromJson(saved)) == saved);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "instrument-sidechain.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json loadedProject = run(client, "project.get");
	const Json* loaded = channelJson(loadedProject, destination.channel);
	REQUIRE(loaded != nullptr);
	CHECK(loaded->at("instrumentSideChain") == sources);

	// The loop check knows the side-chain edge.
	CHECK_THAT(reject(client, "channel.set", {{"channel", destination.channel}, {"output", source.channel}}),
		ContainsSubstring("would make a loop"));
	run(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", nullptr}});
	run(client, "channel.set", {{"channel", destination.channel}, {"output", source.channel}});
	CHECK_THAT(reject(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", sources}}),
		ContainsSubstring("would make a loop"));
	run(client, "channel.set", {{"channel", destination.channel}, {"output", 0}});

	// A MIDI channel has no audio to send, and a level outside the fader's range is refused.
	const TestTrack midi = addTrack(client, "midi");
	CHECK_THAT(reject(client, "instrument.setSideChain",
				   {{"channel", destination.channel}, {"sideChain", Json::array({{{"channel", midi.channel}}})}}),
		ContainsSubstring("MIDI channel"));
	CHECK_THAT(reject(client, "instrument.setSideChain",
				   {{"channel", destination.channel},
					   {"sideChain", Json::array({{{"channel", source.channel}, {"level", -200.0}}})}}),
		ContainsSubstring("level"));

	// An empty array or null turns side-chaining off, and changing the instrument loses the connections.
	channel = run(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", Json::array()}})
				  .at("channel");
	CHECK(!channel.contains("instrumentSideChain"));
	run(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", sources}});
	channel = run(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", nullptr}})
				  .at("channel");
	CHECK(!channel.contains("instrumentSideChain"));
	run(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", sources}});
	channel =
		run(client, "channel.set", {{"channel", destination.channel}, {"instrument", "test:synth"}}).at("channel");
	CHECK(!channel.contains("instrumentSideChain"));
	run(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", sources}});

	// A hand-edited source from a channel that isn't there or would close a loop is dropped, like a send's destination.
	Json bad = run(client, "project.get");
	for (Json& item : bad.at("channels"))
		if (item.at("id") == destination.channel)
			item["instrumentSideChain"] = Json::array({{{"channel", 9999}}});
	const Json droppedProject = toJson(projectFromJson(bad));
	const Json* dropped = channelJson(droppedProject, destination.channel);
	REQUIRE(dropped != nullptr);
	CHECK(!dropped->contains("instrumentSideChain"));
	for (Json& item : bad.at("channels"))
		if (item.at("id") == destination.channel)
		{
			item["instrumentSideChain"] = sources;
			item["output"] = source.channel;
		}
	const Json loopedProject = toJson(projectFromJson(bad));
	const Json* looped = channelJson(loopedProject, destination.channel);
	REQUIRE(looped != nullptr);
	CHECK(!looped->contains("instrumentSideChain"));

	// A duplicated track loses the sources, and removing the source channel removes the source.
	const Json copy = run(client, "track.duplicate", {{"track", destination.track}}).at("track");
	const Json duplicatedProject = run(client, "project.get");
	const Json* copiedChannel = channelJson(duplicatedProject, copy.at("channel").get<ObjectId>());
	REQUIRE(copiedChannel != nullptr);
	CHECK(!copiedChannel->contains("instrumentSideChain"));
	run(client, "track.remove", {{"track", source.track}});
	const Json removedProject = run(client, "project.get");
	const Json* pruned = channelJson(removedProject, destination.channel);
	REQUIRE(pruned != nullptr);
	CHECK(!pruned->contains("instrumentSideChain"));
}

TEST_CASE("a side-chain source reaches a hosted instrument's side-chain input", "[integration]")
{
	for (const bool hosted : {false, true})
	{
		CAPTURE(hosted);
		Engine engine;
		if (hosted)
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			gnubase::plugin::remote::Deadlines patient;
			patient.realtimeMinimum = patient.offline;
			patient.realtimeMaximum = patient.offline;
			engine.pluginHosts().setDeadlines(patient);
		}
		else
		{
			engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
											  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
				{ return gnubase::testformat::createTestPlugin(plugin, host); });
		}
		registerTestInstrument(engine, "sidechaininstrument");
		Client client(engine);
		run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
		const gnubase::test::TempDir dir;

		const TestTrack source = addTrack(client, "audio");
		run(client, "track.set", {{"track", source.track}, {"timeBase", "linear"}});
		gnubase::test::Audio audio;
		audio.samples.assign(4800, 0.5f);
		const std::filesystem::path file = dir.path() / "source.wav";
		gnubase::test::writeWav(file, audio);
		const ObjectId media =
			run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id").get<ObjectId>();
		const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
		run(client, "audioEvent.add",
			{{"track", source.track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
		run(client, "channel.set", {{"channel", source.channel}, {"output", 0}});

		const TestTrack destination = addTrack(client, "instrument");
		run(client, "channel.set", {{"channel", destination.channel}, {"instrument", "test:sidechaininstrument"}});
		run(client, "audio.updatePlugins");
		engine.pluginHosts().run([] {}).get();
		run(client, "audio.updatePlugins");

		const auto exportedPeak = [&client, &dir](const char* name)
		{
			const Json started = run(client, "mixdown.export",
				{{"folder", dir.path().u8string()}, {"name", name}, {"start", 0}, {"end", 4000},
					{"sampleFormat", "float32"}});
			const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			const std::unique_ptr<AudioFileReader> reader =
				AudioFileReader::open(job.at("result").at("files").at(0).at("path").get<std::string>());
			std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
			REQUIRE(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) ==
				static_cast<size_t>(reader->info().frames));
			float peak = 0.0f;
			for (const float sample : samples)
				peak = std::max(peak, std::abs(sample));
			return peak;
		};

		run(client, "instrument.setSideChain",
			{{"channel", destination.channel},
				{"sideChain",
					Json::array({{{"input", 0}, {"channel", source.channel}, {"level", 0.0}, {"preFader", false}}})}});
		CHECK(exportedPeak("sidechain") > 0.1);
		run(client, "instrument.setSideChain", {{"channel", destination.channel}, {"sideChain", nullptr}});
		CHECK(exportedPeak("silent") == 0.0f);
	}
}
#endif

TEST_CASE("the audio engine renders a project with a side-chain from another channel", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const TestTrack source = addTrack(client, "audio");
	const TestTrack destination = addTrack(client, "audio");
	run(client, "channel.set", {{"channel", source.channel}, {"monitor", true}});
	const ObjectId slot = insert(client, destination.channel, "builtin:gainPan");
	run(client, "plugin.set",
		{{"slot", slot}, {"sideChain", Json::array({{{"channel", source.channel}, {"level", 0.0}}})}});
	// The engine's graph puts the send from the source channel, so it renders without a cycle.
	run(client, "audio.render", {{"frames", 4800}});
	const Json peak = run(client, "audio.analyze", {{"channels", Json::array({0})}, {"start", 0}, {"frames", 4800}})
						  .at("channels")
						  .at(0)
						  .at("peak");
	CHECK(peak.get<double>() > 0.1);
}
