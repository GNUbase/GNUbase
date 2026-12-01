// SPDX-License-Identifier: GPL-3.0-or-later
// The channel latency overview and latency constraining (#119, reference manual pp. 498-499, 994,
// docs/features/latency-and-monitoring.md): channel.latency reads the latency each of a channel's insert slots, strip
// modules and panner adds, and while the user setting audio.constrainLatency is on, the slots of channels on a live
// path above audio.constrainLatencyThreshold are turned off (channel.latency reports them off, with no latency).
#include "engine/document/latencycommands.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <cstdint>
#include <string>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using gnubase::test::waitForPlugin;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// An audio track that monitors a sine on the device input, with the dummy device open at 48 kHz.
	ObjectId audioTrack(Client& client)
	{
		const ObjectId channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
		run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"captureSeconds", 60}});
		return channel;
	}

	ObjectId insert(Client& client, ObjectId channel, const char* plugin)
	{
		return run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	}

	// The channel's entry of channel.latency.
	Json latencyOf(Client& client, ObjectId channel)
	{
		const Json all = run(client, "channel.latency", {{"channels", {channel}}});
		REQUIRE(all.at("channels").size() == 1);
		return all.at("channels").at(0);
	}

	const Json& sourceOf(const Json& channel, const char* type)
	{
		for (const Json& source : channel.at("sources"))
			if (source.at("type") == type)
				return source;
		FAIL("no " << type << " source");
	}
}

TEST_CASE("constrainDecision turns off what has no low-latency mode above the threshold", "[unit]")
{
	CHECK(constrainDecision(0, 0, false) == Constrained::Keep);
	CHECK(constrainDecision(48, 48, false) == Constrained::Keep);
	CHECK(constrainDecision(49, 48, false) == Constrained::Off);
	CHECK(constrainDecision(49, 48, true) == Constrained::LowLatency);
	CHECK(constrainDecision(1000, 0, true) == Constrained::LowLatency);
}

TEST_CASE("channel.latency reports the slots' plugins' latency, the strip's limiter and the panner, and the total",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = audioTrack(client);

	// No slots, no strip module on: only the panner, and no latency.
	Json latency = latencyOf(client, channel);
	CHECK(latency.at("total") == 0);
	CHECK(latency.at("totalMs") == 0.0);
	REQUIRE(latency.at("sources").size() == 1);
	CHECK(sourceOf(latency, "panner").at("latency") == 0);

	// The limiter in a slot reports its 1 ms of look-ahead: 48 samples at 48 kHz.
	const ObjectId slot = insert(client, channel, "builtin:limiter");
	waitForPlugin(client, slot, "active");
	latency = latencyOf(client, channel);
	CHECK(run(client, "channel.latency").at("sampleRate") == 48000.0);
	REQUIRE(latency.at("sources").size() == 2);
	const Json& insertSource = sourceOf(latency, "insert");
	CHECK(insertSource.at("slot") == slot);
	CHECK(insertSource.at("name") == "Limiter");
	CHECK(insertSource.at("latency") == 48);
	CHECK_THAT(insertSource.at("ms").get<double>(), WithinAbs(1.0, 0.001));
	CHECK(!insertSource.at("off").get<bool>());
	CHECK(!insertSource.at("lowLatency").get<bool>());
	CHECK(latency.at("total") == 48);
	CHECK_THAT(latency.at("totalMs").get<double>(), WithinAbs(1.0, 0.001));

	// The strip's limiter on adds its look-ahead too, as a strip module.
	run(client, "channel.set", {{"channel", channel}, {"strip", {{"limiter", {{"on", true}}}}}});
	latency = latencyOf(client, channel);
	REQUIRE(latency.at("sources").size() == 3);
	const Json& stripSource = sourceOf(latency, "strip");
	CHECK(stripSource.at("name") == "Limiter");
	CHECK(stripSource.at("latency") == 48);
	CHECK(latency.at("total") == 96);

	// A bypassed slot still delays the audio by its plugin's latency, so it counts too.
	run(client, "plugin.set", {{"slot", slot}, {"bypass", true}});
	latency = latencyOf(client, channel);
	CHECK(sourceOf(latency, "insert").at("latency") == 48);

	// An inactive slot's plugin is deactivated: no latency.
	run(client, "plugin.set", {{"slot", slot}, {"bypass", false}, {"active", false}});
	latency = latencyOf(client, channel);
	CHECK(sourceOf(latency, "insert").at("latency") == 0);
	CHECK(latency.at("total") == 48); // the strip's limiter only

	// Every channel of the project by default, and a MIDI channel has no sources.
	const ObjectId midi = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	const Json all = run(client, "channel.latency");
	CHECK(all.at("channels").size() == 2);
	const Json* midiLatency = nullptr;
	for (const Json& each : all.at("channels"))
		if (each.at("channel") == midi)
			midiLatency = &each;
	REQUIRE(midiLatency != nullptr);
	CHECK(midiLatency->at("sources").empty());
	CHECK(midiLatency->at("total") == 0);

	// An unknown channel is refused.
	CHECK_THAT(client.call("channel.latency", {{"channels", {999999}}}).error, ContainsSubstring("no channel"));
}

TEST_CASE(
	"latency constraining turns the slots of live-path channels above the threshold off and back on", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = audioTrack(client);
	const ObjectId slot = insert(client, channel, "builtin:limiter");
	waitForPlugin(client, slot, "active");
	CHECK(latencyOf(client, channel).at("total") == 48);

	// On, with a threshold of 0 ms: every plugin is affected. The audio track isn't record-enabled yet, so its slot
	// stays.
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	Json latency = latencyOf(client, channel);
	CHECK(sourceOf(latency, "insert").at("latency") == 48);
	CHECK(!sourceOf(latency, "insert").at("off").get<bool>());

	// Record-enabled, the channel is on a live path: the limiter (which has no low-latency mode) is turned off, and
	// adds no latency.
	run(client, "channel.set", {{"channel", channel}, {"recordEnable", true}});
	latency = latencyOf(client, channel);
	CHECK(sourceOf(latency, "insert").at("off").get<bool>());
	CHECK(sourceOf(latency, "insert").at("latency") == 0);
	CHECK(latency.at("total") == 0);

	// A threshold above the plugin's latency leaves it as it is.
	run(client, "settings.set", {{"key", "audio.constrainLatencyThreshold"}, {"value", 2.0}});
	latency = latencyOf(client, channel);
	CHECK(!sourceOf(latency, "insert").at("off").get<bool>());
	CHECK(sourceOf(latency, "insert").at("latency") == 48);
	CHECK(latency.at("total") == 48);

	// Back to 0 ms and off again, then constraining off: the slot goes back to normal.
	run(client, "settings.set", {{"key", "audio.constrainLatencyThreshold"}, {"value", 0.0}});
	CHECK(sourceOf(latencyOf(client, channel), "insert").at("off").get<bool>());
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", false}});
	latency = latencyOf(client, channel);
	CHECK(!sourceOf(latency, "insert").at("off").get<bool>());
	CHECK(sourceOf(latency, "insert").at("latency") == 48);
	CHECK(latency.at("total") == 48);
}
