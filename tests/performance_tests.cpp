// SPDX-License-Identifier: GPL-3.0-or-later
// Engine performance data (#24, #45, #3335): processing load, peaks, overloads, per-thread load, period jitter, the
// load over time and of each plugin, the disk streams' load, the block size and the overloads the device reports.
#include "engine/audio/performance.h"
#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "platform/audio/dummydevice.h"
#include "platform/rt/workerpool.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;

TEST_CASE("the performance meter averages the load and keeps peaks and overloads until reset", "[unit]")
{
	PerformanceMeter meter;
	const double block = 0.005;
	const double threads[] = {0.004, 0.002};
	for (int i = 0; i < 1000; ++i)
		meter.cycle(0.0025, block, threads, 2);
	CHECK(meter.data().load == Approx(0.5).epsilon(0.01)); // settled after five seconds of blocks
	CHECK(meter.data().peak == Approx(0.5));
	CHECK(meter.data().overloads == 0);
	CHECK(meter.data().cycles == 1000);
	CHECK(meter.data().threads == 2);
	CHECK(meter.data().threadLoad[0] == Approx(0.8).epsilon(0.01));
	CHECK(meter.data().threadLoad[1] == Approx(0.4).epsilon(0.01));

	meter.cycle(0.0075, block, threads, 2); // one block over its time
	CHECK(meter.data().peak == Approx(1.5));
	CHECK(meter.data().overloads == 1);
	CHECK(meter.data().load < 0.6); // one block barely moves the average

	meter.reset();
	CHECK(meter.data().peak == 0.0);
	CHECK(meter.data().overloads == 0);
	CHECK(meter.data().cycles == 0);
	CHECK(meter.data().load > 0.4); // the average goes on
	meter.cycle(0.001, block, threads, 1);
	CHECK(meter.data().peak == Approx(0.2));
	CHECK(meter.data().threads == 1);
}

TEST_CASE("the performance meter measures the average load and the period jitter until reset", "[unit]")
{
	PerformanceMeter meter;
	const double threads[] = {0.0};
	CHECK(meter.data().average() == 0.0); // nothing measured
	// Blocks of 5 ms that start on time, and one that starts 2 ms late, after which the next is on time again.
	CHECK(meter.started(100.0, 0.005) == 0.0); // the first one has none before it
	meter.cycle(0.001, 0.005, threads, 1);
	CHECK(meter.started(100.007, 0.005) == Approx(0.002));
	meter.cycle(0.004, 0.005, threads, 1);
	CHECK(meter.started(100.012, 0.005) == Approx(0.0).margin(1e-9));
	CHECK(meter.data().average() == Approx(0.5));
	CHECK(meter.data().maxJitter == Approx(0.002));
	CHECK(meter.data().jitter > 0.0);
	CHECK(meter.data().jitter < 0.002);
	// An early block is off by as much as a late one.
	CHECK(meter.started(100.014, 0.005) == Approx(0.003));

	// The time a stopped device doesn't play is no jitter.
	meter.stopped();
	CHECK(meter.started(200.0, 0.005) == 0.0);
	CHECK(meter.data().maxJitter == Approx(0.003));

	const PerformanceData earlier = meter.data();
	meter.reset();
	CHECK(meter.data().average() == 0.0);
	CHECK(meter.data().maxJitter == 0.0);
	meter.resume(earlier);
	CHECK(meter.data().average() == Approx(0.5));
	CHECK(meter.data().maxJitter == Approx(0.003));
}

TEST_CASE("the performance meter averages the load of what is processed ahead", "[unit]")
{
	PerformanceMeter meter;
	CHECK(meter.data().prefetchLoad() == 0.0);
	const double block = 0.005;
	const double threads[] = {0.004, 0.002};
	for (int i = 0; i < 1000; ++i)
		CHECK(meter.prefetched(block, threads, 2, i == 0 ? 3 : 0) == Approx(0.6));
	CHECK(meter.data().prefetchThreads == 2);
	CHECK(meter.data().prefetchThreadLoad[0] == Approx(0.8).epsilon(0.01));
	CHECK(meter.data().prefetchThreadLoad[1] == Approx(0.4).epsilon(0.01));
	CHECK(meter.data().prefetchLoad() == Approx(0.6).epsilon(0.01)); // of the time both have
	CHECK(meter.data().prefetchDropouts == 3);
	CHECK(meter.data().load == 0.0); // apart from the device's blocks

	const PerformanceData earlier = meter.data();
	meter.reset();
	CHECK(meter.data().prefetchDropouts == 0);
	CHECK(meter.data().prefetchLoad() > 0.5); // the average goes on
	meter.resume(earlier);
	CHECK(meter.data().prefetchDropouts == 3);

	// Threads that end leave no load, also not for those that start later.
	CHECK(meter.prefetched(block, threads, 0, 0) == 0.0);
	CHECK(meter.data().prefetchLoad() == 0.0);
	const double idle[] = {0.0, 0.0};
	CHECK(meter.prefetched(block, idle, 2, 0) == 0.0);
	CHECK(meter.data().prefetchLoad() == 0.0);
}

TEST_CASE("the performance history keeps the last minute in slices with their peaks and dropouts", "[unit]")
{
	PerformanceHistory history;
	CHECK(history.end() == 0);
	CHECK(history.since(0, history.end()).empty());

	// Five blocks of 10 ms make a slice.
	for (int i = 0; i < 4; ++i)
		history.add(0.001, 0.01, 0.0, 0, 0.5, 1);
	CHECK(history.end() == 0);
	history.add(0.011, 0.01, 0.002, 2, 1.0, 0);
	REQUIRE(history.end() == 1);
	const std::vector<PerformanceSlice> first = history.since(0, history.end());
	REQUIRE(first.size() == 1);
	CHECK(first[0].seconds == Approx(0.05));
	CHECK(first[0].load == Approx(0.3));
	CHECK(first[0].peak == Approx(1.1));
	CHECK(first[0].jitter == Approx(0.002));
	CHECK(first[0].overloads == 2);
	CHECK(first[0].prefetchLoad == Approx(0.6));
	CHECK(first[0].prefetchDropouts == 4);

	// A longer block is a slice of its own, and nothing of the slice before is left in it.
	history.add(0.02, 0.1, 0.0, 0);
	REQUIRE(history.end() == 2);
	const std::vector<PerformanceSlice> second = history.since(1, history.end());
	REQUIRE(second.size() == 1);
	CHECK(second[0].seconds == Approx(0.1));
	CHECK(second[0].load == Approx(0.2));
	CHECK(second[0].overloads == 0);
	CHECK(second[0].prefetchLoad == 0.0);
	CHECK(second[0].prefetchDropouts == 0);
	CHECK(history.since(2, history.end()).empty());
	CHECK(history.since(7, history.end()).empty()); // beyond the newest

	// Only the last ones stay; a reader that comes back later gets those it still can.
	for (size_t i = 0; i < 2 * PerformanceHistory::g_capacity; ++i)
		history.add(static_cast<double>(i) * 1e-5, 0.1, 0.0, 0);
	const uint64_t end = history.end();
	CHECK(end == 2 + (2 * PerformanceHistory::g_capacity));
	const std::vector<PerformanceSlice> last = history.since(1, end);
	REQUIRE(last.size() == PerformanceHistory::g_capacity - 1);
	CHECK(last.back().load == Approx(static_cast<double>((2 * PerformanceHistory::g_capacity) - 1) * 1e-4));
	CHECK(last.front().load == Approx(static_cast<double>(PerformanceHistory::g_capacity + 1) * 1e-4));
}

TEST_CASE("a reader of the performance history gets no slice that is being written over", "[unit]")
{
	// The writer goes round the ring while the reader reads: every slice it gets has values that belong together.
	PerformanceHistory history;
	std::atomic<bool> done{false};
	std::thread writer(
		[&]
		{
			for (uint32_t i = 0; i < 50 * PerformanceHistory::g_capacity; ++i)
				history.add(i, 1.0, i, i);
			done = true;
		});
	bool torn = false;
	bool gap = false;
	while (!done)
	{
		const uint64_t end = history.end();
		const std::vector<PerformanceSlice> slices = history.since(0, end);
		for (size_t s = 0; s < slices.size(); ++s)
		{
			const auto number = static_cast<double>(end - slices.size() + s);
			torn = torn || slices[s].load != number || slices[s].peak != number || slices[s].jitter != number;
			gap = gap || slices[s].overloads != static_cast<uint32_t>(end - slices.size() + s);
		}
	}
	writer.join();
	CHECK(!torn);
	CHECK(!gap);
}

TEST_CASE("a plugin's load is averaged and its peak kept until reset", "[unit]")
{
	PluginLoad load;
	CHECK(load.load() == 0.0);
	CHECK(load.peak() == 0.0);
	for (int i = 0; i < 1000; ++i)
		load.add(0.001, 0.005);
	load.add(0.004, 0.005);
	CHECK(load.load() == Approx(0.2).epsilon(0.1));
	CHECK(load.peak() == Approx(0.8));
	load.reset();
	CHECK(load.peak() == 0.0);
	load.add(0.001, 0.005);
	CHECK(load.peak() == Approx(0.2));
	CHECK(load.load() > 0.15); // the average goes on
}

TEST_CASE("the performance meter ignores threads beyond its maximum and empty blocks", "[unit]")
{
	PerformanceMeter meter;
	std::vector<double> threads(PerformanceData::g_maxThreads + 10, 0.001);
	meter.cycle(0.001, 0.0, threads.data(), threads.size());
	CHECK(meter.data().cycles == 0);
	meter.cycle(0.001, 0.002, threads.data(), threads.size());
	CHECK(meter.data().threads == PerformanceData::g_maxThreads);
	CHECK(meter.data().cycles == 1);
}

namespace
{
	Json run(Client& client, const std::string& command, const Json& parameters = Json::object())
	{
		const Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}
}

namespace
{
	// Simulates a system that gives worker threads no real-time priority, for the lifetime of the object.
	struct RefuseRealtime
	{
		RefuseRealtime() { gnubase::rt::setWorkerPoolFaults({SIZE_MAX, true}); }
		~RefuseRealtime() { gnubase::rt::setWorkerPoolFaults({}); }
		RefuseRealtime(const RefuseRealtime&) = delete;
		RefuseRealtime& operator=(const RefuseRealtime&) = delete;
	};
}

TEST_CASE("audio.performance reports the load per block and thread", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json idle = run(client, "audio.performance");
	CHECK(idle.at("cycles") == 0);
	CHECK(idle.at("load") == 0.0);
	CHECK(idle.at("threads").empty());

	run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}, {"input", {{"processor", "noise"}}}});
	// Without real-time priority for workers (Linux without the privilege) only the audio thread processes.
	const size_t active =
		run(client, "audio.setProcessing", {{"threads", 3}}).at("processing").at("activeThreads").get<size_t>();
	CHECK(active >= 1);
	CHECK(active <= std::min<size_t>(3, gnubase::rt::hardwareThreads()));
	for (int i = 0; i < 8; ++i)
		run(client, "track.add", {{"type", "audio"}});
	run(client, "audio.render", {{"frames", 6400}});

	const Json measured = run(client, "audio.performance");
	CHECK(measured.at("cycles") == 100);
	CHECK(measured.at("load").get<double>() > 0.0);
	CHECK(measured.at("peak").get<double>() >= measured.at("load").get<double>());
	CHECK(measured.at("overloads").get<uint64_t>() <= 100);
	REQUIRE(measured.at("threads").size() == active);
	// A thread's time on nodes lies within the block's processing time. A thread can show 0: nodes this small can
	// finish within one tick of the clock.
	for (const Json& load : measured.at("threads"))
	{
		CHECK(load.get<double>() >= 0.0);
		CHECK(load.get<double>() <= measured.at("peak").get<double>() + 1e-9);
	}
	CHECK(measured.at("diskLoad").get<double>() >= 0.0);
	CHECK(measured.at("diskLoad").get<double>() <= 1.0);
	CHECK(measured.at("diskDropouts") == 0);
	// Reading changes nothing.
	CHECK(run(client, "audio.performance").at("cycles") == 100);

	// As on a system that gives workers no real-time priority: the audio thread is the only thread measured.
	const RefuseRealtime refuse;
	const Json serial = run(client, "audio.setProcessing", {{"threads", 3}}).at("processing");
	run(client, "audio.render", {{"frames", 640}});
	CHECK(serial.at("activeThreads") == 1);
	CHECK(run(client, "audio.performance").at("threads").size() == 1);
}

namespace
{
	// The next event called name among the messages the client has received, if any.
	std::optional<Json> takeEvent(Client& client, const std::string& name)
	{
		while (const std::optional<Message> message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message); event != nullptr && event->name == name)
				return event->data;
		return std::nullopt;
	}

	const CommandInfo* findCommand(const std::vector<CommandInfo>& commands, const std::string& name)
	{
		const auto found = std::find_if(
			commands.begin(), commands.end(), [&name](const CommandInfo& info) { return info.name == name; });
		return found != commands.end() ? &*found : nullptr;
	}
}

TEST_CASE("audio.resetPerformance starts a new measurement and tells every client", "[integration]")
{
	Engine engine;
	Client client(engine);
	Client other(engine);
	const std::vector<CommandInfo> commands = engine.commands();
	const CommandInfo* query = findCommand(commands, "audio.performance");
	const CommandInfo* reset = findCommand(commands, "audio.resetPerformance");
	REQUIRE(query != nullptr);
	REQUIRE(reset != nullptr);
	CHECK(query->query);
	CHECK(!reset->query); // it changes what every client sees
	CHECK(!client.call("audio.performance", {{"reset", true}}).ok());

	run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}, {"input", {{"processor", "noise"}}}});
	run(client, "track.add", {{"type", "audio"}});
	run(client, "audio.render", {{"frames", 6400}});
	while (other.poll())
	{
	}

	// The result is the measurement that ended.
	const Json ended = run(client, "audio.resetPerformance");
	CHECK(ended.at("cycles") == 100);
	CHECK(ended.at("peak").get<double>() > 0.0);
	const std::optional<Json> event = takeEvent(other, "audio.performanceReset");
	REQUIRE(event.has_value());
	if (event)
		CHECK(event->at("cycles") == 100);

	// With the device stopped the reset is immediate; while it runs, it takes effect with the next block.
	const Json fresh = run(client, "audio.performance");
	CHECK(fresh.at("cycles") == 0);
	CHECK(fresh.at("peak") == 0.0);
	CHECK(fresh.at("overloads") == 0);
	CHECK(fresh.at("load").get<double>() > 0.0); // the average goes on
	run(client, "audio.render", {{"frames", 640}});
	CHECK(run(client, "audio.performance").at("cycles") == 10);
}

TEST_CASE("audio.performance reports the average load, the deadline and the jitter", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json idle = run(client, "audio.performance");
	CHECK(idle.at("average") == 0.0);
	CHECK(idle.at("deadline") == 0.0); // no device
	CHECK(idle.at("jitter") == 0.0);
	CHECK(idle.at("maxJitter") == 0.0);

	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 480}, {"captureSeconds", 1}});
	CHECK(run(client, "audio.performance").at("deadline").get<double>() == Approx(0.01));
	run(client, "audio.render", {{"frames", 4800}});
	const Json measured = run(client, "audio.performance");
	CHECK(measured.at("average").get<double>() > 0.0);
	CHECK(measured.at("average").get<double>() <= measured.at("peak").get<double>());
	// An offline render's blocks don't start when a device would ask for them.
	CHECK(measured.at("maxJitter").get<double>() > 0.0);
	CHECK(measured.at("jitter").get<double>() <= measured.at("maxJitter").get<double>());

	run(client, "audio.resetPerformance");
	const Json fresh = run(client, "audio.performance");
	CHECK(fresh.at("average") == 0.0);
	CHECK(fresh.at("maxJitter") == 0.0);
}

TEST_CASE("audio.performanceHistory gives the load over time and the dropouts in it", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json none = run(client, "audio.performanceHistory");
	CHECK(none.at("next") == 0);
	CHECK(none.at("slices").empty());

	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 480}, {"captureSeconds", 10}});
	run(client, "audio.render", {{"frames", 48000}}); // a second: 20 slices of five blocks
	const Json first = run(client, "audio.performanceHistory");
	CHECK(first.at("next") == 20);
	REQUIRE(first.at("slices").size() == 20);
	for (const Json& slice : first.at("slices"))
	{
		CHECK(slice.at("seconds").get<double>() == Approx(0.05));
		CHECK(slice.at("load").get<double>() > 0.0);
		CHECK(slice.at("peak").get<double>() >= slice.at("load").get<double>());
	}

	// Later only what is new, with the dropouts the driver reports, counted on across resets and devices.
	run(client, "audio.simulateOverload");
	run(client, "audio.resetPerformance");
	run(client, "audio.render", {{"frames", 2400}});
	const Json second = run(client, "audio.performanceHistory", {{"since", 20}});
	CHECK(second.at("next") == 21);
	REQUIRE(second.at("slices").size() == 1);
	CHECK(second.at("slices").at(0).at("overloads").get<int>() >= 1);
	CHECK(run(client, "audio.performanceHistory", {{"since", 21}}).at("slices").empty());

	// A dropout that the driver reports before it asks for a reset is in the first slice after it.
	run(client, "audio.simulateOverload");
	run(client, "audio.reset");
	run(client, "audio.render", {{"frames", 2400}});
	const Json reset = run(client, "audio.performanceHistory", {{"since", 21}});
	REQUIRE(reset.at("slices").size() == 1);
	CHECK(reset.at("slices").at(0).at("overloads").get<int>() >= 1);

	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 4800}, {"captureSeconds", 1}});
	run(client, "audio.render", {{"frames", 9600}});
	const Json device = run(client, "audio.performanceHistory", {{"since", 22}});
	CHECK(device.at("next") == 24); // a slice for each of the longer blocks
	CHECK(device.at("slices").size() == 2);
}

namespace
{
	// A plugin whose blocks take a millisecond at least, with a latency.
	class BusyPlugin final : public gnubase::plugin::Plugin, public gnubase::plugin::Latency
	{
	public:
		explicit BusyPlugin(std::string id) { m_descriptor.id = std::move(id); }

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& /*process*/) noexcept override
		{
			const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
			while (std::chrono::steady_clock::now() < end)
			{
			}
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Latency>(this, id);
		}
		uint32_t latency() const override { return 64; }

	private:
		gnubase::plugin::Descriptor m_descriptor;
	};
}

TEST_CASE("plugin.performance reports the load of each plugin with its track", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return std::make_unique<BusyPlugin>(plugin); });
	const auto know = [&engine](const char* id, const char* name, const char* feature)
	{
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = id;
		descriptor.format = "test";
		descriptor.name = name;
		descriptor.vendor = "GNUbase";
		descriptor.features = {feature};
		engine.pluginManager().noteLoaded({descriptor.id, "", descriptor.vendor}, descriptor);
	};
	know("test:busyeffect", "Busy Effect", "audio-effect");
	know("test:busyinstrument", "Busy Instrument", "instrument");
	CHECK(run(client, "plugin.performance").at("plugins").empty());

	const Json effectTrack = run(client, "track.add", {{"type", "audio"}, {"name", "Guitar"}});
	const Json instrumentTrack = run(client, "track.add", {{"type", "instrument"}, {"name", "Keys"}});
	const Json channel = effectTrack.at("channel").at("id");
	const Json keys = instrumentTrack.at("channel").at("id");
	const Json project = run(client, "project.get");
	const Json* mainBus = nullptr;
	for (const Json& bus : project.at("busses"))
		if (bus.at("direction") == "output")
			mainBus = &bus;
	REQUIRE(mainBus != nullptr);
	run(client, "channel.set", {{"channel", keys}, {"instrument", "test:busyinstrument"}});
	const auto insert = [&client](const Json& owner)
	{
		return run(client, "plugin.insert", {{"channel", owner}, {"plugin", "test:busyeffect"}})
			.at("slot")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t slot = insert(channel);
	const uint64_t busSlot = insert(mainBus->at("id"));
	CHECK(run(client, "plugin.performance").at("plugins").empty()); // without a device none processes

	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 480}, {"captureSeconds", 1}});
	gnubase::test::waitForPlugin(client, slot);
	gnubase::test::waitForPlugin(client, busSlot);
	gnubase::test::waitForInstrument(client, keys);
	run(client, "audio.render", {{"frames", 4800}});
	const auto entry = [&client](uint64_t of)
	{
		const Json plugins = run(client, "plugin.performance").at("plugins");
		CHECK(plugins.size() == 3);
		for (const Json& plugin : plugins)
			if (plugin.at("slot") == of)
				return plugin;
		return Json();
	};
	const Json effect = entry(slot);
	REQUIRE(effect.is_object());
	CHECK(effect.at("channel") == channel);
	CHECK(effect.at("track") == effectTrack.at("track").at("id"));
	CHECK(effect.at("trackName") == "Guitar");
	CHECK(effect.at("plugin") == "test:busyeffect");
	CHECK(effect.at("name") == "Busy Effect");
	CHECK(effect.at("instrument") == false);
	CHECK(effect.at("peak").get<double>() >= 0.1); // a millisecond of a block's ten
	CHECK(effect.at("load").get<double>() > 0.0);
	CHECK(effect.at("load").get<double>() <= effect.at("peak").get<double>());
	const Json instrument = entry(keys.get<uint64_t>());
	REQUIRE(instrument.is_object());
	CHECK(instrument.at("channel") == keys);
	CHECK(instrument.at("trackName") == "Keys");
	CHECK(instrument.at("name") == "Busy Instrument");
	CHECK(instrument.at("instrument") == true);
	CHECK(instrument.at("peak").get<double>() >= 0.1);
	const Json bus = entry(busSlot);
	REQUIRE(bus.is_object());
	CHECK(bus.at("channel") == mainBus->at("id"));
	CHECK(bus.at("track") == 0);
	CHECK(bus.at("trackName") == mainBus->at("name"));

	run(client, "audio.resetPerformance");
	CHECK(entry(slot).at("peak") == 0.0);
	CHECK(entry(slot).at("load").get<double>() > 0.0); // the average goes on
}

TEST_CASE("audio.performance counts what was silent as it wasn't processed ahead in time", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return std::make_unique<BusyPlugin>(plugin); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:busyeffect";
	descriptor.format = "test";
	descriptor.name = "Busy Effect";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"audio-effect"};
	engine.pluginManager().noteLoaded({descriptor.id, "", descriptor.vendor}, descriptor);
	// The plugin takes a millisecond for a block of two thirds of one, so its thread is always late.
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 32}, {"captureSeconds", 1}});
	run(client, "settings.set", {{"key", "audio.prefetch"}, {"value", "low"}});
	const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
	const Json slot =
		run(client, "plugin.insert", {{"channel", channel}, {"plugin", descriptor.id}}).at("slot").at("id");
	gnubase::test::waitForPlugin(client, slot);
	REQUIRE(run(client, "audio.get").at("prefetch").at("channels") == 1);
	const auto dropouts = [&client] { return run(client, "audio.performance").at("prefetchDropouts").get<uint64_t>(); };
	CHECK(dropouts() == 0);
	run(client, "transport.play");
	run(client, "audio.start");
	const auto inSlices = [&client]
	{
		uint64_t sum = 0;
		const Json history = run(client, "audio.performanceHistory");
		for (const Json& slice : history.at("slices"))
			sum += slice.at("prefetchDropouts").get<uint64_t>();
		return sum;
	};
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (inSlices() == 0 && std::chrono::steady_clock::now() < end)
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	run(client, "audio.stop");
	REQUIRE(inSlices() > 0);
	// A slice's worth of blocks, in which nothing is late, fills the one that the device left open.
	run(client, "audio.render", {{"frames", 2400}});
	const uint64_t counted = dropouts();
	CHECK(inSlices() == counted);
	CHECK(run(client, "audio.get").at("prefetch").at("dropouts") == counted);

	// A reset starts over, and the next measurement doesn't get the old ones again.
	CHECK(run(client, "audio.resetPerformance").at("prefetchDropouts") == counted);
	CHECK(dropouts() == 0);
	run(client, "audio.render", {{"frames", 320}});
	CHECK(dropouts() == 0);
}

TEST_CASE("plugin.performance leaves out plugins that don't process, and a reset reaches them too", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
									  gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return std::make_unique<BusyPlugin>(plugin); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:busyeffect";
	descriptor.format = "test";
	descriptor.name = "Busy Effect";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"audio-effect"};
	engine.pluginManager().noteLoaded({descriptor.id, "", descriptor.vendor}, descriptor);
	const auto setDevice = [&client](int blockSize)
	{ run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", blockSize}, {"captureSeconds", 1}}); };
	const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
	const Json slot =
		run(client, "plugin.insert", {{"channel", channel}, {"plugin", descriptor.id}}).at("slot").at("id");
	setDevice(480);
	gnubase::test::waitForPlugin(client, slot);
	const auto plugins = [&client] { return run(client, "plugin.performance").at("plugins"); };
	const auto render = [&client] { run(client, "audio.render", {{"frames", 4800}}); };
	render();
	REQUIRE(plugins().size() == 1);
	CHECK(plugins().at(0).at("peak").get<double>() >= 0.1);

	// Deactivated during a reset, it comes back without its old peak.
	run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	gnubase::test::waitForPlugin(client, slot, "inactive");
	CHECK(plugins().empty());
	run(client, "audio.resetPerformance");
	run(client, "plugin.set", {{"slot", slot}, {"active", true}});
	gnubase::test::waitForPlugin(client, slot);
	REQUIRE(plugins().size() == 1);
	CHECK(plugins().at(0).at("peak") == 0.0);

	// Latency constraining takes it out of the channel, where it costs nothing.
	render();
	CHECK(plugins().at(0).at("peak").get<double>() >= 0.1);
	run(client, "channel.set", {{"channel", channel}, {"recordEnable", true}});
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	CHECK(plugins().empty());
	run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", false}});
	CHECK(plugins().size() == 1);

	// The driver's reset goes on with the measurement, so the plugin that a dropout came from still shows.
	render();
	const Json before = plugins();
	REQUIRE(before.size() == 1);
	CHECK(before.at(0).at("peak").get<double>() >= 0.1);
	run(client, "audio.reset");
	gnubase::test::waitForPlugin(client, slot);
	REQUIRE(plugins().size() == 1);
	CHECK(plugins().at(0).at("peak") == before.at(0).at("peak"));

	// New processing threads and a new device start everything over.
	run(client, "audio.setProcessing", {{"threads", 1}});
	CHECK(plugins().at(0).at("peak") == 0.0);
	render();
	CHECK(plugins().at(0).at("peak").get<double>() >= 0.1);
	setDevice(960);
	gnubase::test::waitForPlugin(client, slot);
	REQUIRE(plugins().size() == 1);
	CHECK(plugins().at(0).at("peak") == 0.0);
}

TEST_CASE("audio.performance starts over with a new device or new processing threads", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}, {"input", {{"processor", "noise"}}}});
	run(client, "audio.setProcessing", {{"threads", 2}});
	run(client, "track.add", {{"type", "audio"}});
	run(client, "track.add", {{"type", "audio"}});
	run(client, "audio.render", {{"frames", 6400}});
	REQUIRE(run(client, "audio.performance").at("cycles") == 100);

	// The old device's numbers don't stay up while the new one hasn't processed a block.
	run(client, "audio.setDevice", {{"blockSize", 128}, {"captureSeconds", 1}});
	const Json device = run(client, "audio.performance");
	CHECK(device.at("cycles") == 0);
	CHECK(device.at("load") == 0.0);
	CHECK(device.at("peak") == 0.0);
	CHECK(device.at("overloads") == 0);
	CHECK(device.at("threads").empty());

	// Nor do the old threads' averages when the number of threads changes.
	run(client, "audio.render", {{"frames", 1280}});
	REQUIRE(run(client, "audio.performance").at("cycles") == 10);
	run(client, "audio.setProcessing", {{"threads", 1}});
	const Json processing = run(client, "audio.performance");
	CHECK(processing.at("cycles") == 0);
	CHECK(processing.at("load") == 0.0);
	CHECK(processing.at("threads").empty());
}

TEST_CASE("audio.performance reports how far the disk streams have run empty", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "long.wav").u8string();
	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.samples.assign(size_t{2} * 48000 * 4, 0.1f);
	gnubase::test::writeWav(path, audio);

	Engine engine;
	Client client(engine);
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const Json media = run(client, "media.add", {{"path", path}});
	const Json clip = run(client, "clip.add", {{"media", media.at("media").at("id")}});
	run(client, "audioEvent.add",
		{{"track", track.at("track").at("id")}, {"clip", clip.at("clip").at("id")}, {"position", 0}});
	run(client, "audio.setDevice", {{"blockSize", 256}, {"captureSeconds", 1}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 48000}});

	// Offline rendering waits for full streams before every block, so the last block left one block's worth empty
	// at most.
	const Json performance = run(client, "audio.performance");
	CHECK(performance.at("diskLoad").get<double>() >= 0.0);
	CHECK(performance.at("diskLoad").get<double>() < 0.5);
	CHECK(performance.at("diskDropouts") == 0);
}

TEST_CASE("audio.performance counts the disk's dropouts since the last reset", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "short.wav").u8string();
	gnubase::test::Audio audio;
	audio.channels = 1;
	audio.samples.assign(48000, 0.1f);
	gnubase::test::writeWav(path, audio);

	// 32 events in a block, twice as many as a track has streams for: those without one are silent.
	Engine engine;
	Client client(engine);
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media = run(client, "media.add", {{"path", path}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	for (int i = 0; i < 32; ++i)
		run(client, "audioEvent.add",
			{{"track", track}, {"clip", clip}, {"position", i * 256}, {"length", 256}, {"offset", i * 1024}});
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 8192}, {"captureSeconds", 1}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 8192}});
	const auto missed = run(client, "audio.performance").at("diskDropouts").get<int64_t>();
	CHECK(missed > 0);

	// The result has the measurement that ended. What a session has lost altogether stays in audio.get.
	CHECK(run(client, "audio.resetPerformance").at("diskDropouts") == missed);
	CHECK(run(client, "audio.performance").at("diskDropouts") == 0);
	CHECK(run(client, "audio.get").at("playbackDropouts") == missed);

	// A new device starts over too, and audio.reset doesn't.
	run(client, "transport.locate", {{"position", 0}});
	run(client, "audio.render", {{"frames", 8192}});
	const auto again = run(client, "audio.performance").at("diskDropouts").get<int64_t>();
	CHECK(again > 0);
	run(client, "audio.reset");
	CHECK(run(client, "audio.performance").at("diskDropouts") == again);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 512}, {"captureSeconds", 1}});
	CHECK(run(client, "audio.performance").at("diskDropouts") == 0);
}

TEST_CASE("a device counts the overloads its driver reports from when it opens", "[unit]")
{
	gnubase::audio::DummyDevice device(gnubase::audio::DeviceFormat{}, 0);
	CHECK(device.overloads() == 0);
	device.reportOverload();
	device.reportOverload();
	CHECK(device.overloads() == 2);
	CHECK(gnubase::audio::DummyDevice(gnubase::audio::DeviceFormat{}, 0).overloads() == 0);
}

TEST_CASE("audio.performance counts simulated device overloads and reports the block size", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json none = run(client, "audio.performance");
	CHECK(none.at("blockSize") == 0);
	CHECK(none.at("deviceOverloads") == 0);
	CHECK(!client.call("audio.simulateOverload").ok()); // there is no device

	run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}});
	CHECK(run(client, "audio.performance").at("blockSize") == 64);
	run(client, "audio.simulateOverload");
	const Json simulated = run(client, "audio.simulateOverload");
	CHECK(simulated.at("deviceOverloads") == 2);
	CHECK(simulated.at("overloads") == 2);

	// They add to the blocks over their time, which offline rendering of an empty project hardly has.
	run(client, "audio.render", {{"frames", 640}});
	const Json rendered = run(client, "audio.performance");
	CHECK(rendered.at("deviceOverloads") == 2);
	CHECK(rendered.at("overloads").get<uint64_t>() >= 2);

	// A reset starts the count over, and so does a new device.
	CHECK(run(client, "audio.resetPerformance").at("deviceOverloads") == 2);
	const Json reset = run(client, "audio.performance");
	CHECK(reset.at("deviceOverloads") == 0);
	CHECK(reset.at("overloads") == 0);
	run(client, "audio.simulateOverload");
	CHECK(run(client, "audio.performance").at("deviceOverloads") == 1);
	run(client, "audio.setDevice", {{"blockSize", 128}, {"captureSeconds", 1}});
	const Json device = run(client, "audio.performance");
	CHECK(device.at("deviceOverloads") == 0);
	CHECK(device.at("blockSize") == 128);

	// Also while the device runs.
	run(client, "audio.start");
	run(client, "audio.simulateOverload");
	CHECK(run(client, "audio.performance").at("deviceOverloads") == 1);
	run(client, "audio.stop");
}

TEST_CASE("audio.reset keeps the performance measurement and counts only the dropout that set it off", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}});
	run(client, "audio.simulateOverload");
	run(client, "audio.render", {{"frames", 640}});
	const Json before = run(client, "audio.performance");
	REQUIRE(before.at("cycles") == 10);

	// The reference manual, p. 1589: a restart for excessive processing delay is a dropout. Drivers that lose sync
	// report it before they ask for the reset, so it counts once.
	run(client, "audio.simulateOverload");
	run(client, "audio.reset");
	const Json after = run(client, "audio.performance");
	CHECK(after.at("deviceOverloads") == 2);
	CHECK(after.at("overloads") == before.at("overloads").get<uint64_t>() + 1);
	CHECK(after.at("cycles") == 10);
	CHECK(after.at("peak") == before.at("peak"));

	// A restart after a settings change is none, also while the device runs; the new device's dropouts add up.
	run(client, "audio.reset");
	run(client, "audio.simulateOverload");
	run(client, "audio.render", {{"frames", 640}});
	const Json more = run(client, "audio.performance");
	CHECK(more.at("deviceOverloads") == 3);
	CHECK(more.at("cycles") == 20);
	run(client, "audio.start");
	run(client, "audio.reset");
	CHECK(run(client, "audio.get").at("running") == true);
	CHECK(run(client, "audio.performance").at("deviceOverloads") == 3);
	run(client, "audio.stop");

	// The device following the project's sample rate is a settings change too.
	const Json stopped = run(client, "audio.performance");
	run(client, "project.set", {{"sampleRate", 44100.0}});
	REQUIRE(run(client, "audio.get").at("device").at("sampleRate") == 44100.0);
	const Json followed = run(client, "audio.performance");
	CHECK(followed.at("deviceOverloads") == 3);
	CHECK(followed.at("cycles") == stopped.at("cycles"));

	// Resetting the measurement or choosing a device starts over.
	CHECK(run(client, "audio.resetPerformance").at("deviceOverloads") == 3);
	CHECK(run(client, "audio.performance").at("deviceOverloads") == 0);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}});
	const Json fresh = run(client, "audio.performance");
	CHECK(fresh.at("deviceOverloads") == 0);
	CHECK(fresh.at("cycles") == 0);
}
