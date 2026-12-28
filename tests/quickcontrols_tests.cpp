// SPDX-License-Identifier: GPL-3.0-or-later
// Track quick controls (#195, reference manual pp. 1007-1013, docs/features/quick-controls.md): quickControl.list
// lists a track's 8 slots, quickControl.assign assigns a channel parameter to one or clears it, quickControl.set
// changes the assigned parameter's value, and quickControl.clear removes all assignments; all in one undo step, and
// saved with the project.
#include "engine/dawproject/dawproject.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/processors/gainpan.h"
#include "engine/processors/midieffects.h"
#include "engine/processors/testsynth.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/heldcuethread.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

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

	TestTrack addSynth(Client& client)
	{
		const TestTrack synth = addTrack(client, "instrument");
		run(client, "channel.set", {{"channel", synth.channel}, {"instrument", "testSynth"}});
		return synth;
	}

	Json list(Client& client, ObjectId track)
	{
		return run(client, "quickControl.list", {{"track", track}}).at("quickControls");
	}

	Json globalList(Client& client, ObjectId track)
	{
		return run(client, "quickControl.globalList", {{"track", track}}).at("quickControls");
	}

	Json assign(Client& client, ObjectId track, int slot, const Json& target)
	{
		return run(client, "quickControl.assign", {{"track", track}, {"slot", slot}, {"target", target}})
			.at("quickControls");
	}

	Json channel(Client& client, ObjectId channelId)
	{
		const Json channels = run(client, "project.get").at("channels");
		const auto found = std::find_if(
			channels.begin(), channels.end(), [channelId](const Json& c) { return c.at("id") == channelId; });
		REQUIRE(found != channels.end());
		return *found;
	}

	Json slot(const Json& slots, int index)
	{
		REQUIRE(slots.size() == g_maxQuickControls);
		return slots.at(index);
	}

#ifndef GNUBASE_NO_TEST_PLUGINS
	void registerTestEffect(Engine& engine, const std::string& name, const char* feature = "audio-effect")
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

	bool until(const std::function<bool()>& condition, std::chrono::milliseconds timeout = std::chrono::seconds(30))
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (condition())
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return condition();
	}

	Json parameterNamed(Client& client, ObjectId channel, const std::string& name)
	{
		const Json listed = run(client, "parameter.list", {{"channel", channel}});
		if (!listed.is_object() || !listed.contains("parameters") || !listed.at("parameters").is_array())
			return {};
		for (const Json& each : listed.at("parameters"))
			if (each.is_object() && each.value("name", std::string()) == name)
				return each;
		return {};
	}
#endif
}

TEST_CASE("quickControl.list lists a track's 8 empty slots, and refuses tracks without a channel", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const Json slots = list(client, audio.track);
	REQUIRE(slots.size() == 8);
	for (const Json& each : slots)
	{
		CHECK(each.at("target").is_null());
		CHECK_FALSE(each.contains("name"));
	}
	CHECK(slot(slots, 0).at("slot") == 0);
	CHECK(slot(slots, 7).at("slot") == 7);
	// The assignments are saved with the project, in project.get's track.
	const Json tracks = run(client, "project.get").at("tracks");
	const auto found =
		std::find_if(tracks.begin(), tracks.end(), [id = audio.track](const Json& t) { return t.at("id") == id; });
	REQUIRE(found != tracks.end());
	CHECK(found->at("quickControls").size() == 8);
	CHECK(found->at("quickControls").at(0).is_null());

	CHECK_THAT(reject(client, "quickControl.list", {{"track", 9999}}), ContainsSubstring("9999"));
	const ObjectId marker = run(client, "track.add", {{"type", "marker"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "quickControl.list", {{"track", marker}}), ContainsSubstring("no channel"));
}

TEST_CASE("quickControl.assign assigns a channel parameter to a slot, one undo step, and clears it again", "[unit]")
{
	Engine engine;
	Client sender(engine);
	Client listener(engine);
	const TestTrack audio = addTrack(sender, "audio");

	// Volume on slot 1: the slot lists the parameter with its value and display text.
	const Json assigned = assign(sender, audio.track, 0, {{"type", "volume"}});
	CHECK(slot(assigned, 0).at("target") == Json{{"type", "volume"}});
	CHECK(slot(assigned, 0).at("name") == "Volume");
	CHECK(slot(assigned, 0).at("value") == 0.0);
	CHECK(slot(assigned, 0).at("text") == "0.00 dB");
	CHECK(slot(assigned, 0).at("unit") == "dB");
	CHECK(slot(assigned, 1).at("target").is_null());
	CHECK(slot(list(sender, audio.track), 0).at("target") == Json{{"type", "volume"}});

	// The assignment is announced as a track.changed, to every client.
	std::vector<std::string> names;
	while (const auto message = listener.poll())
		if (const auto* event = std::get_if<Event>(&*message))
		{
			names.push_back(event->name);
			if (event->name == "track.changed")
				CHECK(event->data.at("track").at("quickControls").at(0) == Json{{"type", "volume"}});
		}
	CHECK(std::find(names.begin(), names.end(), "track.changed") != names.end());

	// Pan on slot 2, mute (stepped, with options) on slot 3.
	assign(sender, audio.track, 1, {{"type", "pan"}});
	assign(sender, audio.track, 2, {{"type", "mute"}});
	const Json slots = list(sender, audio.track);
	CHECK(slot(slots, 1).at("name") == "Pan");
	CHECK(slot(slots, 2).at("stepped") == true);
	CHECK(slot(slots, 2).at("options") == Json::array({"Off", "On"}));

	// A strip parameter, and one of an instrument track's instrument.
	assign(sender, audio.track, 3, {{"type", "strip"}, {"parameter", 0}});
	CHECK(slot(list(sender, audio.track), 3).at("target") == Json{{"type", "strip"}, {"parameter", 0}});
	const TestTrack synth = addSynth(sender);
	assign(sender, synth.track, 0, {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}});
	CHECK(slot(list(sender, synth.track), 0).at("name") == "Level");

	// A MIDI track's only parameter is mute.
	const TestTrack midi = addTrack(sender, "midi");
	assign(sender, midi.track, 0, {{"type", "mute"}});
	CHECK_THAT(
		reject(sender, "quickControl.assign", {{"track", midi.track}, {"slot", 1}, {"target", {{"type", "volume"}}}}),
		ContainsSubstring("no volume"));

	// Refused: a slot out of range, a target the channel doesn't have, a target with a key that doesn't belong to it.
	CHECK_THAT(
		reject(sender, "quickControl.assign", {{"track", audio.track}, {"slot", 8}, {"target", {{"type", "volume"}}}}),
		ContainsSubstring("slot"));
	CHECK_THAT(reject(sender, "quickControl.assign",
				   {{"track", audio.track}, {"slot", 0}, {"target", {{"type", "strip"}, {"parameter", 999}}}}),
		ContainsSubstring("999"));
	CHECK_THAT(reject(sender, "quickControl.assign",
				   {{"track", audio.track}, {"slot", 0}, {"target", {{"type", "volume"}, {"slot", 5}}}}),
		ContainsSubstring("doesn't belong"));
	CHECK_THAT(reject(sender, "quickControl.assign",
				   {{"track", audio.track}, {"slot", 0}, {"target", {{"type", "controller"}, {"number", 7}}}}),
		ContainsSubstring("target.type"));

	// Assigning again replaces the slot, and null clears it: both one undo step, and undo takes them back.
	assign(sender, audio.track, 0, {{"type", "pan"}});
	CHECK(slot(list(sender, audio.track), 0).at("target") == Json{{"type", "pan"}});
	assign(sender, audio.track, 0, Json());
	CHECK(slot(list(sender, audio.track), 0).at("target").is_null());
	run(sender, "history.undo");
	CHECK(slot(list(sender, audio.track), 0).at("target") == Json{{"type", "pan"}});
	run(sender, "history.undo");
	CHECK(slot(list(sender, audio.track), 0).at("target") == Json{{"type", "volume"}});
	run(sender, "history.redo");
	run(sender, "history.redo");
	CHECK(slot(list(sender, audio.track), 0).at("target").is_null());
}

TEST_CASE("quickControl.set changes the assigned parameter's value, one undo step, and refuses an empty slot", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	assign(client, audio.track, 0, {{"type", "volume"}});
	assign(client, audio.track, 1, {{"type", "mute"}});

	// By value and by display text, stopped at the range; the result is the parameter, as parameter.set returns it.
	const Json changed =
		run(client, "quickControl.set", {{"track", audio.track}, {"slot", 0}, {"value", -6.0}}).at("parameter");
	CHECK(changed.at("target") == Json{{"type", "volume"}});
	CHECK(changed.at("value") == -6.0);
	CHECK(channel(client, audio.channel).at("volume") == -6.0);
	run(client, "quickControl.set", {{"track", audio.track}, {"slot", 0}, {"text", "-12 dB"}});
	CHECK(channel(client, audio.channel).at("volume") == -12.0);
	run(client, "quickControl.set", {{"track", audio.track}, {"slot", 0}, {"value", -1000.0}});
	CHECK(channel(client, audio.channel).at("volume") == g_minChannelVolume);
	// A stepped parameter rounds to whole numbers, and takes an option's name as text.
	run(client, "quickControl.set", {{"track", audio.track}, {"slot", 1}, {"value", 0.6}});
	CHECK(channel(client, audio.channel).at("mute") == true);
	run(client, "quickControl.set", {{"track", audio.track}, {"slot", 1}, {"text", "Off"}});
	CHECK(channel(client, audio.channel).at("mute") == false);
	// The list shows the new values.
	CHECK(slot(list(client, audio.track), 0).at("text") == "-144.00 dB");

	// An empty slot, a slot out of range, a value and text at once, and text that isn't a value.
	CHECK_THAT(reject(client, "quickControl.set", {{"track", audio.track}, {"slot", 4}, {"value", 1.0}}),
		ContainsSubstring("no parameter"));
	CHECK_THAT(reject(client, "quickControl.set", {{"track", audio.track}, {"slot", 8}, {"value", 1.0}}),
		ContainsSubstring("slot"));
	CHECK_THAT(reject(client, "quickControl.set", {{"track", audio.track}, {"slot", 0}, {"value", 1.0}, {"text", "1"}}),
		ContainsSubstring("not both"));
	CHECK_THAT(reject(client, "quickControl.set", {{"track", audio.track}, {"slot", 0}, {"text", "loud"}}),
		ContainsSubstring("loud"));

	// One undo step takes each value back: the mute's two sets, the -144, the -12, then the -6.
	run(client, "history.undo");
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(channel(client, audio.channel).at("volume") == -12.0);
	run(client, "history.undo");
	CHECK(channel(client, audio.channel).at("volume") == -6.0);
	run(client, "history.undo");
	CHECK(channel(client, audio.channel).at("volume") == 0.0);
}

TEST_CASE("quickControl.clear removes all assignments in one undo step", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	assign(client, audio.track, 0, {{"type", "volume"}});
	assign(client, audio.track, 7, {{"type", "pan"}});
	run(client, "quickControl.clear", {{"track", audio.track}});
	for (const Json& each : list(client, audio.track))
		CHECK(each.at("target").is_null());
	run(client, "history.undo");
	CHECK(slot(list(client, audio.track), 0).at("target") == Json{{"type", "volume"}});
	CHECK(slot(list(client, audio.track), 7).at("target") == Json{{"type", "pan"}});
	CHECK_THAT(reject(client, "quickControl.clear", {{"track", 9999}}), ContainsSubstring("9999"));
}

TEST_CASE("quick control assignments are saved with the project, and files from before them load", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const TestTrack synth = addSynth(client);
	assign(client, audio.track, 0, {{"type", "volume"}});
	assign(client, audio.track, 2, {{"type", "strip"}, {"parameter", 3}});
	assign(client, synth.track, 1, {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}});

	const Json saved = run(client, "project.get");
	const Project loaded = projectFromJson(saved);
	CHECK(loaded.trackById.at(audio.track).quickControls.at(0) == AutomationTarget{AutomationTargetType::Volume});
	CHECK(loaded.trackById.at(audio.track).quickControls.at(2) ==
		AutomationTarget{AutomationTargetType::Strip, 3, 0, 0, 0});
	CHECK(loaded.trackById.at(synth.track).quickControls.at(1) ==
		AutomationTarget{AutomationTargetType::Instrument, processors::TestSynth::Level, 0, 0, 0});
	CHECK(!loaded.trackById.at(audio.track).quickControls.at(1).has_value());
	CHECK(toJson(loaded) == saved);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "quickcontrols.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(slot(list(client, audio.track), 0).at("target") == Json{{"type", "volume"}});
	CHECK(slot(list(client, synth.track), 1).at("name") == "Level");

	// A file from before #195 has no quick controls, and one from a newer build with an unknown target type leaves the
	// slot empty.
	Json old = saved;
	for (Json& track : old.at("tracks"))
		track.erase("quickControls");
	CHECK(projectFromJson(old).trackById.at(audio.track).quickControls.at(0).has_value() == false);
	Json newer = saved;
	for (Json& track : newer.at("tracks"))
		if (track.at("id") == audio.track)
			track.at("quickControls").at(0) = {{"type", "futureTarget"}};
	CHECK(projectFromJson(newer).trackById.at(audio.track).quickControls.at(0).has_value() == false);
}

TEST_CASE("duplicating a track remaps its quick controls' plugin targets to the copied slots", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const ObjectId pluginSlot =
		run(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	const Json pluginTarget = {{"type", "plugin"}, {"slot", pluginSlot}, {"parameter", processors::GainPan::Gain}};
	assign(client, audio.track, 0, pluginTarget);
	assign(client, audio.track, 1, {{"type", "volume"}});

	// The copy's slots get new ids, and the quick control on the plugin parameter names the copy's slot, not the
	// original's.
	const ObjectId copy = run(client, "track.duplicate", {{"track", audio.track}}).at("track").at("id").get<ObjectId>();
	const Json copied = run(client, "project.get").at("tracks");
	const auto found = std::find_if(copied.begin(), copied.end(), [copy](const Json& t) { return t.at("id") == copy; });
	REQUIRE(found != copied.end());
	const ObjectId copiedChannel = found->at("channel").get<ObjectId>();
	const Json copiedSlots = channel(client, copiedChannel).at("slots");
	REQUIRE(copiedSlots.size() == 1);
	const ObjectId copiedSlot = copiedSlots.at(0).get<ObjectId>();
	CHECK(copiedSlot != pluginSlot);
	CHECK(found->at("quickControls").at(0) ==
		Json{{"type", "plugin"}, {"slot", copiedSlot}, {"parameter", processors::GainPan::Gain}});
	CHECK(found->at("quickControls").at(1) == Json{{"type", "volume"}});

	// The copy's slot lists the parameter, and quickControl.set on the copy changes the copy's slot only.
	CHECK(slot(list(client, copy), 0).at("name") == "Gain");
	run(client, "quickControl.set", {{"track", copy}, {"slot", 0}, {"value", -6.0}});
	const Json slotsNow = run(client, "project.get").at("slots");
	const auto valueOf = [&slotsNow](ObjectId id)
	{
		const auto at =
			std::find_if(slotsNow.begin(), slotsNow.end(), [id](const Json& s) { return s.at("id") == id; });
		REQUIRE(at != slotsNow.end());
		for (const Json& parameter : at->at("parameters"))
			if (parameter.at("parameter") == processors::GainPan::Gain)
				return parameter.at("value").get<double>();
		return 0.0;
	};
	CHECK(valueOf(copiedSlot) == -6.0);
	CHECK(valueOf(pluginSlot) == 0.0);
}

TEST_CASE("quick control presets: saved from a track to the settings folder, loaded onto another in one undo step",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	// A plugin target names its insert by position in a preset (0 the top one), since slot ids are the project's, and
	// its plugin.
	const Json gain = {
		{"type", "plugin"}, {"insert", 1}, {"plugin", "builtin:gainPan"}, {"parameter", processors::GainPan::Gain}};
	const Json mix = Json::array({{{"type", "volume"}}, gain, {{"type", "mute"}}, nullptr, nullptr, nullptr, nullptr,
		{{"type", "strip"}, {"parameter", 0}}});
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Json listed = run(client, "quickControl.presets");
		CHECK(listed.at("presets").empty());
		CHECK(listed.at("file").is_string());
		// The data of the last event of that name that arrived, null if none did.
		const auto lastEvent = [&client](const std::string& name)
		{
			Json data;
			while (const std::optional<gnubase::engine::Message> message = client.poll())
				if (const auto* event = std::get_if<gnubase::engine::Event>(&*message);
					event != nullptr && event->name == name)
					data = event->data;
			return data;
		};
		const auto insert = [&client](ObjectId channelId, const std::string& plugin = "builtin:gainPan")
		{
			return run(client, "plugin.insert", {{"channel", channelId}, {"plugin", plugin}})
				.at("slot")
				.at("id")
				.get<ObjectId>();
		};
		const TestTrack audio = addTrack(client, "audio");
		insert(audio.channel);
		const ObjectId second = insert(audio.channel);
		assign(client, audio.track, 0, {{"type", "volume"}});
		assign(
			client, audio.track, 1, {{"type", "plugin"}, {"slot", second}, {"parameter", processors::GainPan::Gain}});
		assign(client, audio.track, 2, {{"type", "mute"}});
		assign(client, audio.track, 7, {{"type", "strip"}, {"parameter", 0}});
		// Saving changes nothing in the project, so it is no undo step.
		const Json history = run(client, "history.get");
		CHECK(run(client, "quickControl.savePreset", {{"track", audio.track}, {"name", "Mix"}}).at("preset") ==
			Json{{"name", "Mix"}, {"factory", false}, {"quickControls", mix}});
		CHECK(run(client, "history.get") == history);
		CHECK(lastEvent("quickControl.presetsChanged") == Json{{"presets", Json::array({"Mix"})}});
		CHECK(run(client, "quickControl.presets").at("presets") ==
			Json::array({{{"name", "Mix"}, {"factory", false}, {"quickControls", mix}}}));

		// Loading gives another track the assignments its channel has, in one undo step: with one insert only, the
		// plugin's slot stays empty; with two, it names the track's own second slot.
		const TestTrack other = addTrack(client, "audio");
		insert(other.channel);
		assign(client, other.track, 3, {{"type", "pan"}});
		Json slots =
			run(client, "quickControl.loadPreset", {{"track", other.track}, {"name", "Mix"}}).at("quickControls");
		CHECK(slot(slots, 0).at("target") == Json{{"type", "volume"}});
		CHECK(slot(slots, 1).at("target").is_null());
		CHECK(slot(slots, 2).at("target") == Json{{"type", "mute"}});
		CHECK(slot(slots, 3).at("target").is_null());
		CHECK(slot(slots, 7).at("name") == slot(list(client, audio.track), 7).at("name"));
		run(client, "history.undo");
		CHECK(slot(list(client, other.track), 0).at("target").is_null());
		CHECK(slot(list(client, other.track), 3).at("target") == Json{{"type", "pan"}});
		const ObjectId otherSecond = insert(other.channel);
		slots = run(client, "quickControl.loadPreset", {{"track", other.track}, {"name", "Mix"}}).at("quickControls");
		CHECK(slot(slots, 1).at("target") ==
			Json{{"type", "plugin"}, {"slot", otherSecond}, {"parameter", processors::GainPan::Gain}});
		CHECK(slot(slots, 1).at("name") == "Gain");

		// A track with another plugin at that insert leaves the slot empty: its parameter ids are the other plugin's.
		const TestTrack gated = addTrack(client, "audio");
		insert(gated.channel);
		insert(gated.channel, "builtin:gate");
		slots = run(client, "quickControl.loadPreset", {{"track", gated.track}, {"name", "Mix"}}).at("quickControls");
		CHECK(slot(slots, 0).at("target") == Json{{"type", "volume"}});
		CHECK(slot(slots, 1).at("target").is_null());

		// A MIDI track's channel has mute only.
		const TestTrack midi = addTrack(client, "midi");
		slots = run(client, "quickControl.loadPreset", {{"track", midi.track}, {"name", "Mix"}}).at("quickControls");
		for (int index = 0; index < 8; ++index)
			CHECK(slot(slots, index).at("target") == (index == 2 ? Json{{"type", "mute"}} : Json()));

		// A target whose plugin is gone is saved as an empty slot.
		run(client, "plugin.remove", {{"slot", second}});
		run(client, "quickControl.savePreset", {{"track", audio.track}, {"name", "Gone"}});
		CHECK(run(client, "quickControl.presets").at("presets").at(1).at("quickControls").at(1).is_null());
		CHECK(lastEvent("quickControl.presetsChanged") == Json{{"presets", Json::array({"Mix", "Gone"})}});
		run(client, "quickControl.removePreset", {{"name", "Gone"}});
		CHECK(lastEvent("quickControl.presetsChanged") == Json{{"presets", Json::array({"Mix"})}});

		CHECK_THAT(reject(client, "quickControl.loadPreset", {{"track", other.track}, {"name", "Gone"}}),
			ContainsSubstring("no quick control preset Gone"));
		CHECK_THAT(reject(client, "quickControl.removePreset", {{"name", "Gone"}}),
			ContainsSubstring("no quick control preset Gone"));
		CHECK_THAT(reject(client, "quickControl.savePreset", {{"track", audio.track}, {"name", ""}}),
			ContainsSubstring("name"));
		CHECK_THAT(
			reject(client, "quickControl.savePreset", {{"track", 9999}, {"name", "Mix"}}), ContainsSubstring("9999"));
	}

	// They come back when GNUbase starts again; a preset this build can't read is skipped and stays in the file.
	const std::filesystem::path file = dir.path() / "quick-control-presets.json";
	Json document = Json::parse(std::ifstream(file));
	Json future = mix;
	future.at(0) = {{"type", "futureTarget"}};
	document["values"]["quickControl.presets"].push_back({{"name", "Future"}, {"quickControls", future}});
	std::ofstream(file) << document.dump();
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json listed = run(client, "quickControl.presets");
	CHECK(listed.at("presets") == Json::array({{{"name", "Mix"}, {"factory", false}, {"quickControls", mix}}}));
	REQUIRE(listed.at("problems").size() == 1);
	CHECK_THAT(listed.at("problems").at(0).get<std::string>(), ContainsSubstring("skipped preset 2"));
}

TEST_CASE("quick control presets: an instrument or MIDI effect target loads only onto that instrument or effect",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Json saved;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const auto setUp = [&client](const char* instrument, const char* effect)
		{
			const TestTrack track = addTrack(client, "instrument");
			run(client, "channel.set",
				{{"channel", track.channel}, {"instrument", instrument},
					{"midiInserts", {{"divider", 1}, {"slots", {{{"effect", effect}}}}}}});
			return track;
		};
		// An instrument target is saved with its instrument, a MIDI effect target with the effect in its MIDI slot.
		const TestTrack synth = setUp("testSynth", "arpeggiator");
		assign(client, synth.track, 0, {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}});
		assign(client, synth.track, 1,
			{{"type", "midiEffect"}, {"number", 0}, {"parameter", processors::Arpeggiator::Mode}});
		saved = run(client, "quickControl.savePreset", {{"track", synth.track}, {"name", "Synth"}}).at("preset");
		CHECK(saved.at("quickControls").at(0) ==
			Json{{"type", "instrument"}, {"instrument", "testSynth"}, {"parameter", processors::TestSynth::Level}});
		CHECK(saved.at("quickControls").at(1) ==
			Json{{"type", "midiEffect"}, {"number", 0}, {"effect", "arpeggiator"},
				{"parameter", processors::Arpeggiator::Mode}});

		// Loaded onto a track with the same instrument and effect, they are assigned.
		const TestTrack same = setUp("testSynth", "arpeggiator");
		Json slots =
			run(client, "quickControl.loadPreset", {{"track", same.track}, {"name", "Synth"}}).at("quickControls");
		CHECK(slot(slots, 0).at("target") == Json{{"type", "instrument"}, {"parameter", processors::TestSynth::Level}});
		CHECK(slot(slots, 1).at("target") ==
			Json{{"type", "midiEffect"}, {"number", 0}, {"parameter", processors::Arpeggiator::Mode}});

		// A sampler's and a transformer's parameter ids mean other parameters (Root key, Condition): the slots stay
		// empty.
		const TestTrack other = setUp("sampler", "transformer");
		slots = run(client, "quickControl.loadPreset", {{"track", other.track}, {"name", "Synth"}}).at("quickControls");
		CHECK(slot(slots, 0).at("target").is_null());
		CHECK(slot(slots, 1).at("target").is_null());
	}

	// The file's targets must name their processor.
	const std::filesystem::path file = dir.path() / "quick-control-presets.json";
	Json document = Json::parse(std::ifstream(file));
	Json nameless = saved.at("quickControls");
	nameless.at(0).erase("instrument");
	nameless.at(1).erase("effect");
	document["values"]["quickControl.presets"] = Json::array({{{"name", "Nameless"}, {"quickControls", nameless}}});
	std::ofstream(file) << document.dump();
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json listed = run(client, "quickControl.presets");
	CHECK(listed.at("presets").empty());
	REQUIRE(listed.at("problems").size() == 1);
	CHECK_THAT(listed.at("problems").at(0).get<std::string>(), ContainsSubstring("names its instrument"));
}

TEST_CASE("quickControl.renamePreset renames a user's quick control preset", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	assign(client, audio.track, 0, {{"type", "volume"}});
	run(client, "quickControl.savePreset", {{"track", audio.track}, {"name", "Mix"}});
	run(client, "quickControl.savePreset", {{"track", audio.track}, {"name", "Other"}});
	while (client.poll())
	{
	}

	// The preset keeps its place and its assignments, and quickControl.presetsChanged announces the new names.
	run(client, "quickControl.renamePreset", {{"name", "Mix"}, {"newName", "Faders"}});
	const Json presets = run(client, "quickControl.presets").at("presets");
	REQUIRE(presets.size() == 2);
	CHECK(presets.at(0).at("name") == "Faders");
	CHECK(presets.at(0).at("quickControls").at(0) == Json{{"type", "volume"}});
	CHECK(presets.at(1).at("name") == "Other");
	Json announced;
	while (const std::optional<gnubase::engine::Message> message = client.poll())
		if (const auto* event = std::get_if<gnubase::engine::Event>(&*message);
			event != nullptr && event->name == "quickControl.presetsChanged")
			announced = event->data;
	CHECK(announced == Json{{"presets", Json::array({"Faders", "Other"})}});

	CHECK_THAT(reject(client, "quickControl.renamePreset", {{"name", "Mix"}, {"newName", "Drums"}}),
		ContainsSubstring("no quick control preset Mix"));
	CHECK_THAT(reject(client, "quickControl.renamePreset", {{"name", "Faders"}, {"newName", "Other"}}),
		ContainsSubstring("Other"));
	CHECK_THAT(reject(client, "quickControl.renamePreset", {{"name", "Faders"}, {"newName", ""}}),
		ContainsSubstring("newName"));
	CHECK(run(client, "quickControl.presets").at("presets") == presets);

	// The new name is in the settings folder for the next start.
	Engine again(gnubase::audio::makeBackends(), dir.path());
	Client next(again);
	CHECK(run(next, "quickControl.presets").at("presets") == presets);
}

TEST_CASE(
	"track presets carry the quick control assignments, a plugin target on the copy of its insert", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const auto insert = [&client](ObjectId channelId)
	{
		return run(client, "plugin.insert", {{"channel", channelId}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	};
	const TestTrack audio = addTrack(client, "audio");
	insert(audio.channel);
	const ObjectId second = insert(audio.channel);
	assign(client, audio.track, 0, {{"type", "volume"}});
	assign(client, audio.track, 1, {{"type", "plugin"}, {"slot", second}, {"parameter", processors::GainPan::Gain}});
	assign(client, audio.track, 7, {{"type", "strip"}, {"parameter", 0}});
	run(client, "track.savePreset", {{"tracks", {audio.track}}, {"name", "Voice"}});

	// The slots of a track that gets the preset's sound name its own copies of the inserts (p. 243).
	const auto checkCopied = [&client](const TestTrack& track)
	{
		const Json inserts = channel(client, track.channel).at("slots");
		REQUIRE(inserts.size() == 2);
		const Json slots = list(client, track.track);
		CHECK(slot(slots, 0).at("target") == Json{{"type", "volume"}});
		CHECK(slot(slots, 1).at("target") ==
			Json{{"type", "plugin"}, {"slot", inserts.at(1)}, {"parameter", processors::GainPan::Gain}});
		CHECK(slot(slots, 1).at("name") == "Gain");
		CHECK(slot(slots, 3).at("target").is_null());
		CHECK(slot(slots, 7).at("target") == Json{{"type", "strip"}, {"parameter", 0}});
	};
	const TestTrack other = addTrack(client, "audio");
	assign(client, other.track, 3, {{"type", "pan"}});
	run(client, "track.loadPreset", {{"tracks", {other.track}}, {"name", "Voice"}});
	checkCopied(other);
	run(client, "history.undo");
	CHECK(slot(list(client, other.track), 0).at("target").is_null());
	CHECK(slot(list(client, other.track), 3).at("target") == Json{{"type", "pan"}});

	const Json added = run(client, "track.addFromPreset", {{"name", "Voice"}}).at("tracks");
	REQUIRE(added.size() == 1);
	const ObjectId addedTrack = added.at(0).get<ObjectId>();
	const Json tracks = run(client, "project.get").at("tracks");
	const auto found =
		std::find_if(tracks.begin(), tracks.end(), [addedTrack](const Json& t) { return t.at("id") == addedTrack; });
	REQUIRE(found != tracks.end());
	checkCopied({addedTrack, found->at("channel").get<ObjectId>()});
}

TEST_CASE("quickControl.assign takes another track's parameter, which presets leave out", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const TestTrack other = addTrack(client, "audio");
	const Json otherVolume = {{"type", "volume"}, {"track", other.track}};

	// The slot names the other track, and quickControl.set changes that track's channel (reference manual p. 1012).
	CHECK(slot(assign(client, audio.track, 0, otherVolume), 0).at("target") == otherVolume);
	CHECK(slot(list(client, audio.track), 0).at("name") == "Volume");
	run(client, "quickControl.set", {{"track", audio.track}, {"slot", 0}, {"value", -6.0}});
	CHECK(channel(client, other.channel).at("volume") == -6.0);
	CHECK(channel(client, audio.channel).at("volume") == 0.0);
	// The track's own track is its own channel.
	CHECK(slot(assign(client, audio.track, 1, {{"type", "pan"}, {"track", audio.track}}), 1).at("target") ==
		Json{{"type", "pan"}});

	CHECK_THAT(reject(client, "quickControl.assign",
				   {{"track", audio.track}, {"slot", 2}, {"target", {{"type", "volume"}, {"track", 9999}}}}),
		ContainsSubstring("9999"));
	const ObjectId marker = run(client, "track.add", {{"type", "marker"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "quickControl.assign",
				   {{"track", audio.track}, {"slot", 2}, {"target", {{"type", "volume"}, {"track", marker}}}}),
		ContainsSubstring("has no channel"));
	CHECK_THAT(reject(client, "quickControl.assign",
				   {{"track", audio.track}, {"slot", 2},
					   {"target", {{"type", "instrument"}, {"parameter", 0}, {"track", other.track}}}}),
		ContainsSubstring("instrument"));

	// Saved with the project.
	const Json saved = run(client, "project.get");
	CHECK(projectFromJson(saved).trackById.at(audio.track).quickControlTracks.at(0) == other.track);
	CHECK(toJson(projectFromJson(saved)) == saved);

	// Quick control presets and track presets leave it out (p. 1012).
	run(client, "quickControl.savePreset", {{"track", audio.track}, {"name", "Mix"}});
	const Json preset = run(client, "quickControl.presets").at("presets").at(0).at("quickControls");
	CHECK(preset.at(0).is_null());
	CHECK(preset.at(1) == Json{{"type", "pan"}});
	run(client, "track.savePreset", {{"tracks", {audio.track}}, {"name", "Track"}});
	const TestTrack third = addTrack(client, "audio");
	run(client, "track.loadPreset", {{"tracks", {third.track}}, {"name", "Track"}});
	CHECK(slot(list(client, third.track), 0).at("target").is_null());
	CHECK(slot(list(client, third.track), 1).at("target") == Json{{"type", "pan"}});

	// With the other track gone the slot keeps its target but has no parameter.
	run(client, "track.remove", {{"track", other.track}});
	CHECK(!slot(list(client, audio.track), 0).contains("name"));
	CHECK_THAT(reject(client, "quickControl.set", {{"track", audio.track}, {"slot", 0}, {"value", 0.0}}),
		ContainsSubstring(std::to_string(other.track)));
}

TEST_CASE("moving a slot from the track's own parameter to another track's is one undo step", "[integration]")
{
	Engine engine;
	Client client(engine);
	const TestTrack audio = addTrack(client, "audio");
	const TestTrack other = addTrack(client, "audio");
	const Json otherVolume = {{"type", "volume"}, {"track", other.track}};
	assign(client, audio.track, 0, {{"type", "volume"}});
	assign(client, audio.track, 0, otherVolume);

	run(client, "history.undo");
	CHECK(slot(list(client, audio.track), 0).at("target") == Json{{"type", "volume"}});
	run(client, "history.redo");
	CHECK(slot(list(client, audio.track), 0).at("target") == otherVolume);
}

TEST_CASE("track.import carries the quick controls, a plugin target on the copy of its insert", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const auto insert = [&client](ObjectId channelId)
	{
		return run(client, "plugin.insert", {{"channel", channelId}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	};
	const TestTrack audio = addTrack(client, "audio");
	const TestTrack other = addTrack(client, "audio");
	insert(audio.channel);
	const ObjectId second = insert(audio.channel);
	const Json gain = {{"type", "plugin"}, {"slot", second}, {"parameter", processors::GainPan::Gain}};
	assign(client, audio.track, 1, gain);
	assign(client, audio.track, 2, {{"type", "volume"}, {"track", other.track}});
	const std::string file = (dir.path() / "voice.dawproject").u8string();
	run(client, "track.export", {{"tracks", {audio.track}}, {"path", file}});

	// The other track's slot comes empty, the plugin target names the imported track's copy of the insert.
	const auto checkImported = [&client](const TestTrack& track)
	{
		const Json inserts = channel(client, track.channel).at("slots");
		REQUIRE(inserts.size() == 2);
		const Json slots = list(client, track.track);
		CHECK(slot(slots, 1).at("target") ==
			Json{{"type", "plugin"}, {"slot", inserts.at(1)}, {"parameter", processors::GainPan::Gain}});
		CHECK(slot(slots, 2).at("target").is_null());
		CHECK(slot(slots, 3).at("target").is_null());
	};
	const ObjectId added = run(client, "track.import", {{"path", file}}).at("tracks").at(0).get<ObjectId>();
	const Json tracks = run(client, "project.get").at("tracks");
	const auto found =
		std::find_if(tracks.begin(), tracks.end(), [added](const Json& t) { return t.at("id") == added; });
	REQUIRE(found != tracks.end());
	checkImported({added, found->at("channel").get<ObjectId>()});

	// Onto an existing track with its settings, the track takes the copy's assignments as it takes its inserts.
	const TestTrack target = addTrack(client, "audio");
	insert(target.channel);
	assign(client, target.track, 3, {{"type", "pan"}});
	const Json source = run(client, "track.importSources", {{"path", file}}).at("tracks").at(0).at("id");
	run(client, "track.import",
		{{"path", file}, {"tracks", {source}}, {"events", false}, {"automation", false},
			{"destinations", {{{"source", source}, {"track", target.track}}}}});
	checkImported(target);
}

TEST_CASE("a new track that plays an instrument gets its default quick controls (p. 1007)", "[unit]")
{
	Engine engine;
	Client client(engine);
	// An instrument track with the test synth: its 3 parameters, the other slots empty.
	const Json synth = run(client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const auto synthTrack = synth.at("track").at("id").get<ObjectId>();
	const Json slots = list(client, synthTrack);
	CHECK(slot(slots, 0).at("target") == Json{{"type", "instrument"}, {"parameter", processors::TestSynth::Level}});
	CHECK(slot(slots, 1).at("name") == "Attack");
	CHECK(slot(slots, 2).at("name") == "Release");
	CHECK(slot(slots, 3).at("target").is_null());
	CHECK(synth.at("track").at("quickControls").at(0) ==
		Json{{"type", "instrument"}, {"parameter", processors::TestSynth::Level}});

	// A MIDI track playing it gets the synth's parameters on the synth's track (p. 1008).
	const Json midi =
		run(client, "track.add", {{"type", "midi"}, {"output", synth.at("channel").at("id")}}).at("track");
	CHECK(slot(list(client, midi.at("id").get<ObjectId>()), 1).at("target") ==
		Json{{"type", "instrument"}, {"parameter", processors::TestSynth::Attack}, {"track", synthTrack}});

	// The sampler's sound parameters and the drum machine's global ones fill all 8 slots.
	const Json sampler = list(client, run(client, "sampler.create").at("track").at("id").get<ObjectId>());
	CHECK(slot(sampler, 0).at("name") == "Coarse");
	CHECK(slot(sampler, 7).at("name") == "Release");
	const Json drums = list(client, run(client, "drum.create").at("track").at("id").get<ObjectId>());
	CHECK(slot(drums, 0).at("name") == "Level");
	CHECK(slot(drums, 7).at("name") == "Reverb level");

	// A rack instrument's return track gets the synth's defaults, its MIDI track them on the return track (p. 1007).
	const Json rack = run(client, "instrument.createRack", {{"instrument", "testSynth"}});
	const auto rackTrack = rack.at("track").at("id").get<ObjectId>();
	CHECK(slot(list(client, rackTrack), 0).at("target") ==
		Json{{"type", "instrument"}, {"parameter", processors::TestSynth::Level}});
	CHECK(slot(list(client, rackTrack), 3).at("target").is_null());
	const Json rackMidi = list(client, rack.at("midiTrack").get<ObjectId>());
	CHECK(slot(rackMidi, 2).at("target") ==
		Json{{"type", "instrument"}, {"parameter", processors::TestSynth::Release}, {"track", rackTrack}});
	CHECK(slot(rackMidi, 3).at("target").is_null());

	// A track that plays no instrument gets none, nor does one whose instrument is loaded later.
	for (const char* type : {"audio", "midi", "instrument"})
		for (const Json& each : list(client, addTrack(client, type).track))
			CHECK(each.at("target").is_null());
}

TEST_CASE("quickControl.loadDefaults gets the default quick controls back in one undo step (p. 1010)", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client other(engine);
	const TestTrack synth = addSynth(client); // the instrument loaded later: no defaults yet
	assign(client, synth.track, 4, {{"type", "volume"}});
	const Json loaded = run(client, "quickControl.loadDefaults", {{"track", synth.track}}).at("quickControls");
	CHECK(slot(loaded, 0).at("name") == "Level");
	CHECK(slot(loaded, 2).at("name") == "Release");
	CHECK(slot(loaded, 4).at("target").is_null());
	bool announced = false;
	while (const auto message = other.poll())
		if (const auto* event = std::get_if<Event>(&*message))
			announced =
				announced || (event->name == "track.changed" && event->data.at("track").at("id") == synth.track);
	CHECK(announced);
	run(client, "history.undo");
	const Json undone = list(client, synth.track);
	CHECK(slot(undone, 0).at("target").is_null());
	CHECK(slot(undone, 4).at("target") == Json{{"type", "volume"}});

	// A MIDI track routed to the synth afterwards gets them too, on the synth's track.
	const TestTrack midi = addTrack(client, "midi");
	run(client, "channel.set", {{"channel", midi.channel}, {"output", synth.channel}});
	run(client, "quickControl.loadDefaults", {{"track", midi.track}});
	CHECK(slot(list(client, midi.track), 0).at("target") ==
		Json{{"type", "instrument"}, {"parameter", processors::TestSynth::Level}, {"track", synth.track}});

	const TestTrack audio = addTrack(client, "audio");
	CHECK_THAT(reject(client, "quickControl.loadDefaults", {{"track", audio.track}}),
		ContainsSubstring("plays no instrument"));
	CHECK_THAT(reject(client, "quickControl.loadDefaults", {{"track", 9999}}), ContainsSubstring("9999"));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("quickControl.loadDefaults gets the defaults of a hosted effect insert's plug-in (p. 1010)", "[integration]")
{
	Engine engine;
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	registerTestEffect(engine, "gain");
	registerTestEffect(engine, "paramstress");
	Client client(engine);
	Client other(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	const gnubase::test::TempDir dir;

	const TestTrack audio = addTrack(client, "audio");
	assign(client, audio.track, 5, {{"type", "volume"}});
	const ObjectId gainSlot = run(client, "plugin.insert", {{"channel", audio.channel}, {"plugin", "test:gain"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, gainSlot);
	REQUIRE(until([&] { return !parameterNamed(client, audio.channel, "Gain").is_null(); }));

	// Inserting the plug-in keeps existing assignments; loadDefaults then replaces all 8 slots, as for a built-in
	// instrument.
	CHECK(slot(list(client, audio.track), 5).at("target") == Json{{"type", "volume"}});
	while (other.poll())
	{
	}
	const Json gainTarget = {{"type", "plugin"}, {"slot", gainSlot}, {"parameter", 1}};
	const Json loaded = run(client, "quickControl.loadDefaults", {{"track", audio.track}}).at("quickControls");
	CHECK(slot(loaded, 0).at("target") == gainTarget);
	CHECK(slot(loaded, 0).at("name") == "Gain");
	CHECK(slot(loaded, 1).at("target").is_null());
	CHECK(slot(loaded, 5).at("target").is_null());
	bool announced = false;
	while (const auto message = other.poll())
		if (const auto* event = std::get_if<Event>(&*message))
			announced =
				announced || (event->name == "track.changed" && event->data.at("track").at("id") == audio.track);
	CHECK(announced);

	// One undo step takes the replacement back; redo brings the defaults back; they are saved with the project.
	run(client, "history.undo");
	CHECK(slot(list(client, audio.track), 0).at("target").is_null());
	CHECK(slot(list(client, audio.track), 5).at("target") == Json{{"type", "volume"}});
	run(client, "history.redo");
	CHECK(slot(list(client, audio.track), 0).at("target") == gainTarget);
	const std::string file = (dir.path() / "hosteddefaults.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	gnubase::test::waitForPlugin(client, gainSlot);
	REQUIRE(until([&] { return !parameterNamed(client, audio.channel, "Gain").is_null(); }));
	const Json reloaded = list(client, audio.track);
	CHECK(slot(reloaded, 0).at("target") == gainTarget);
	CHECK(slot(reloaded, 0).at("name") == "Gain");
	CHECK(slot(reloaded, 1).at("target").is_null());

	// A plug-in with more than 8 parameters fills the 8 slots with its first 8 in its reported order.
	const TestTrack more = addTrack(client, "audio");
	const ObjectId stressSlot =
		run(client, "plugin.insert", {{"channel", more.channel}, {"plugin", "test:paramstress"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	gnubase::test::waitForPlugin(client, stressSlot);
	REQUIRE(until([&] { return !parameterNamed(client, more.channel, "Parameter 1").is_null(); }));
	const Json many = run(client, "quickControl.loadDefaults", {{"track", more.track}}).at("quickControls");
	CHECK(slot(many, 0).at("name") == "Emit automation");
	for (int index = 1; index < 8; ++index)
	{
		CHECK(slot(many, index).at("name") == "Parameter " + std::to_string(index));
		CHECK(slot(many, index).at("target") ==
			Json{{"type", "plugin"}, {"slot", stressSlot}, {"parameter", 100 + ((index - 1) * 7)}});
	}

	// Only the first hosted insert, in slot order, that has such parameters supplies the defaults.
	const TestTrack two = addTrack(client, "audio");
	const ObjectId firstSlot = run(client, "plugin.insert", {{"channel", two.channel}, {"plugin", "test:gain"}})
								   .at("slot")
								   .at("id")
								   .get<ObjectId>();
	const ObjectId secondSlot = run(client, "plugin.insert", {{"channel", two.channel}, {"plugin", "test:paramstress"}})
									.at("slot")
									.at("id")
									.get<ObjectId>();
	gnubase::test::waitForPlugin(client, firstSlot);
	gnubase::test::waitForPlugin(client, secondSlot);
	REQUIRE(until([&] { return !parameterNamed(client, two.channel, "Gain").is_null(); }));
	REQUIRE(until([&] { return !parameterNamed(client, two.channel, "Parameter 1").is_null(); }));
	const Json first = run(client, "quickControl.loadDefaults", {{"track", two.track}}).at("quickControls");
	CHECK(slot(first, 0).at("target") == Json{{"type", "plugin"}, {"slot", firstSlot}, {"parameter", 1}});
	for (int index = 1; index < 8; ++index)
		CHECK(slot(first, index).at("target").is_null());

	// The instrument a track plays decides first: a hosted instrument gives its remote controls page's parameters,
	// whatever hosted effects the track has.
	registerTestEffect(engine, "synth", "instrument");
	const TestTrack synth = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", synth.channel}, {"instrument", "test:synth"}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	REQUIRE(until([&] { return !parameterNamed(client, synth.channel, "Volume").is_null(); }));
	const ObjectId insertSlot = run(client, "plugin.insert", {{"channel", synth.channel}, {"plugin", "test:gain"}})
									.at("slot")
									.at("id")
									.get<ObjectId>();
	gnubase::test::waitForPlugin(client, insertSlot);
	REQUIRE(until([&] { return !parameterNamed(client, synth.channel, "Gain").is_null(); }));
	assign(client, synth.track, 5, {{"type", "volume"}});
	const Json played = run(client, "quickControl.loadDefaults", {{"track", synth.track}}).at("quickControls");
	CHECK(slot(played, 0).at("name") == "Volume");
	CHECK(slot(played, 0).at("target") == Json{{"type", "instrument"}, {"parameter", 1}});
	CHECK(slot(played, 1).at("name") == "Release");
	CHECK(slot(played, 2).at("target").is_null());
	CHECK(slot(played, 5).at("target").is_null());
}

TEST_CASE(
	"a hosted instrument's global quick controls come from its remote controls page or its parameters", "[integration]")
{
	Engine engine;
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	registerTestEffect(engine, "remotepage", "instrument");
	registerTestEffect(engine, "noremote", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	const auto hostedTarget = [](uint32_t parameter) { return Json{{"type", "instrument"}, {"parameter", parameter}}; };
	const auto loadInstrument = [&](const TestTrack& track, const char* plugin, const char* parameter)
	{
		run(client, "channel.set", {{"channel", track.channel}, {"instrument", plugin}});
		run(client, "audio.updatePlugins");
		engine.pluginHosts().run([] {}).get();
		run(client, "audio.updatePlugins");
		REQUIRE(until([&] { return !parameterNamed(client, track.channel, parameter).is_null(); }));
	};

	// The plugin's page puts Gamma and Alpha in slots 0 and 2, with slot 1 empty and Beta left out.
	const TestTrack page = addTrack(client, "instrument");
	loadInstrument(page, "test:remotepage", "Gamma");
	Json slots = globalList(client, page.track);
	CHECK(slot(slots, 0).at("name") == "Gamma");
	CHECK(slot(slots, 0).at("target") == hostedTarget(3));
	CHECK(slot(slots, 0).at("value") == 0.75);
	CHECK(slot(slots, 1).at("target").is_null());
	CHECK_FALSE(slot(slots, 1).contains("name"));
	CHECK(slot(slots, 2).at("name") == "Alpha");
	CHECK(slot(slots, 2).at("target") == hostedTarget(1));
	for (int index = 3; index < 8; ++index)
		CHECK(slot(slots, index).at("target").is_null());

	// Values change through parameter.set, as for a built-in instrument.
	run(client, "parameter.set", {{"channel", page.channel}, {"target", hostedTarget(3)}, {"value", 0.5}});
	CHECK(slot(globalList(client, page.track), 0).at("value") == 0.5);

	// A plugin without the extension falls back to its first 8 automatable parameters in reported order.
	const TestTrack plain = addTrack(client, "instrument");
	loadInstrument(plain, "test:noremote", "Alpha");
	slots = globalList(client, plain.track);
	CHECK(slot(slots, 0).at("name") == "Alpha");
	CHECK(slot(slots, 0).at("target") == hostedTarget(1));
	CHECK(slot(slots, 1).at("name") == "Beta");
	CHECK(slot(slots, 1).at("target") == hostedTarget(2));
	CHECK(slot(slots, 2).at("name") == "Gamma");
	CHECK(slot(slots, 2).at("target") == hostedTarget(3));
	for (int index = 3; index < 8; ++index)
		CHECK(slot(slots, index).at("target").is_null());

	// A MIDI track routed to the hosted instrument gets its defaults, on that track.
	const TestTrack midi = addTrack(client, "midi");
	run(client, "channel.set", {{"channel", midi.channel}, {"output", page.channel}});
	const Json loaded = run(client, "quickControl.loadDefaults", {{"track", midi.track}}).at("quickControls");
	CHECK(slot(loaded, 0).at("name") == "Gamma");
	CHECK(slot(loaded, 0).at("target") == Json{{"type", "instrument"}, {"parameter", 3}, {"track", page.track}});
	CHECK(slot(loaded, 1).at("target").is_null());
	CHECK(slot(loaded, 2).at("name") == "Alpha");
	CHECK(slot(loaded, 2).at("target") == Json{{"type", "instrument"}, {"parameter", 1}, {"track", page.track}});
}

TEST_CASE("new tracks playing a hosted instrument get its default quick controls", "[integration]")
{
	Engine engine;
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	registerTestEffect(engine, "remotepage", "instrument");
	registerTestEffect(engine, "noremote", "instrument");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});

	// A new instrument track gets the remote controls page once the plugin reports its parameters.
	const Json added = run(client, "track.add", {{"type", "instrument"}, {"instrument", "test:remotepage"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	REQUIRE(until([&] { return !parameterNamed(client, channel, "Gamma").is_null(); }));
	REQUIRE(until([&] { return slot(list(client, track), 0).contains("name"); }));
	const Json slots = list(client, track);
	CHECK(slot(slots, 0).at("name") == "Gamma");
	CHECK(slot(slots, 0).at("target") == Json{{"type", "instrument"}, {"parameter", 3}});
	CHECK(slot(slots, 1).at("target").is_null());
	CHECK(slot(slots, 2).at("name") == "Alpha");
	CHECK(slot(slots, 2).at("target") == Json{{"type", "instrument"}, {"parameter", 1}});
	for (int index = 3; index < 8; ++index)
		CHECK(slot(slots, index).at("target").is_null());

	// A rack return and the MIDI track it creates get them too; the MIDI track's targets name the return track.
	const Json rack = run(client, "instrument.createRack", {{"instrument", "test:noremote"}});
	const ObjectId rackTrack = rack.at("track").at("id").get<ObjectId>();
	const ObjectId rackChannel = rack.at("channel").at("id").get<ObjectId>();
	const ObjectId midiTrack = rack.at("midiTrack").get<ObjectId>();
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	REQUIRE(until([&] { return !parameterNamed(client, rackChannel, "Alpha").is_null(); }));
	REQUIRE(until(
		[&]
		{
			return slot(list(client, rackTrack), 0).contains("name") &&
				slot(list(client, midiTrack), 0).contains("name");
		}));
	const Json rackSlots = list(client, rackTrack);
	CHECK(slot(rackSlots, 0).at("name") == "Alpha");
	CHECK(slot(rackSlots, 0).at("target") == Json{{"type", "instrument"}, {"parameter", 1}});
	CHECK(slot(rackSlots, 2).at("name") == "Gamma");
	const Json midiSlots = list(client, midiTrack);
	CHECK(slot(midiSlots, 0).at("target") == Json{{"type", "instrument"}, {"parameter", 1}, {"track", rackTrack}});
	CHECK(slot(midiSlots, 2).at("target") == Json{{"type", "instrument"}, {"parameter", 3}, {"track", rackTrack}});

	// An instrument loaded later assigns nothing, as for a built-in one.
	const TestTrack late = addTrack(client, "instrument");
	run(client, "channel.set", {{"channel", late.channel}, {"instrument", "test:noremote"}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	REQUIRE(until([&] { return !parameterNamed(client, late.channel, "Alpha").is_null(); }));
	for (const Json& each : list(client, late.track))
		CHECK(each.at("target").is_null());
}
#endif

// Global (VST) quick controls (#195, reference manual pp. 243-244, 1089-1090): the instrument's own up to 8 default
// quick controls, which the rack shows for each loaded instrument. The user doesn't assign them, and they aren't saved
// with the project: a built-in instrument keeps the defaults the registry gives, and values change through
// parameter.set.

namespace
{
	Json instrumentTarget(uint32_t parameter)
	{
		return {{"type", "instrument"}, {"parameter", parameter}};
	}
}

TEST_CASE("quickControl.globalList lists the instrument's default global quick controls", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack synth = addSynth(client);
	const Json slots = globalList(client, synth.track);
	REQUIRE(slots.size() == 8);
	CHECK(slot(slots, 0).at("slot") == 0);
	CHECK(slot(slots, 0).at("target") == instrumentTarget(processors::TestSynth::Level));
	CHECK(slot(slots, 0).at("name") == "Level");
	CHECK(slot(slots, 0).at("value") == 0.25);
	CHECK(slot(slots, 2).at("name") == "Release");
	CHECK(slot(slots, 3).at("target").is_null());
	CHECK_FALSE(slot(slots, 3).contains("name"));

	// They are the instrument's, not a track's: assigning the track's own quick controls leaves them alone, and they
	// aren't saved with the project.
	assign(client, synth.track, 0, Json{{"type", "volume"}});
	CHECK(slot(globalList(client, synth.track), 0).at("name") == "Level");
	const Json tracks = run(client, "project.get").at("tracks");
	const auto found =
		std::find_if(tracks.begin(), tracks.end(), [id = synth.track](const Json& t) { return t.at("id") == id; });
	REQUIRE(found != tracks.end());
	CHECK_FALSE(found->contains("globalQuickControls"));

	// A new track that plays its instrument gets the same defaults, as does a sampler and a rack return.
	const Json added = run(client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	CHECK(slot(globalList(client, added.at("track").at("id").get<ObjectId>()), 0).at("name") == "Level");
	const ObjectId sampler = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	CHECK(slot(globalList(client, sampler), 0).at("name") == "Coarse");
	CHECK(slot(globalList(client, sampler), 7).at("name") == "Release");
	const ObjectId rack =
		run(client, "instrument.createRack", {{"instrument", "testSynth"}}).at("track").at("id").get<ObjectId>();
	CHECK(slot(globalList(client, rack), 0).at("name") == "Level");

	// Global quick controls belong to the instrument, not to a MIDI track that plays it, and a track without one has
	// none.
	const TestTrack midi = addTrack(client, "midi");
	run(client, "channel.set", {{"channel", midi.channel}, {"output", synth.channel}});
	CHECK_THAT(
		reject(client, "quickControl.globalList", {{"track", midi.track}}), ContainsSubstring("plays no instrument"));
	CHECK_THAT(reject(client, "quickControl.globalList", {{"track", addTrack(client, "audio").track}}),
		ContainsSubstring("plays no instrument"));
	CHECK_THAT(reject(client, "quickControl.globalList", {{"track", 9999}}), ContainsSubstring("9999"));

	// There is nothing to assign: the user's commands for that are gone.
	CHECK_THAT(reject(client, "quickControl.globalAssign",
				   {{"track", synth.track}, {"slot", 0}, {"target", instrumentTarget(processors::TestSynth::Attack)}}),
		ContainsSubstring("unknown command"));
	CHECK_THAT(reject(client, "quickControl.globalSet", {{"track", synth.track}, {"slot", 0}, {"value", 1.0}}),
		ContainsSubstring("unknown command"));
	CHECK_THAT(
		reject(client, "quickControl.globalClear", {{"track", synth.track}}), ContainsSubstring("unknown command"));
	CHECK_THAT(reject(client, "quickControl.globalLoadDefaults", {{"track", synth.track}}),
		ContainsSubstring("unknown command"));
}

TEST_CASE("global quick controls follow the track's instrument, and parameter.set changes their values", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack synth = addSynth(client);

	// The slot's parameter changes through the existing parameter path, in one undo step, and the slot shows it.
	run(client, "parameter.set",
		{{"channel", synth.channel}, {"target", instrumentTarget(processors::TestSynth::Level)}, {"value", 1.0}});
	CHECK(slot(globalList(client, synth.track), 0).at("value") == 1.0);
	run(client, "history.undo");
	CHECK(slot(globalList(client, synth.track), 0).at("value") == 0.25);

	// Another instrument's defaults come with it.
	run(client, "channel.set", {{"channel", synth.channel}, {"instrument", "drumMachine"}});
	const Json drums = globalList(client, synth.track);
	CHECK(slot(drums, 0).at("name") == "Level");
	CHECK(slot(drums, 1).at("name") == "Delay time");
	CHECK(slot(drums, 7).at("name") == "Reverb level");
}

TEST_CASE("global quick controls are not saved with the project", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack synth = addSynth(client);

	const Json saved = run(client, "project.get");
	for (const Json& track : saved.at("tracks"))
		CHECK_FALSE(track.contains("globalQuickControls"));
	const Project loaded = projectFromJson(saved);
	CHECK(toJson(loaded) == saved);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "globalquickcontrols.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(slot(globalList(client, synth.track), 0).at("name") == "Level");
}

TEST_CASE("quickControl.remote saves a remote control setup globally, learns controls and focuses a track", "[unit]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const TestTrack track = addTrack(client, "audio");
		assign(client, track.track, 0, Json{{"type", "volume"}});

		// Defaults: no input, no pick-up, 8 empty controls, no learn slot and no focused track.
		const Json initial = run(client, "quickControl.remote");
		CHECK(initial.at("input") == "");
		CHECK(initial.at("pickup") == false);
		CHECK(initial.at("controls").size() == g_maxQuickControls);
		for (const Json& each : initial.at("controls"))
			CHECK(each.is_null());
		CHECK(initial.at("learn").is_null());
		CHECK(initial.at("track").is_null());

		// The configuration is saved globally with the user settings folder.
		const Json controls = Json::array({Json{{"channel", 0}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr,
			nullptr, nullptr, Json{{"channel", 15}, {"controller", 64}}});
		const Json saved = run(
			client, "quickControl.setRemote", {{"input", "dummy/in/Keys"}, {"pickup", true}, {"controls", controls}});
		CHECK(saved.at("input") == "dummy/in/Keys");
		CHECK(saved.at("pickup") == true);
		CHECK(saved.at("controls") == controls);
		// Refusals: wrong controller or channel, wrong number of slots.
		CHECK(!client
				.call("quickControl.setRemote",
					{{"controls",
						Json::array({Json{{"channel", 0}, {"controller", 128}}, nullptr, nullptr, nullptr, nullptr,
							nullptr, nullptr, nullptr})}})
				.ok());
		CHECK(!client
				.call("quickControl.setRemote",
					{{"controls",
						Json::array({Json{{"channel", 16}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr,
							nullptr, nullptr, nullptr})}})
				.ok());
		CHECK(!client.call("quickControl.setRemote", {{"controls", Json::array({nullptr})}}).ok());

		// Focus is session state, not saved; an unknown track is refused.
		CHECK(run(client, "quickControl.remoteFocus", {{"track", track.track}}).at("track") == track.track);
		CHECK(run(client, "quickControl.remoteFocus", {{"track", nullptr}}).at("track").is_null());
		CHECK_THAT(reject(client, "quickControl.remoteFocus", {{"track", 9999}}), ContainsSubstring("9999"));

		// Learn binds the next control change on the chosen slot, keeps learn on it, and moving the same control to
		// another slot leaves the former slot empty.
		run(client, "quickControl.learnRemote", {{"slot", 0}});
		CHECK(run(client, "quickControl.remote").at("learn") == 0);
		Client listener(engine);
		run(client, "quickControl.remoteInput", {{"events", {{{"channel", 2}, {"controller", 20}, {"value", 100}}}}});
		Json remote = run(client, "quickControl.remote");
		CHECK(remote.at("controls")[0] == Json{{"channel", 2}, {"controller", 20}});
		CHECK(remote.at("learn") == 0);
		// The event announced it.
		bool announced = false;
		while (const auto message = listener.poll())
			if (const auto* event = std::get_if<Event>(&*message);
				event != nullptr && event->name == "quickControl.remoteChanged")
			{
				announced = true;
				CHECK(event->data.at("controls")[0] == Json{{"channel", 2}, {"controller", 20}});
			}
		CHECK(announced);
		run(client, "quickControl.learnRemote", {{"slot", 1}});
		run(client, "quickControl.remoteInput", {{"events", {{{"channel", 2}, {"controller", 20}, {"value", 100}}}}});
		remote = run(client, "quickControl.remote");
		CHECK(remote.at("controls")[0].is_null());
		CHECK(remote.at("controls")[1] == Json{{"channel", 2}, {"controller", 20}});
		run(client, "quickControl.learnRemote", Json::object());
		CHECK(run(client, "quickControl.remote").at("learn").is_null());
		CHECK_THAT(reject(client, "quickControl.learnRemote", {{"slot", 8}}), ContainsSubstring("slot"));
	}

	// A new engine with the same settings folder has the configuration back.
	Engine again(gnubase::audio::makeBackends(), dir.path());
	Client client(again);
	const Json restored = run(client, "quickControl.remote");
	CHECK(restored.at("input") == "dummy/in/Keys");
	CHECK(restored.at("pickup") == true);
	CHECK(restored.at("controls")[0].is_null());
	CHECK(restored.at("controls")[1] == Json{{"channel", 2}, {"controller", 20}});
	CHECK(restored.at("controls")[7] == Json{{"channel", 15}, {"controller", 64}});
	CHECK(restored.at("learn").is_null());
	CHECK(restored.at("track").is_null());
}

TEST_CASE(
	"remote control changes the focused track's quick control, with pick-up mode and one undo step", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "midi.ports");
	const auto keys = backend.openOutput("Keys");
	const auto send = [&](uint8_t channel, uint8_t controller, uint8_t value)
	{
		gnubase::audio::MidiMessage message;
		message.size = 3;
		message.bytes = {static_cast<uint8_t>(0xB0 | channel), controller, value};
		keys->send(message, gnubase::hostTime() - 1000000000);
		run(client, "audio.render", {{"frames", 64}});
	};
	const auto panOf = [&](ObjectId track)
	{
		const Json listed = run(client, "quickControl.list", {{"track", track}}).at("quickControls");
		for (const Json& each : listed)
			if (each.value("name", std::string()) == "Pan")
				return each.at("value").get<double>();
		return 100.0;
	};

	const TestTrack first = addTrack(client, "audio");
	const TestTrack second = addTrack(client, "audio");
	assign(client, first.track, 0, Json{{"type", "pan"}});
	assign(client, second.track, 0, Json{{"type", "pan"}});
	run(client, "quickControl.setRemote",
		{{"input", "dummy/in/Keys"},
			{"controls",
				Json::array({Json{{"channel", 0}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr, nullptr,
					nullptr, nullptr})}});
	run(client, "quickControl.remoteFocus", {{"track", first.track}});

	// CC 7 on channel 0 changes the focused track's pan, not the other track's; another controller or channel does
	// nothing.
	send(0, 7, 0);
	CHECK(panOf(first.track) == -1.0);
	CHECK(panOf(second.track) == 0.0);
	send(0, 8, 127);
	send(1, 7, 127);
	CHECK(panOf(first.track) == -1.0);

	// All events of one remoteInput call are one undo step.
	const size_t before = run(client, "history.get").at("position").get<size_t>();
	run(client, "quickControl.remoteInput",
		{{"time", 0.0}, // long before what audio.render gave it: another movement
			{"events",
				{{{"channel", 0}, {"controller", 7}, {"value", 64}},
					{{"channel", 0}, {"controller", 7}, {"value", 127}}}}});
	CHECK(panOf(first.track) == 1.0);
	CHECK(run(client, "history.get").at("position").get<size_t>() == before + 1);
	run(client, "history.undo");
	CHECK(panOf(first.track) == -1.0);

	// The focused track follows remoteFocus.
	run(client, "quickControl.remoteFocus", {{"track", second.track}});
	send(0, 7, 64);
	CHECK(panOf(first.track) == -1.0);
	CHECK_THAT(panOf(second.track), Catch::Matchers::WithinAbs(((64.0 / 127.0) * 2.0) - 1.0, 1e-9));
	run(client, "quickControl.remoteFocus", {{"track", nullptr}});
	send(0, 7, 0);
	CHECK_THAT(panOf(second.track), Catch::Matchers::WithinAbs(((64.0 / 127.0) * 2.0) - 1.0, 1e-9));

	// Pick-up mode: a hardware value that isn't at the parameter's value yet leaves it alone until the control
	// reaches it.
	run(client, "quickControl.setRemote", {{"pickup", true}});
	run(client, "quickControl.remoteFocus", {{"track", first.track}});
	run(client, "parameter.set", {{"channel", first.channel}, {"target", {{"type", "pan"}}}, {"value", 0.5}});
	send(0, 7, 10);
	CHECK(panOf(first.track) == 0.5);
	send(0, 7, 95); // where 0.5 lies on the 0 to 127 range
	CHECK_THAT(panOf(first.track), Catch::Matchers::WithinAbs(-1.0 + ((95.0 / 127.0) * 2.0), 1e-9));
	// A parameter changed elsewhere disarms it again.
	run(client, "parameter.set", {{"channel", first.channel}, {"target", {{"type", "pan"}}}, {"value", -0.5}});
	send(0, 7, 100);
	CHECK(panOf(first.track) == -0.5);
	send(0, 7, 32); // where -0.5 lies
	CHECK_THAT(panOf(first.track), Catch::Matchers::WithinAbs(-1.0 + ((32.0 / 127.0) * 2.0), 1e-9));
}

TEST_CASE("one movement of the quick controls' remote control is one undo step", "[unit]")
{
	const bool global = GENERATE(false, true);
	INFO((global ? "global quick controls" : "track quick controls"));
	const std::string input = global ? "quickControl.globalRemoteInput" : "quickControl.remoteInput";
	Engine engine;
	Client client(engine);
	const TestTrack synth = addSynth(client);
	if (!global)
		for (const int each : {0, 1})
			assign(client, synth.track, each, {{"type", "instrument"}, {"parameter", each}});
	const auto values = [&]
	{
		const Json slots = global ? globalList(client, synth.track) : list(client, synth.track);
		return Json::array({slot(slots, 0).at("value"), slot(slots, 1).at("value")});
	};
	run(client, global ? "quickControl.setGlobalRemote" : "quickControl.setRemote",
		{{"controls",
			Json::array({Json{{"channel", 0}, {"controller", 7}}, Json{{"channel", 0}, {"controller", 8}}, nullptr,
				nullptr, nullptr, nullptr, nullptr, nullptr})}});
	run(client, global ? "quickControl.globalRemoteFocus" : "quickControl.remoteFocus", {{"track", synth.track}});
	const auto send = [&](double time, int controller, int value)
	{
		run(client, input,
			{{"time", time}, {"events", {{{"channel", 0}, {"controller", controller}, {"value", value}}}}});
	};
	const auto position = [&] { return run(client, "history.get").at("position").get<size_t>(); };
	const size_t before = position();
	const Json original = values();

	// Two controls that move at once, over many calls: one step, and one undo restores both.
	for (int step = 0; step <= 60; ++step)
		send(1000.0 + (step * 5.0), 7 + (step % 2), 40 + step);
	const Json moved = values();
	CHECK(moved != original);
	CHECK(position() == before + 1);
	run(client, "history.undo");
	CHECK(values() == original);
	run(client, "history.redo");
	CHECK(values() == moved);

	// After a pause the next movement is a step of its own, however long it takes in all.
	for (int step = 0; step < 10; ++step)
		send(5000.0 + (step * 400.0), 7, 10 + step);
	CHECK(position() == before + 2);

	// So is what follows another edit, without a pause.
	run(client, "track.set", {{"track", synth.track}, {"name", "Lead"}});
	send(8605.0, 7, 90);
	send(8610.0, 7, 91);
	CHECK(position() == before + 4);
	run(client, "history.undo", {{"steps", 3}});
	CHECK(values() == moved);

	// A control that no slot has neither changes the project nor keeps a movement going.
	const Json revision = run(client, "project.revision");
	send(20000.0, 100, 1);
	CHECK(run(client, "project.revision") == revision);
}

TEST_CASE("pick-up of the quick controls' remote control waits for what the automation plays", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const TestTrack track = addTrack(client, "audio");
	assign(client, track.track, 0, Json{{"type", "pan"}});
	run(client, "quickControl.setRemote",
		{{"pickup", true},
			{"controls",
				Json::array({Json{{"channel", 0}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr, nullptr,
					nullptr, nullptr})}});
	run(client, "quickControl.remoteFocus", {{"track", track.track}});
	const Json lane =
		run(client, "automationLane.add", {{"track", track.track}, {"target", {{"type", "pan"}}}}).at("lane");
	run(client, "automationPoint.add",
		{{"lane", lane.at("id")}, {"points", {{{"position", 0}, {"value", 0.5}, {"shape", "step"}}}}});
	const auto move = [&](const std::vector<int>& values)
	{
		Json events = Json::array();
		for (const int value : values)
			events.push_back({{"channel", 0}, {"controller", 7}, {"value", value}});
		run(client, "quickControl.remoteInput", {{"events", events}});
		return run(client, "parameter.get", {{"channel", track.channel}, {"target", {{"type", "pan"}}}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	// The played value is at 95 of 127, the static one at 64.
	CHECK(move({0, 90}) == 0.0);
	CHECK(std::abs(move({97, 98, 100}) - ((100.0 / 127.0 * 2.0) - 1.0)) < 1e-9);
}

TEST_CASE("quickControl.remoteInput ignores events from a port other than the remote control input", "[unit]")
{
	Engine engine;
	Client client(engine);
	const TestTrack track = addTrack(client, "audio");
	assign(client, track.track, 0, Json{{"type", "pan"}});
	run(client, "quickControl.setRemote",
		{{"input", "dummy/in/Keys"},
			{"controls",
				Json::array({Json{{"channel", 0}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr, nullptr,
					nullptr, nullptr})}});
	run(client, "quickControl.remoteFocus", {{"track", track.track}});
	const auto panOf = [&client, id = track.track]
	{
		const Json listed = run(client, "quickControl.list", {{"track", id}}).at("quickControls");
		for (const Json& each : listed)
			if (each.value("name", std::string()) == "Pan")
				return each.at("value").get<double>();
		return 100.0;
	};
	const uint64_t keys = chordPadPortHash("dummy/in/Keys");
	const uint64_t other = chordPadPortHash("dummy/in/Other");

	// An event from another port is dropped, and the current port's event applies.
	run(client, "quickControl.remoteInput",
		{{"events", {{{"channel", 0}, {"controller", 7}, {"value", 127}, {"port", other}}}}});
	CHECK(panOf() == 0.0);
	run(client, "quickControl.remoteInput",
		{{"events", {{{"channel", 0}, {"controller", 7}, {"value", 127}, {"port", keys}}}}});
	CHECK(panOf() == 1.0);

	// Changing the input drops leftover events tagged with the former input.
	run(client, "quickControl.setRemote", {{"input", "dummy/in/Other"}});
	run(client, "quickControl.remoteInput",
		{{"events", {{{"channel", 0}, {"controller", 7}, {"value", 0}, {"port", keys}}}}});
	CHECK(panOf() == 1.0);
	run(client, "quickControl.remoteInput",
		{{"events", {{{"channel", 0}, {"controller", 7}, {"value", 0}, {"port", other}}}}});
	CHECK(panOf() == -1.0);

	// Untagged events, as other clients send them, still apply.
	run(client, "quickControl.remoteInput", {{"events", {{{"channel", 0}, {"controller", 7}, {"value", 64}}}}});
	CHECK_THAT(panOf(), Catch::Matchers::WithinAbs(((64.0 / 127.0) * 2.0) - 1.0, 1e-9));
}

TEST_CASE(
	"changing the remote control input while the device runs drops queued events from the old port", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Old");
	backend.addLoopback("New");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "midi.ports");
	const auto oldPort = backend.openOutput("Old");
	const auto newPort = backend.openOutput("New");
	const auto send = [](gnubase::midi::Output& port, uint8_t controller, uint8_t value)
	{
		gnubase::audio::MidiMessage message;
		message.size = 3;
		message.bytes = {0xB0, controller, value};
		port.send(message, gnubase::hostTime() - 1000000000);
	};
	const TestTrack track = addTrack(client, "audio");
	assign(client, track.track, 0, Json{{"type", "pan"}});
	assign(client, track.track, 1, Json{{"type", "panLeft"}});
	run(client, "quickControl.setRemote",
		{{"input", "dummy/in/Old"},
			{"controls",
				Json::array({Json{{"channel", 0}, {"controller", 7}}, Json{{"channel", 0}, {"controller", 8}}, nullptr,
					nullptr, nullptr, nullptr, nullptr, nullptr})}});
	run(client, "quickControl.remoteFocus", {{"track", track.track}});
	const auto valueOf = [&client, id = track.track](const char* name)
	{
		const Json listed = run(client, "quickControl.list", {{"track", id}}).at("quickControls");
		for (const Json& each : listed)
			if (each.value("name", std::string()) == name)
				return each.at("value").get<double>();
		return 100.0;
	};
	CHECK(valueOf("Pan") == 0.0);
	CHECK(valueOf("Pan left") == -1.0);

	gnubase::test::HeldCueThread held(engine);
	run(client, "audio.start");
	REQUIRE(held.waitUntilHeld());
	run(client, "midi.monitor", {{"start", true}});
	const auto waitForMessage = [&client]
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (run(client, "midi.monitor").at("received").empty() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		REQUIRE(std::chrono::steady_clock::now() < deadline);
	};

	// The old port's event waits in the queue for the command thread while the cue thread is held.
	send(*oldPort, 7, 127);
	waitForMessage();
	// The remote input changes before the cue thread takes it, and the new port's event is queued after it.
	run(client, "quickControl.setRemote", {{"input", "dummy/in/New"}});
	send(*newPort, 8, 127);
	waitForMessage();
	CHECK(held.release());

	// The new port's event applies, and the old port's event is dropped rather than changing Pan.
	const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
	while (valueOf("Pan left") < 1.0 && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	REQUIRE(std::chrono::steady_clock::now() < deadline);
	CHECK(valueOf("Pan") == 0.0);
	CHECK(valueOf("Pan left") == 1.0);
	run(client, "audio.stop");
}

TEST_CASE(
	"quickControl.globalRemote saves a global quick controls remote setup globally, learns controls and focuses an "
	"instrument",
	"[unit]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const TestTrack synth = addSynth(client);
		const TestTrack audio = addTrack(client, "audio");

		// Defaults: no input, no pick-up, 8 empty controls, no learn slot and no focused track. They are separate
		// from the track quick controls' remote setup.
		const Json initial = run(client, "quickControl.globalRemote");
		CHECK(initial.at("input") == "");
		CHECK(initial.at("pickup") == false);
		CHECK(initial.at("controls").size() == g_maxQuickControls);
		for (const Json& each : initial.at("controls"))
			CHECK(each.is_null());
		CHECK(initial.at("learn").is_null());
		CHECK(initial.at("track").is_null());

		// The configuration is saved globally with the user settings folder.
		const Json controls = Json::array({Json{{"channel", 0}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr,
			nullptr, nullptr, Json{{"channel", 15}, {"controller", 64}}});
		const Json saved = run(client, "quickControl.setGlobalRemote",
			{{"input", "dummy/in/Keys"}, {"pickup", true}, {"controls", controls}});
		CHECK(saved.at("input") == "dummy/in/Keys");
		CHECK(saved.at("pickup") == true);
		CHECK(saved.at("controls") == controls);
		// The track quick controls' setup stays as it was.
		CHECK(run(client, "quickControl.remote").at("input") == "");
		// Refusals: wrong controller or channel, wrong number of slots.
		CHECK(!client
				.call("quickControl.setGlobalRemote",
					{{"controls",
						Json::array({Json{{"channel", 0}, {"controller", 128}}, nullptr, nullptr, nullptr, nullptr,
							nullptr, nullptr, nullptr})}})
				.ok());
		CHECK(!client
				.call("quickControl.setGlobalRemote",
					{{"controls",
						Json::array({Json{{"channel", 16}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr,
							nullptr, nullptr, nullptr})}})
				.ok());
		CHECK(!client.call("quickControl.setGlobalRemote", {{"controls", Json::array({nullptr})}}).ok());

		// Focus is session state, not saved; only a track that plays an instrument can be focused.
		CHECK(run(client, "quickControl.globalRemoteFocus", {{"track", synth.track}}).at("track") == synth.track);
		CHECK(run(client, "quickControl.globalRemoteFocus", {{"track", nullptr}}).at("track").is_null());
		CHECK_THAT(reject(client, "quickControl.globalRemoteFocus", {{"track", 9999}}), ContainsSubstring("9999"));
		CHECK_THAT(reject(client, "quickControl.globalRemoteFocus", {{"track", audio.track}}),
			ContainsSubstring("plays no instrument"));

		// Learn binds the next control change on the chosen slot, keeps learn on it, and moving the same control to
		// another slot leaves the former slot empty.
		run(client, "quickControl.learnGlobalRemote", {{"slot", 0}});
		CHECK(run(client, "quickControl.globalRemote").at("learn") == 0);
		Client listener(engine);
		run(client, "quickControl.globalRemoteInput",
			{{"events", {{{"channel", 2}, {"controller", 20}, {"value", 100}}}}});
		Json remote = run(client, "quickControl.globalRemote");
		CHECK(remote.at("controls")[0] == Json{{"channel", 2}, {"controller", 20}});
		CHECK(remote.at("learn") == 0);
		// The event announced it.
		bool announced = false;
		while (const auto message = listener.poll())
			if (const auto* event = std::get_if<Event>(&*message);
				event != nullptr && event->name == "quickControl.globalRemoteChanged")
			{
				announced = true;
				CHECK(event->data.at("controls")[0] == Json{{"channel", 2}, {"controller", 20}});
			}
		CHECK(announced);
		run(client, "quickControl.learnGlobalRemote", {{"slot", 1}});
		run(client, "quickControl.globalRemoteInput",
			{{"events", {{{"channel", 2}, {"controller", 20}, {"value", 100}}}}});
		remote = run(client, "quickControl.globalRemote");
		CHECK(remote.at("controls")[0].is_null());
		CHECK(remote.at("controls")[1] == Json{{"channel", 2}, {"controller", 20}});
		run(client, "quickControl.learnGlobalRemote", Json::object());
		CHECK(run(client, "quickControl.globalRemote").at("learn").is_null());
		CHECK_THAT(reject(client, "quickControl.learnGlobalRemote", {{"slot", 8}}), ContainsSubstring("slot"));
	}

	// A new engine with the same settings folder has the configuration back.
	Engine again(gnubase::audio::makeBackends(), dir.path());
	Client client(again);
	const Json restored = run(client, "quickControl.globalRemote");
	CHECK(restored.at("input") == "dummy/in/Keys");
	CHECK(restored.at("pickup") == true);
	CHECK(restored.at("controls")[0].is_null());
	CHECK(restored.at("controls")[1] == Json{{"channel", 2}, {"controller", 20}});
	CHECK(restored.at("controls")[7] == Json{{"channel", 15}, {"controller", 64}});
	CHECK(restored.at("learn").is_null());
	CHECK(restored.at("track").is_null());
}

TEST_CASE(
	"the global quick controls' remote control changes the focused instrument's slots with pick-up mode and one undo "
	"step",
	"[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "midi.ports");
	const auto keys = backend.openOutput("Keys");
	const auto send = [&](uint8_t channel, uint8_t controller, uint8_t value)
	{
		gnubase::audio::MidiMessage message;
		message.size = 3;
		message.bytes = {static_cast<uint8_t>(0xB0 | channel), controller, value};
		keys->send(message, gnubase::hostTime() - 1000000000);
		run(client, "audio.render", {{"frames", 64}});
	};
	const auto levelOf = [&](ObjectId track) { return slot(globalList(client, track), 0).at("value").get<double>(); };

	const TestTrack synth = addSynth(client);
	const TestTrack other = addSynth(client);
	run(client, "quickControl.setGlobalRemote",
		{{"input", "dummy/in/Keys"},
			{"controls",
				Json::array({Json{{"channel", 0}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr, nullptr,
					nullptr, nullptr})}});
	run(client, "quickControl.globalRemoteFocus", {{"track", synth.track}});

	// CC 7 on channel 0 changes the focused instrument's Level, not the other instrument's; another controller or
	// channel does nothing.
	send(0, 7, 0);
	CHECK(levelOf(synth.track) == 0.0);
	CHECK(levelOf(other.track) == 0.25);
	send(0, 8, 127);
	send(1, 7, 127);
	CHECK(levelOf(synth.track) == 0.0);

	// Events tagged with another port are ignored, and the current input's apply.
	const uint64_t keysPort = chordPadPortHash("dummy/in/Keys");
	const uint64_t otherPort = chordPadPortHash("dummy/in/Other");
	run(client, "quickControl.globalRemoteInput",
		{{"events", {{{"channel", 0}, {"controller", 7}, {"value", 127}, {"port", otherPort}}}}});
	CHECK(levelOf(synth.track) == 0.0);
	run(client, "quickControl.globalRemoteInput",
		{{"events", {{{"channel", 0}, {"controller", 7}, {"value", 127}, {"port", keysPort}}}}});
	CHECK(levelOf(synth.track) == 1.0);

	// All events of one remoteInput call are one undo step.
	send(0, 7, 0);
	const size_t before = run(client, "history.get").at("position").get<size_t>();
	run(client, "quickControl.globalRemoteInput",
		{{"time", 0.0}, // long before what audio.render gave it: another movement
			{"events",
				{{{"channel", 0}, {"controller", 7}, {"value", 64}},
					{{"channel", 0}, {"controller", 7}, {"value", 127}}}}});
	CHECK(levelOf(synth.track) == 1.0);
	CHECK(run(client, "history.get").at("position").get<size_t>() == before + 1);
	run(client, "history.undo");
	CHECK(levelOf(synth.track) == 0.0);

	// The focused instrument follows globalRemoteFocus.
	run(client, "quickControl.globalRemoteFocus", {{"track", other.track}});
	send(0, 7, 64);
	CHECK(levelOf(synth.track) == 0.0);
	CHECK_THAT(levelOf(other.track), Catch::Matchers::WithinAbs(64.0 / 127.0, 1e-9));
	run(client, "quickControl.globalRemoteFocus", {{"track", nullptr}});
	send(0, 7, 0);
	CHECK_THAT(levelOf(other.track), Catch::Matchers::WithinAbs(64.0 / 127.0, 1e-9));

	// Pick-up mode: a hardware value that isn't at the parameter's value yet leaves it alone until the control
	// reaches it.
	run(client, "quickControl.setGlobalRemote", {{"pickup", true}});
	run(client, "quickControl.globalRemoteFocus", {{"track", synth.track}});
	run(client, "parameter.set",
		{{"channel", synth.channel}, {"target", {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}}},
			{"value", 0.5}});
	send(0, 7, 10);
	CHECK_THAT(levelOf(synth.track), Catch::Matchers::WithinAbs(0.5, 1e-9));
	send(0, 7, 64); // where 0.5 lies on the 0 to 127 range
	CHECK_THAT(levelOf(synth.track), Catch::Matchers::WithinAbs(64.0 / 127.0, 1e-9));
	// A parameter changed elsewhere disarms it again.
	run(client, "parameter.set",
		{{"channel", synth.channel}, {"target", {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}}},
			{"value", 0.25}});
	send(0, 7, 100);
	CHECK_THAT(levelOf(synth.track), Catch::Matchers::WithinAbs(0.25, 1e-9));
	send(0, 7, 32); // where 0.25 lies
	CHECK_THAT(levelOf(synth.track), Catch::Matchers::WithinAbs(32.0 / 127.0, 1e-9));
}

TEST_CASE("a quick control remote's MIDI output shows the slots' values on the device", "[integration]")
{
	const gnubase::test::TempDir dir;
	const Json controls = Json::array({Json{{"channel", 0}, {"controller", 7}}, Json{{"channel", 1}, {"controller", 8}},
		nullptr, nullptr, nullptr, nullptr, nullptr, nullptr});
	{
		auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
		gnubase::midi::DummyBackend& backend = *dummy;
		backend.addLoopback("Lights");
		std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
		midi.push_back(std::move(dummy));
		Engine engine(gnubase::audio::makeBackends(), dir.path(), std::move(midi));
		Client client(engine);
		// Sent on the command thread before a command answers, so each is there once it has.
		std::vector<std::vector<int>> received;
		const auto lights = backend.openInput("Lights",
			[&received](const gnubase::audio::MidiMessage& message, gnubase::HostTime /*time*/)
			{ received.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size); });
		const auto sent = [&received] { return std::exchange(received, {}); };
		using Sent = std::vector<std::vector<int>>;

		const TestTrack track = addTrack(client, "audio");
		const TestTrack other = addTrack(client, "audio");
		run(client, "quickControl.assign", {{"track", track.track}, {"slot", 0}, {"target", {{"type", "pan"}}}});
		run(client, "quickControl.remoteFocus", {{"track", track.track}});
		run(client, "quickControl.setRemote", {{"controls", controls}});
		CHECK(sent().empty());
		CHECK(
			run(client, "quickControl.setRemote", {{"output", "dummy/out/Lights"}}).at("output") == "dummy/out/Lights");
		CHECK(sent() == Sent{{0xB0, 7, 64}, {0xB1, 8, 0}});

		// The value changed elsewhere, another track's slots, and what the device sent itself.
		run(client, "quickControl.set", {{"track", track.track}, {"slot", 0}, {"value", 1.0}});
		CHECK(sent() == Sent{{0xB0, 7, 127}});
		run(client, "quickControl.remoteFocus", {{"track", other.track}});
		CHECK(sent() == Sent{{0xB0, 7, 0}});
		run(client, "quickControl.remoteFocus", {{"track", track.track}});
		CHECK(sent() == Sent{{0xB0, 7, 127}});
		run(client, "quickControl.remoteInput", {{"events", {{{"channel", 0}, {"controller", 7}, {"value", 20}}}}});
		CHECK(sent().empty());
		run(client, "history.undo");
		CHECK(sent() == Sent{{0xB0, 7, 127}});

		// The global quick controls have an output of their own.
		const TestTrack synth = addSynth(client);
		run(client, "quickControl.setRemote", {{"output", ""}});
		run(client, "quickControl.setGlobalRemote", {{"controls", controls}, {"output", "dummy/out/Lights"}});
		sent();
		run(client, "quickControl.globalRemoteFocus", {{"track", synth.track}});
		CHECK(sent().front() == std::vector<int>{0xB0, 7, 32}); // the test synth's Level, 0.25
	}
	Engine again(gnubase::audio::makeBackends(), dir.path());
	Client client(again);
	CHECK(run(client, "quickControl.remote").at("output") == "");
	CHECK(run(client, "quickControl.globalRemote").at("output") == "dummy/out/Lights");
}
