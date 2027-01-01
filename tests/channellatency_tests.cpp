// SPDX-License-Identifier: GPL-3.0-or-later
// The channel latency overview and latency constraining (#119, reference manual pp. 498-499, 994,
// docs/features/latency-and-monitoring.md): channel.latency reads the latency each of a channel's insert slots, strip
// modules and panner adds, and while the user setting audio.constrainLatency is on, the slots of channels on a live
// path above audio.constrainLatencyThreshold are turned off (channel.latency reports them off, with no latency) or
// switched to their plugin's low-latency mode. Plugins on effect channels are disregarded (p. 994).
#include "engine/document/latencycommands.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/pluginslot.h"
#include "engine/plugins/slotinstances.h"
#include "plugin/plugin.h"
#include "plugin/remote/proxy.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using gnubase::test::waitForPlugin;

// CMake passes the tests' host's full path (tests/pluginhost); the fallback only serves tools that compile this file
// on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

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

	// What a LowLatencyPlugin does when the engine switches its mode, and how often it did.
	struct Switching
	{
		std::atomic<bool> takesOn{true};
		std::atomic<bool> takesOff{true};
		std::atomic<int> calls{0};
	};

	// A plugin with a low-latency mode (plugin::LowLatency): 100 samples of latency, 50 in the mode -- still above a
	// 0 ms threshold, so a rebuild must keep it playing, not drop it from the graph.
	class LowLatencyPlugin final : public gnubase::plugin::Plugin,
								   public gnubase::plugin::Latency,
								   public gnubase::plugin::LowLatency
	{
	public:
		explicit LowLatencyPlugin(Switching& switching) : m_switching(switching)
		{
			m_descriptor.id = "test:lowlatency";
		}

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& /*process*/) noexcept override
		{
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Latency, gnubase::plugin::LowLatency>(this, id);
		}

		uint32_t latency() const override { return m_low ? 50 : 100; }
		bool setLowLatency(bool enabled) override
		{
			++m_switching.calls;
			if (!(enabled ? m_switching.takesOn : m_switching.takesOff))
				return false;
			m_low = enabled;
			return true;
		}
		bool lowLatency() const override { return m_low; }

	private:
		Switching& m_switching;
		gnubase::plugin::Descriptor m_descriptor;
		bool m_low = false;
	};
}

TEST_CASE("constrainDecision turns off what has no low-latency mode above the threshold", "[unit]")
{
	CHECK(constrainDecision(0, 0, false, false) == Constrained::Keep);
	CHECK(constrainDecision(48, 48, false, false) == Constrained::Keep);
	CHECK(constrainDecision(49, 48, false, false) == Constrained::Off);
	CHECK(constrainDecision(49, 48, true, false) == Constrained::LowLatency);
	CHECK(constrainDecision(1000, 0, true, false) == Constrained::LowLatency);
	// Already in its low-latency mode, a plugin keeps playing even if the mode still reports more than the
	// threshold: the switch only starts once, so a rebuild must not drop the plugin from the graph.
	CHECK(constrainDecision(1000, 0, true, true) == Constrained::Keep);
	CHECK(constrainDecision(49, 48, true, true) == Constrained::Keep);
	CHECK(constrainDecision(1000, 0, false, true) == Constrained::Keep);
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
	CHECK(!insertSource.at("hasLowLatency").get<bool>()); // the limiter builtin has no low-latency mode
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

TEST_CASE("channel.latency reports a bus's inserts, limiter and panner, and what constraining does with them",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	audioTrack(client);
	ObjectId main = 0;
	ObjectId input = 0;
	const Json project = run(client, "project.get");
	for (const Json& bus : project.at("busses"))
	{
		if (bus.at("parent") != 0)
			continue;
		if (bus.at("mainMix") == true)
			main = bus.at("id").get<ObjectId>();
		if (bus.at("direction") == "input")
			input = bus.at("id").get<ObjectId>();
	}
	REQUIRE(main != 0);
	REQUIRE(input != 0);

	// A bus without inserts or a limiter has only its panner, and no latency.
	Json latency = latencyOf(client, main);
	CHECK(latency.at("channel") == main);
	CHECK(latency.at("total") == 0);
	CHECK(latency.at("totalMs") == 0.0);
	REQUIRE(latency.at("sources").size() == 1);
	CHECK(sourceOf(latency, "panner").at("latency") == 0);

	// An insert on the bus reports its latency.
	const ObjectId slot = insert(client, main, "builtin:limiter");
	waitForPlugin(client, slot, "active");
	latency = latencyOf(client, main);
	REQUIRE(latency.at("sources").size() == 2);
	CHECK(sourceOf(latency, "insert").at("slot") == slot);
	CHECK(sourceOf(latency, "insert").at("name") == "Limiter");
	CHECK(sourceOf(latency, "insert").at("latency") == 48);
	CHECK(sourceOf(latency, "insert").at("off") == false);
	CHECK(latency.at("total") == 48);

	// The bus's strip limiter adds its look-ahead too.
	run(client, "bus.set", {{"bus", main}, {"strip", {{"limiter", {{"on", true}}}}}});
	latency = latencyOf(client, main);
	REQUIRE(latency.at("sources").size() == 3);
	CHECK(sourceOf(latency, "strip").at("name") == "Limiter");
	CHECK(sourceOf(latency, "strip").at("latency") == 48);
	CHECK(latency.at("total") == 96);

	// Constraining turns the main mix's insert off, as on an output channel; the strip limiter stays.
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	latency = latencyOf(client, main);
	CHECK(sourceOf(latency, "insert").at("off") == true);
	CHECK(sourceOf(latency, "insert").at("latency") == 0);
	CHECK(sourceOf(latency, "strip").at("latency") == 48);
	CHECK(latency.at("total") == 48);

	// An input bus's inserts are not on a live path: constraining leaves them on.
	const ObjectId inputSlot = insert(client, input, "builtin:limiter");
	waitForPlugin(client, inputSlot, "active");
	latency = latencyOf(client, input);
	CHECK(sourceOf(latency, "insert").at("off") == false);
	CHECK(sourceOf(latency, "insert").at("latency") == 48);
	CHECK(latency.at("total") == 48);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("channel.latency shows what the latency test plugin reports from its host process", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	engine.pluginHosts().setLaunchTimeout(std::chrono::seconds(60)); // on a loaded machine
	Client client(engine);
	const ObjectId channel = audioTrack(client);
	// Loaded once, so that the engine knows the plugin.
	REQUIRE(engine.pluginHosts().load({"test:latency", "", "GNUbase"}).get() != nullptr);
	const ObjectId slot = insert(client, channel, "test:latency");
	waitForPlugin(client, slot, "active");

	// The plugin's default, 64 samples.
	Json latency = latencyOf(client, channel);
	CHECK(sourceOf(latency, "insert").at("name") == "GNUbase Test Latency");
	CHECK(sourceOf(latency, "insert").at("latency") == 64);
	CHECK(latency.at("total") == 64);
	CHECK_THAT(latency.at("totalMs").get<double>(), WithinAbs(64.0 / 48.0, 0.001));

	// Set to 480 samples, it asks for a restart and reports them after it.
	run(client, "parameter.set",
		{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 1}}}, {"value", 480.0}});
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (latencyOf(client, channel).at("total") != 480 && std::chrono::steady_clock::now() < deadline)
	{
		run(client, "audio.render", {{"frames", 128}}); // the plugin takes the value with a block
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	CHECK(latencyOf(client, channel).at("total") == 480);

	// The test format gives every plugin a low-latency mode, which constraining switches on a live path. The channel
	// that goes live, and the switch, start the plugin again.
	run(client, "channel.set", {{"channel", channel}, {"recordEnable", true}});
	waitForPlugin(client, slot, "active");
	CHECK(sourceOf(latencyOf(client, channel), "insert").at("hasLowLatency") == true);
	for (const bool constrained : {true, false})
	{
		CAPTURE(constrained);
		run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", constrained}});
		waitForPlugin(client, slot, "active");
		latency = latencyOf(client, channel);
		CHECK(sourceOf(latency, "insert").at("lowLatency") == constrained);
		CHECK(sourceOf(latency, "insert").at("off") == false);
		CHECK(latency.at("total") == (constrained ? 120 : 480)); // the mode leaves a quarter
	}
}
#endif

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

TEST_CASE("latency constraining disregards effect channels, and applies to group channels", "[integration]")
{
	Engine engine;
	Client client(engine);
	audioTrack(client); // the dummy device open at 48 kHz
	const ObjectId effect = run(client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId group = run(client, "track.add", {{"type", "group"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId effectSlot = insert(client, effect, "builtin:limiter");
	const ObjectId groupSlot = insert(client, group, "builtin:limiter");
	waitForPlugin(client, effectSlot, "active");
	waitForPlugin(client, groupSlot, "active");

	// Constraining on, threshold 0 ms: the effect channel's slot stays, plugins on effect channels are disregarded
	// (reference manual p. 994); the group channel is on a live path, so its slot is turned off.
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	Json latency = latencyOf(client, effect);
	CHECK(!sourceOf(latency, "insert").at("off").get<bool>());
	CHECK(sourceOf(latency, "insert").at("latency") == 48);
	CHECK(latency.at("total") == 48);
	latency = latencyOf(client, group);
	CHECK(sourceOf(latency, "insert").at("off").get<bool>());
	CHECK(sourceOf(latency, "insert").at("latency") == 0);
	CHECK(latency.at("total") == 0);
}

TEST_CASE("latency constraining turns off the inserts of output busses", "[integration]")
{
	Engine engine;
	Client client(engine);
	audioTrack(client);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"captureSeconds", 60},
			{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const auto main = run(client, "project.get").at("channels").at(0).at("output").get<ObjectId>();
	const ObjectId slot = insert(client, main, "builtin:limiter");
	waitForPlugin(client, slot, "active");
	constexpr uint32_t ceiling = 1; // the limiter's ceiling in dB
	run(client, "parameter.set",
		{{"channel", main}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", ceiling}}},
			{"value", -18.0}});
	// The main mix's peak once the limiter has settled.
	const auto peak = [&client]
	{
		constexpr int64_t frames = 9600;
		run(client, "audio.render", {{"frames", 48000}});
		const auto end = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
		const Json captured =
			run(client, "audio.capture", {{"channel", 0}, {"start", end - frames}, {"frames", frames}});
		double highest = 0.0;
		for (const double sample : captured.at("samples").get<std::vector<double>>())
			highest = std::max(highest, std::abs(sample));
		return highest;
	};
	const double limited = std::pow(10.0, -18.0 / 20.0);
	CHECK_THAT(peak(), WithinAbs(limited, 0.01));
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	CHECK_THAT(peak(), WithinAbs(0.5, 0.01));
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", false}});
	CHECK_THAT(peak(), WithinAbs(limited, 0.01));
}

TEST_CASE("latency constraining leaves an input bus's inserts alone", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 60},
			{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const ObjectId channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
	ObjectId input = 0;
	const Json project = run(client, "project.get");
	for (const Json& bus : project.at("busses"))
		if (bus.at("direction") == "input" && bus.at("parent") == 0)
		{
			input = bus.at("id").get<ObjectId>();
			break;
		}
	REQUIRE(input != 0);
	const ObjectId slot = insert(client, input, "builtin:limiter");
	waitForPlugin(client, slot, "active");
	run(client, "parameter.set",
		{{"channel", input}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 1}}}, {"value", -18.0}});
	// An input bus processes what tracks record from it, so constraining doesn't turn its limiter off: the monitored
	// sine stays at the limiter's ceiling.
	const auto peak = [&client]
	{
		constexpr int64_t frames = 9600;
		run(client, "audio.render", {{"frames", 48000}});
		const auto end = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
		const Json captured =
			run(client, "audio.capture", {{"channel", 0}, {"start", end - frames}, {"frames", frames}});
		double highest = 0.0;
		for (const double sample : captured.at("samples").get<std::vector<double>>())
			highest = std::max(highest, std::abs(sample));
		return highest;
	};
	const double limited = std::pow(10.0, -18.0 / 20.0);
	CHECK_THAT(peak(), WithinAbs(limited, 0.01));
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	CHECK_THAT(peak(), WithinAbs(limited, 0.01));
}

TEST_CASE("the low-latency switch leaves the graph, switches the plugin and switches it back", "[unit]")
{
	Switching switching;
	plugins::HostManager jobs;
	LowLatencyPlugin* made = nullptr;
	plugins::SlotInstances slots(
		jobs, [] {}, [](uint64_t /*generation*/) { return true; },
		[&made, &switching](const std::string& /*plugin*/, uint32_t /*channels*/,
			gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			auto plugin = std::make_unique<LowLatencyPlugin>(switching);
			made = plugin.get();
			return plugin;
		});
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:lowlatency";
	const std::vector<plugins::SlotInstances::Wanted> wanted{{&slot, 2}};
	const auto settled = [&slots](const char* status)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline && slots.status(1) != status)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		CHECK(slots.status(1) == status);
	};

	// The plugin is made, active and in the graph with its 100 samples.
	slots.update(wanted, 48000.0, 128);
	settled("active");
	slots.update(wanted, 48000.0, 128);
	REQUIRE(slots.processor(1) != nullptr);
	CHECK(slots.processor(1)->latency() == 100);
	CHECK(!slots.lowLatency(1));
	CHECK(slots.hasLowLatency(1));

	// Constraining switches it: the slot leaves the graph at once, so the graph published next does not run the
	// plugin while the job thread deactivates, switches and activates it.
	slots.setLowLatency(1, true);
	CHECK(slots.processor(1) == nullptr);
	slots.retire(1);   // the graph without it is published
	settled("active"); // the retirement's job ran: deactivated, switched, activated again
	slots.update(wanted, 48000.0, 128);
	REQUIRE(slots.processor(1) != nullptr);
	CHECK(made->lowLatency());
	CHECK(slots.processor(1)->latency() == 50); // the latency as it now is, still above the 0 ms threshold
	CHECK(slots.lowLatency(1));
	// The next graph build reads that latency again and, the plugin already in its mode, keeps it playing.
	CHECK(constrainDecision(slots.processor(1)->latency(), 0, true, slots.lowLatency(1)) == Constrained::Keep);

	// Constraining off switches it back, the same way.
	slots.setLowLatency(1, false);
	CHECK(slots.processor(1) == nullptr);
	slots.retire(2);
	settled("active");
	slots.update(wanted, 48000.0, 128);
	REQUIRE(slots.processor(1) != nullptr);
	CHECK(!made->lowLatency());
	CHECK(slots.processor(1)->latency() == 100);
	CHECK(!slots.lowLatency(1));
	CHECK(constrainDecision(100, 0, true, slots.lowLatency(1)) == Constrained::LowLatency); // would switch again
	CHECK(slots.hasLowLatency(1)); // the plugin still has the mode
}

TEST_CASE("latency constraining turns off a plugin that refuses its low-latency mode, and asks it once each time",
	"[integration]")
{
	Switching switching;
	switching.takesOn = false;
	Engine engine;
	Client client(engine);
	engine.setRenderPluginFactory([&switching](const std::string& /*plugin*/, uint32_t /*channels*/,
									  gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return std::make_unique<LowLatencyPlugin>(switching); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:lowlatency";
	descriptor.format = "test";
	descriptor.name = "Low Latency";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"audio-effect"};
	engine.pluginManager().noteLoaded({descriptor.id, "", descriptor.vendor}, descriptor);
	const ObjectId channel = audioTrack(client);
	const ObjectId slot = insert(client, channel, "test:lowlatency");
	waitForPlugin(client, slot, "active");
	run(client, "channel.set", {{"channel", channel}, {"recordEnable", true}});

	const auto constrain = [&client](bool on)
	{ run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", on}}); };
	Json source;
	// Waits until the plugin was asked this often and runs again, then builds the graph some more times, which must not
	// ask it again.
	const auto settled = [&](int calls)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (switching.calls < calls && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		for (int i = 0; i < 3; ++i)
			waitForPlugin(client, slot, "active"); // ends with audio.updatePlugins
		CHECK(switching.calls == calls);
		source = sourceOf(latencyOf(client, channel), "insert");
		INFO(source.dump());
		CHECK(source.at("hasLowLatency") == true);
	};

	// It refuses the mode, so it is turned off like a plugin without one.
	constrain(true);
	settled(1);
	CHECK(source.at("off") == true);
	CHECK(source.at("lowLatency") == false);
	CHECK(source.at("latency") == 0);

	// Released, it plays again as it was; there is no mode to switch back.
	constrain(false);
	settled(1);
	CHECK(source.at("off") == false);
	CHECK(source.at("lowLatency") == false);
	CHECK(source.at("latency") == 100);

	// Constrained again, it is asked again, and this time takes the mode.
	switching.takesOn = true;
	constrain(true);
	settled(2);
	CHECK(source.at("off") == false);
	CHECK(source.at("lowLatency") == true);
	CHECK(source.at("latency") == 50);

	// It refuses to leave the mode: it keeps playing in it, and is reported so.
	switching.takesOff = false;
	constrain(false);
	settled(3);
	CHECK(source.at("off") == false);
	CHECK(source.at("lowLatency") == true);
	CHECK(source.at("latency") == 50);

	// Constrained, it is in the mode already; released again, it is asked again.
	constrain(true);
	settled(3);
	CHECK(source.at("off") == false);
	CHECK(source.at("lowLatency") == true);
	switching.takesOff = true;
	constrain(false);
	settled(4);
	CHECK(source.at("off") == false);
	CHECK(source.at("lowLatency") == false);
	CHECK(source.at("latency") == 100);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("latency constraining switches a hosted CLAP plugin to the low-latency mode it opted in to", "[integration]")
{
	Engine engine;
	Client client(engine);
	// Patient, as a loaded machine may take its time to start the host process and to run it.
	gnubase::plugin::remote::Deadlines patient;
	patient.realtimeMinimum = patient.realtimeMaximum = patient.offline;
	patient.job = gnubase::test::g_waitTimeout;
	engine.pluginHosts().setDeadlines(patient);
	engine.pluginHosts().setLaunchTimeout(gnubase::test::g_waitTimeout);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const std::string file =
		(std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-latency.clap").u8string();
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "clap:org.gnubase.test.latency";
	descriptor.format = "clap";
	descriptor.formatId = "org.gnubase.test.latency";
	descriptor.name = "GNUbase Test Latency";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"audio-effect"};
	engine.pluginManager().noteLoaded({descriptor.id, file, descriptor.vendor}, descriptor);

	const ObjectId channel = audioTrack(client);
	const ObjectId slot = insert(client, channel, "clap:org.gnubase.test.latency");
	waitForPlugin(client, slot, "active");
	Json source = sourceOf(latencyOf(client, channel), "insert");
	CHECK(source.at("latency") == 64);
	CHECK(source.at("hasLowLatency") == true);
	CHECK(source.at("lowLatency") == false);

	// The slot leaves the graph while the plugin host switches the plugin, so its new latency comes a little later.
	const auto settled = [&](bool lowLatency, int latency)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		do
		{
			source = sourceOf(latencyOf(client, channel), "insert");
			if (source.at("lowLatency") == lowLatency && source.at("latency") == latency)
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		} while (std::chrono::steady_clock::now() < deadline);
		return false;
	};
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	run(client, "channel.set", {{"channel", channel}, {"recordEnable", true}});
	const bool constrained = settled(true, 16);
	INFO(source.dump());
	CHECK(constrained);
	CHECK(source.at("off") == false); // it keeps playing, though it still reports more than the threshold of 0 ms

	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", false}});
	const bool released = settled(false, 64);
	INFO(source.dump());
	CHECK(released);
}
#endif
