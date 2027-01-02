// SPDX-License-Identifier: GPL-3.0-or-later
// Mixer snapshots (#542, docs/features/mixer-snapshots.md, reference manual pp. 444, 451-454): saving, renaming,
// updating and recalling the settings of the audio-related channels and busses.
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>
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

TEST_CASE("a mixer snapshot recalls the channels' and busses' settings in one undo step", "[unit]")
{
	Fixture f;
	const ObjectId audio = f.channel("audio");
	const ObjectId effect = f.channel("effect");
	const ObjectId vca = f.channel("vca");
	const ObjectId midi = f.channel("midi");
	const ObjectId output = f.call("project.get").at("busses").at(1).at("id").get<ObjectId>();
	REQUIRE(f.find("busses", output).at("direction") == "output");
	f.call("channel.set",
		{{"channel", audio}, {"volume", -6.0}, {"pan", -0.5}, {"speakerStates", {{"C", {{"solo", true}}}}},
			{"preFaderSlots", 1}, {"pre", {{"gain", 3.0}}},
			{"eq", {{"bands", {{{"band", 1}, {"on", true}, {"gain", 4.0}}}}}},
			{"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -10.0}}}}});
	f.call("plugin.insert", {{"channel", audio}, {"plugin", "builtin:eq"}});
	f.call("channel.set", {{"channel", vca}, {"volume", -3.0}});
	f.call("channel.set", {{"channel", midi}, {"midiVolume", 90}});
	f.call("bus.set", {{"bus", output}, {"volume", -2.0}});

	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			if (event.name == "mixer.snapshots.changed")
			{
				const std::scoped_lock lock(mutex);
				changes.push_back(event.data);
			}
		});
	const Json saved = f.call("mixer.saveSnapshot");
	CHECK(saved == Json{{"snapshot", 1}, {"name", "Snapshot 1"}, {"notes", ""}});
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 1);
		CHECK(changes.back() == Json{{"snapshots", {saved}}});
	}

	// Everything changes after the save.
	const ObjectId audioSlot = f.call("plugin.list", {{"channel", audio}}).at("slots").at(0).at("id").get<ObjectId>();
	f.call("channel.set",
		{{"channel", audio}, {"volume", 0.0}, {"pan", 0.5}, {"speakerStates", {{"C", {{"solo", false}}}}},
			{"preFaderSlots", 0}, {"pre", {{"gain", 0.0}}}, {"eq", {{"bands", {{{"band", 1}, {"gain", -4.0}}}}}},
			{"sends", {{{"send", 1}, {"level", 0.0}}}}});
	f.call("plugin.insert", {{"channel", audio}, {"plugin", "builtin:limiter"}});
	f.call("plugin.insert", {{"channel", effect}, {"plugin", "builtin:gainPan"}});
	f.call("channel.set", {{"channel", vca}, {"volume", 0.0}});
	f.call("channel.set", {{"channel", midi}, {"midiVolume", 100}});
	f.call("bus.set", {{"bus", output}, {"volume", 0.0}});

	CHECK(f.call("mixer.recallSnapshot", {{"snapshot", 1}}).at("channels").size() >= 4);
	Json channel = f.find("channels", audio);
	CHECK(channel.at("volume") == -6.0);
	CHECK(channel.at("pan") == -0.5);
	CHECK(channel.at("speakerStates").at("C").at("solo") == true);
	CHECK(channel.at("preFaderSlots") == 1);
	CHECK(channel.at("pre").at("gain") == 3.0);
	CHECK(channel.at("eq").at("bands").at(0).at("gain") == 4.0);
	CHECK(channel.at("sends").at(0).at("level") == -10.0);
	CHECK(channel.at("sends").at(0).at("destination") == effect);
	CHECK(f.plugins(audio) == std::vector<std::string>{"builtin:eq"});
	CHECK(f.plugins(effect).empty());
	CHECK(f.find("channels", vca).at("volume") == -3.0);
	CHECK(f.find("busses", output).at("volume") == -2.0);
	// MIDI channels aren't in snapshots.
	CHECK(f.find("channels", midi).at("midiVolume") == 100);

	// One undo step takes it back.
	f.call("history.undo");
	CHECK(f.find("channels", audio).at("volume") == 0.0);
	CHECK(f.plugins(audio) == std::vector<std::string>{"builtin:eq", "builtin:limiter"});
	CHECK(f.find("busses", output).at("volume") == 0.0);

	// A channel whose inserts are as saved keeps them, with their ids (and so their automation).
	f.call("plugin.remove", {{"slot", f.call("plugin.list", {{"channel", audio}}).at("slots").at(1).at("id")}});
	f.call("mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(f.call("plugin.list", {{"channel", audio}}).at("slots").at(0).at("id") == audioSlot);

	CHECK_THAT(f.fails("mixer.recallSnapshot", {{"snapshot", 2}}), ContainsSubstring("no snapshot 2"));
	CHECK_THAT(f.fails("mixer.recallSnapshot", {{"snapshot", 1}, {"channels", {12345}}}),
		ContainsSubstring("no channel or bus 12345"));
}

TEST_CASE("the recall settings and the selected channels limit what a snapshot recalls", "[unit]")
{
	Fixture f;
	const ObjectId first = f.channel("audio");
	const ObjectId second = f.channel("audio");
	for (const ObjectId id : {first, second})
		f.call("channel.set",
			{{"channel", id}, {"volume", -6.0}, {"pan", -0.5}, {"surround", {{"front", -0.5}, {"lfe", 25.0}}},
				{"speakerStates", {{"C", {{"solo", true}}}}}, {"pre", {{"gain", 3.0}}}});
	f.call("plugin.insert", {{"channel", first}, {"plugin", "builtin:eq"}});
	f.call("mixer.saveSnapshot");
	for (const ObjectId id : {first, second})
		f.call("channel.set",
			{{"channel", id}, {"volume", 0.0}, {"pan", 0.5}, {"surround", {{"front", 0.5}, {"lfe", 0.0}}},
				{"speakerStates", {{"C", {{"solo", false}}}}}, {"pre", {{"gain", 0.0}}}});
	f.call("plugin.insert", {{"channel", first}, {"plugin", "builtin:limiter"}});

	// Only the volume, and only of the first channel.
	CHECK(
		f.call("mixer.recallSnapshot",
			{{"snapshot", 1}, {"pre", false}, {"inserts", false}, {"eq", false}, {"strip", false}, {"sends", false},
				{"pan", false}, {"channels", {first}}}) == Json{{"channels", {first}}, {"automation", Json::array()}});
	CHECK(f.find("channels", first).at("volume") == -6.0);
	CHECK(f.find("channels", first).at("pan") == 0.5);
	CHECK(f.find("channels", first).at("surround").at("front") == 0.5); // part of the pan
	CHECK(f.find("channels", first).at("surround").at("lfe") == 0.0);
	CHECK(f.find("channels", first).at("speakerStates") == Json::object());
	CHECK(f.find("channels", first).at("pre").at("gain") == 0.0);
	CHECK(f.plugins(first) == std::vector<std::string>{"builtin:eq", "builtin:limiter"});
	CHECK(f.find("channels", second).at("volume") == 0.0);

	// The pre section and the pan of both, not their volume.
	f.call("channel.set", {{"channel", first}, {"volume", 0.0}});
	f.call("mixer.recallSnapshot", {{"snapshot", 1}, {"volume", false}, {"inserts", false}});
	for (const ObjectId id : {first, second})
	{
		CHECK(f.find("channels", id).at("volume") == 0.0);
		CHECK(f.find("channels", id).at("pan") == -0.5);
		CHECK(f.find("channels", id).at("surround").at("front") == -0.5);
		CHECK(f.find("channels", id).at("surround").at("lfe") == 25.0);
		CHECK(f.find("channels", id).at("speakerStates").at("C").at("solo") == true);
		CHECK(f.find("channels", id).at("pre").at("gain") == 3.0);
	}
	CHECK(f.plugins(first) == std::vector<std::string>{"builtin:eq", "builtin:limiter"});

	// A channel added after the save stays as it is; one removed since is left out.
	const ObjectId later = f.channel("audio");
	f.call("channel.set", {{"channel", later}, {"volume", -20.0}});
	f.call("track.remove", {{"track", f.find("channels", second).at("track")}});
	const Json recalled = f.call("mixer.recallSnapshot", {{"snapshot", 1}}).at("channels");
	CHECK(std::count(recalled.begin(), recalled.end(), Json(first)) == 1);
	CHECK(std::count(recalled.begin(), recalled.end(), Json(second)) == 0);
	CHECK(std::count(recalled.begin(), recalled.end(), Json(later)) == 0);
	CHECK(f.find("channels", later).at("volume") == -20.0);
	CHECK(f.plugins(first) == std::vector<std::string>{"builtin:eq"});
}

TEST_CASE("a mixer snapshot recalls the strip's modules, unless the strip is left out", "[unit]")
{
	Fixture f;
	const ObjectId channel = f.channel("audio");
	const auto strip = [&f, channel] { return f.find("channels", channel).at("strip"); };
	f.call("channel.set",
		{{"channel", channel},
			{"strip",
				{{"tools", {{"on", true}, {"type", "envelopeShaper"}}}, {"deEsser", {{"reduction", 70.0}}},
					{"envelopeShaper", {{"attack", 7.0}}}, {"saturation", {{"on", true}, {"type", "tube"}}},
					{"limiter", {{"type", "maximizer"}}}, {"maximizer", {{"optimize", 5.0}}},
					{"order", {"limiter", "gate", "compressor", "equalizer", "tools", "saturation"}},
					{"preInserts", true}}}});
	const Json saved = strip();
	f.call("mixer.saveSnapshot");
	f.call("channel.set",
		{{"channel", channel},
			{"strip",
				{{"tools", {{"on", false}, {"type", "deEsser"}}}, {"deEsser", {{"reduction", 20.0}}},
					{"envelopeShaper", {{"attack", -7.0}}}, {"saturation", {{"on", false}, {"type", "tape"}}},
					{"limiter", {{"type", "brickwall"}}}, {"maximizer", {{"optimize", 9.0}}},
					{"order", {"gate", "limiter", "compressor", "equalizer", "tools", "saturation"}},
					{"preInserts", false}}}});
	const Json changed = strip();
	REQUIRE(changed != saved);

	f.call("mixer.recallSnapshot", {{"snapshot", 1}, {"strip", false}});
	CHECK(strip() == changed);
	f.call("mixer.recallSnapshot", {{"snapshot", 1}, {"strip", true}});
	CHECK(strip() == saved);
}

TEST_CASE("mixer snapshots are named, updated, at most ten and saved with the project", "[unit]")
{
	Fixture f;
	const ObjectId audio = f.channel("audio");
	f.call("channel.set", {{"channel", audio}, {"volume", -6.0}});
	f.call("mixer.saveSnapshot", {{"name", "Verse"}, {"notes", "drier"}});
	CHECK(f.call("mixer.saveSnapshot").at("name") == "Snapshot 2");

	CHECK(f.call("mixer.setSnapshot", {{"snapshot", 2}, {"name", "Chorus"}}) ==
		Json{{"snapshot", 2}, {"name", "Chorus"}, {"notes", ""}});
	CHECK(f.call("mixer.setSnapshot", {{"snapshot", 2}, {"notes", "louder"}}).at("name") == "Chorus");
	CHECK_THAT(f.fails("mixer.setSnapshot", {{"snapshot", 3}, {"name", "x"}}), ContainsSubstring("no snapshot 3"));
	CHECK_THAT(f.fails("mixer.saveSnapshot", {{"name", ""}}), ContainsSubstring("a snapshot needs a name"));
	CHECK(f.call("mixer.snapshots").at("snapshots").size() == 2);

	// Update takes the settings of now, keeping the name and notes.
	f.call("channel.set", {{"channel", audio}, {"volume", -12.0}});
	CHECK(f.call("mixer.updateSnapshot", {{"snapshot", 2}}).at("notes") == "louder");
	f.call("channel.set", {{"channel", audio}, {"volume", 0.0}});
	f.call("mixer.recallSnapshot", {{"snapshot", 2}});
	CHECK(f.find("channels", audio).at("volume") == -12.0);
	f.call("mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(f.find("channels", audio).at("volume") == -6.0);

	// Saving, renaming and updating are settings saved with the project, not undo steps: undo takes back the recalls
	// and the faders, and leaves the snapshots.
	const size_t steps = f.call("history.get").at("steps").size();
	f.call("mixer.setSnapshot", {{"snapshot", 1}, {"notes", "drier still"}});
	f.call("mixer.updateSnapshot", {{"snapshot", 1}});
	f.call("mixer.saveSnapshot");
	CHECK(f.call("history.get").at("steps").size() == steps);
	f.call("history.undo", {{"steps", 3}});
	CHECK(f.call("mixer.snapshots").at("snapshots").size() == 3);
	CHECK(f.call("mixer.snapshots").at("snapshots").at(0).at("notes") == "drier still");
	f.call("history.redo", {{"steps", 3}});

	// Up to ten.
	for (int n = 4; n <= 10; ++n)
		f.call("mixer.saveSnapshot");
	CHECK_THAT(f.fails("mixer.saveSnapshot", Json::object()), ContainsSubstring("10 snapshots"));

	const test::TempDir dir;
	const std::string file = (dir.path() / "snapshots.dawproject").u8string();
	const Json before = f.call("mixer.snapshots");
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.call("mixer.snapshots").at("snapshots").empty());
	f.call("project.load", {{"path", file}});
	CHECK(f.call("mixer.snapshots") == before);
	f.call("channel.set", {{"channel", audio}, {"volume", 0.0}});
	f.call("mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(f.find("channels", audio).at("volume") == -6.0);
}

TEST_CASE("a recalled send keeps its destination only where the channel may still send", "[unit]")
{
	Fixture f;
	const ObjectId first = f.channel("effect");
	const ObjectId second = f.channel("effect");
	REQUIRE(first < second);
	const ObjectId audio = f.channel("audio");
	const ObjectId removed = f.channel("effect");
	f.call("channel.set", {{"channel", first}, {"sends", {{{"send", 1}, {"destination", second}, {"on", true}}}}});
	f.call("channel.set", {{"channel", audio}, {"sends", {{{"send", 1}, {"destination", removed}, {"on", true}}}}});
	f.call("mixer.saveSnapshot");

	// The sends turned around since the save: the recall checks for loops once all recalled channels have their
	// saved sends, so the older channel's send comes back although the newer one sends to it until then.
	f.call("channel.set", {{"channel", first}, {"sends", {{{"send", 1}, {"destination", 0}}}}});
	f.call("channel.set", {{"channel", second}, {"sends", {{{"send", 1}, {"destination", first}, {"on", false}}}}});
	// A destination removed since the save can't take sends any more.
	f.call("track.remove", {{"track", f.find("channels", removed).at("track")}});
	f.call("mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(f.find("channels", first).at("sends").at(0).at("destination") == second);
	CHECK(f.find("channels", second).at("sends").at(0).at("destination") == 0);
	CHECK(f.find("channels", audio).at("sends").at(0).at("destination") == 0);
}

TEST_CASE("a recall keeps faders and send levels below a maximum volume lowered since the save", "[unit]")
{
	Fixture f;
	const ObjectId audio = f.channel("audio");
	const ObjectId effect = f.channel("effect");
	const ObjectId output = f.call("project.get").at("busses").at(1).at("id").get<ObjectId>();
	f.call("project.set", {{"maxVolume", 12.0}});
	f.call("channel.set",
		{{"channel", audio}, {"volume", 10.0}, {"sends", {{{"send", 1}, {"destination", effect}, {"level", 10.0}}}}});
	f.call("bus.set", {{"bus", output}, {"volume", 10.0}});
	f.call("mixer.saveSnapshot");
	f.call("project.set", {{"maxVolume", 6.0}});
	f.call("channel.set", {{"channel", audio}, {"volume", 0.0}, {"sends", {{{"send", 1}, {"level", 0.0}}}}});
	f.call("bus.set", {{"bus", output}, {"volume", 0.0}});
	f.call("mixer.recallSnapshot", {{"snapshot", 1}});
	const Json channel = f.find("channels", audio);
	CHECK(channel.at("volume") == 6.0);
	CHECK(channel.at("sends").at(0).at("level") == 6.0);
	CHECK(f.find("busses", output).at("volume") == 6.0);
}

TEST_CASE("a mixer snapshot recall reports the recalled channels with automation data, the query tells them before it, "
		  "and the recall announces itself",
	"[unit]")
{
	Fixture f;
	const ObjectId audio = f.channel("audio");
	const ObjectId effect = f.channel("effect");
	const ObjectId audioTrack = f.find("channels", audio).at("track").get<ObjectId>();
	const ObjectId effectTrack = f.find("channels", effect).at("track").get<ObjectId>();
	f.call("channel.set", {{"channel", audio}, {"volume", -6.0}});
	f.call("plugin.insert", {{"channel", audio}, {"plugin", "builtin:eq"}});
	f.call("mixer.saveSnapshot");

	// Automation on the audio channel: a fader lane with a point, and one on the inserted plug-in.
	const ObjectId slot = f.call("plugin.list", {{"channel", audio}}).at("slots").at(0).at("id").get<ObjectId>();
	const ObjectId faderLane = f.call("automationLane.add", {{"track", audioTrack}, {"target", {{"type", "volume"}}}})
								   .at("lane")
								   .at("id")
								   .get<ObjectId>();
	f.call("automationPoint.add", {{"lane", faderLane}, {"points", {{{"position", 0}, {"value", -3.0}}}}});
	const ObjectId pluginLane =
		f.call("automationLane.add",
			 {{"track", audioTrack}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	f.call("automationPoint.add", {{"lane", pluginLane}, {"points", {{{"position", 0}, {"value", 0.5}}}}});
	// A lane without points is no automation data; the effect channel has only that.
	f.call("automationLane.add", {{"track", effectTrack}, {"target", {{"type", "volume"}}}});

	f.call("channel.set", {{"channel", audio}, {"volume", 0.0}});
	// An insert added since the save: the recall replaces the inserts, and the plug-in automation goes with them.
	f.call("plugin.insert", {{"channel", audio}, {"plugin", "builtin:limiter"}});

	// The query says which recalled channels have automation data, without recalling: the plug-in lane stays in place.
	CHECK(f.call("mixer.snapshotAutomation", {{"snapshot", 1}}).at("automation") == Json::array({audio}));
	CHECK(f.call("mixer.snapshotAutomation", {{"snapshot", 1}, {"channels", {effect}}}).at("automation").empty());
	CHECK(f.call("automationLane.list", {{"track", audioTrack}}).at("lanes").size() == 2);
	CHECK_THAT(f.fails("mixer.snapshotAutomation", {{"snapshot", 2}}), ContainsSubstring("no snapshot 2"));
	CHECK_THAT(f.fails("mixer.snapshotAutomation", {{"snapshot", 1}, {"channels", {12345}}}),
		ContainsSubstring("no channel or bus 12345"));

	std::mutex mutex;
	std::vector<Json> announced;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			if (event.name == "mixer.snapshotRecalled")
			{
				const std::scoped_lock lock(mutex);
				announced.push_back(event.data);
			}
		});

	const Json result = f.call("mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(std::count(result.at("channels").begin(), result.at("channels").end(), Json(audio)) == 1);
	CHECK(result.at("automation") == Json::array({audio}));
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(announced.size() == 1);
		CHECK(announced.back().at("snapshot") == 1);
		CHECK(announced.back().at("name") == "Snapshot 1");
		CHECK(announced.back().at("channels") == result.at("channels"));
		CHECK(announced.back().at("automation") == Json::array({audio}));
	}
	// The plug-in automation the recall deleted is gone; the fader lane stays.
	const Json lanes = f.call("automationLane.list", {{"track", audioTrack}}).at("lanes");
	REQUIRE(lanes.size() == 1);
	CHECK(lanes.at(0).at("target").at("type") == "volume");

	// A recall of only the channel without automation data reports none.
	CHECK(f.call("mixer.recallSnapshot", {{"snapshot", 1}, {"channels", {effect}}}).at("automation").empty());
}

TEST_CASE("the recall settings are the user setting mixer.snapshotRecall, kept across restarts", "[unit]")
{
	const test::TempDir dir;
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		// Nothing set yet: the defaults (pp. 453-454).
		CHECK(client.call("settings.get", {{"key", "mixer.snapshotRecall"}}).value.at("value") ==
			Json{{"pre", true}, {"inserts", true}, {"eq", true}, {"strip", true}, {"sends", true}, {"pan", true},
				{"volume", true}, {"selectedOnly", false}, {"warnBeforeDeletingPluginAutomation", true}});
		const engine::Result result = client.call("settings.set",
			{{"key", "mixer.snapshotRecall"},
				{"value", {{"volume", false}, {"selectedOnly", true}, {"warnBeforeDeletingPluginAutomation", false}}}});
		INFO(result.error);
		REQUIRE(result.ok());
		const engine::Result bad =
			client.call("settings.set", {{"key", "mixer.snapshotRecall"}, {"value", {{"volume", "yes"}}}});
		CHECK(!bad.ok());
		const engine::Result unknown =
			client.call("settings.set", {{"key", "mixer.snapshotRecall"}, {"value", {{"loudness", true}}}});
		CHECK(!unknown.ok());
	}
	// Another start on the same settings folder reads them back: the recall settings last across projects and
	// restarts (pp. 453-454).
	engine::Engine restarted(audio::makeBackends(), dir.path());
	engine::Client client(restarted);
	const engine::Result result = client.call("settings.get", {{"key", "mixer.snapshotRecall"}});
	REQUIRE(result.ok());
	CHECK(result.value.at("value") ==
		Json{{"volume", false}, {"selectedOnly", true}, {"warnBeforeDeletingPluginAutomation", false}});
}

// #1258: updating or renaming a snapshot to what it has changes nothing: no event, no revision, no history.
TEST_CASE("updating or renaming a snapshot to what it has changes nothing", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	int changes = 0;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "mixer.snapshots.changed")
				++changes;
		});
	const ObjectId audio = f.channel("audio");
	f.call("channel.set", {{"channel", audio}, {"volume", -6.0}});
	f.call("mixer.saveSnapshot", {{"name", "Verse"}, {"notes", "drier"}});
	const auto revision = [&f] { return f.call("project.revision").at("revision").get<uint64_t>(); };
	const uint64_t first = revision();
	const Json history = f.call("history.get");
	int count = 0;
	{
		const std::scoped_lock lock(mutex);
		count = changes;
	}

	CHECK(f.call("mixer.setSnapshot", {{"snapshot", 1}, {"name", "Verse"}, {"notes", "drier"}}) ==
		Json{{"snapshot", 1}, {"name", "Verse"}, {"notes", "drier"}});
	CHECK(f.call("mixer.updateSnapshot", {{"snapshot", 1}}).at("notes") == "drier");
	CHECK(revision() == first);
	CHECK(f.call("history.get").at("position") == history.at("position"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == count);
	}

	// A change still advances the revision and announces it.
	f.call("mixer.setSnapshot", {{"snapshot", 1}, {"notes", "wetter"}});
	CHECK(revision() == first + 1);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == count + 1);
	}
}
