// SPDX-License-Identifier: GPL-3.0-or-later
// Delay compensation across the processing graph (#71, reference manual p. 994): a plugin's latency on one path delays
// the other paths into the node they merge at, so the main mix sums them sample-aligned, and the output is the same
// for any number of processing threads.
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/plugins/pluginslot.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "plugin/extensions.h"
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace gnubase;
using namespace gnubase::engine;

namespace
{
	constexpr int64_t g_frames = 1024;
	constexpr uint32_t g_limiterLatency = 48; // the limiter's 1 ms look-ahead at 48 kHz

	// How the two monitored tracks reach the main mix.
	enum class Route : uint8_t
	{
		Direct,    // both tracks play into the main mix
		Group,     // both play into a group channel, which plays into the main mix
		Effect,    // the first track sends to an effect channel; the second plays into the main mix
		EffectPre, // the same, with a pre-fader send
	};

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	ObjectId addMonitoredTrack(Client& client)
	{
		const ObjectId channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
		return channel;
	}

	void insertLimiter(Client& client, ObjectId channel)
	{
		const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:limiter"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
		gnubase::test::waitForPlugin(client, slot);
	}

	// The same sine on both device inputs through two monitored tracks, rendered offline and captured at the main mix.
	// With limiter, a transparent limiter (the sine stays below its ceiling) delays the audio on one path by its
	// look-ahead; the graph must delay the other paths into the node they merge at by as much.
	std::vector<float> render(Route route, bool limiter, int threads)
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		const ObjectId first = addMonitoredTrack(client);
		const ObjectId second = addMonitoredTrack(client);
		switch (route)
		{
		case Route::Direct:
			if (limiter)
				insertLimiter(client, second);
			break;
		case Route::Group:
		{
			const ObjectId group = run(client, "track.add", {{"type", "group"}}).at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", first}, {"output", group}});
			run(client, "channel.set", {{"channel", second}, {"output", group}});
			if (limiter)
				insertLimiter(client, first);
			break;
		}
		case Route::Effect:
		case Route::EffectPre:
		{
			const ObjectId effect =
				run(client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>();
			const Json send = {{"send", 1}, {"destination", effect}, {"on", true}, {"level", 0.0},
				{"preFader", route == Route::EffectPre}};
			run(client, "channel.set", {{"channel", first}, {"sends", Json::array({send})}});
			if (limiter)
				insertLimiter(client, effect);
			break;
		}
		}
		run(client, "audio.setProcessing", {{"threads", threads}});
		run(client, "audio.render", {{"frames", g_frames}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", g_frames}})
			.at("samples")
			.get<std::vector<float>>();
	}

	bool silent(const std::vector<float>& samples, size_t begin, size_t end)
	{
		return std::all_of(samples.begin() + static_cast<ptrdiff_t>(begin),
			samples.begin() + static_cast<ptrdiff_t>(end), [](float sample) { return sample == 0.0f; });
	}

	// Two monitored tracks with the same sine, one through the limiter. Plays for a while, then (with rebuild) changes
	// the graph on an unrelated track, which builds a new processing graph while the audio plays, and keeps playing.
	std::vector<float> renderAcrossRebuild(int threads, bool rebuild)
	{
		constexpr int64_t block = 64;
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", block}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		addMonitoredTrack(client);
		const ObjectId second = addMonitoredTrack(client);
		insertLimiter(client, second);
		run(client, "audio.setProcessing", {{"threads", threads}});
		run(client, "audio.render", {{"frames", 4 * block}});
		if (rebuild)
		{
			// A send on an unrelated track changes the graph without touching either monitored path.
			const ObjectId unrelated =
				run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
			const ObjectId effect =
				run(client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>();
			run(client, "channel.set",
				{{"channel", unrelated},
					{"sends", Json::array({{{"send", 1}, {"destination", effect}, {"on", true}, {"level", 0.0}}})}});
		}
		run(client, "audio.render", {{"frames", 8 * block}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 12 * block}})
			.at("samples")
			.get<std::vector<float>>();
	}
}

TEST_CASE("a plugin's latency on one path is compensated where the paths merge", "[integration]")
{
	for (const Route route : {Route::Direct, Route::Group, Route::Effect, Route::EffectPre})
	{
		CAPTURE(static_cast<int>(route));
		const std::vector<float> plain = render(route, false, 1);
		const std::vector<float> compensated = render(route, true, 1);
		REQUIRE(plain.size() == g_frames);
		REQUIRE(compensated.size() == g_frames);

		// The limiter delays everything by its look-ahead: before that, the mix is silent, and from then on it is
		// the uncompensated mix, sample for sample.
		CHECK(silent(compensated, 0, g_limiterLatency));
		CHECK(!silent(plain, g_frames / 2, g_frames));
		for (int64_t frame = g_limiterLatency; frame < g_frames; ++frame)
			CHECK(compensated[static_cast<size_t>(frame)] == plain[static_cast<size_t>(frame - g_limiterLatency)]);

		// And the output doesn't depend on how many threads process the graph.
		CHECK(render(route, true, 8) == compensated);
	}
}

TEST_CASE("a graph rebuilt while playing keeps the compensated path's delay line", "[integration]")
{
	for (const int threads : {1, 8})
	{
		CAPTURE(threads);
		const std::vector<float> reference = renderAcrossRebuild(threads, false);
		const std::vector<float> rebuilt = renderAcrossRebuild(threads, true);
		REQUIRE(reference.size() == rebuilt.size());
		// The unrelated send doesn't change the mix, and the delayed path doesn't drop out for its delay length.
		for (size_t frame = 0; frame < reference.size(); ++frame)
			CHECK(rebuilt[frame] == reference[frame]);
	}
}

#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	// Watches what the latency reporter asks of its host: a restart after a latency change, and the latency it reports
	// when it is activated again.
	class LatencyHost final : public plugin::Host, public plugin::HostLatency
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override { return plugin::provide<plugin::HostLatency>(this, id); }
		void latencyChanged() override { ++latencyChanges; }

		int restarts = 0;
		int latencyChanges = 0;
	};

	// The same input reaches the output directly and through a plugin slot, so the graph delays the direct path by the
	// slot's latency and the output sums the input twice, aligned.
	graph::GraphDesc parallelPaths(const std::shared_ptr<graph::Processor>& slot)
	{
		graph::GraphDesc desc;
		desc.nodes = {{graph::NodeKind::InputBus, 0, ChannelFormat::Stereo, nullptr},
			{graph::NodeKind::PluginSlot, 0, ChannelFormat::Stereo, slot},
			{graph::NodeKind::OutputBus, 0, ChannelFormat::Stereo, nullptr}};
		desc.audio = {{0, 1}, {0, 2}, {1, 2}};
		return desc;
	}
}

TEST_CASE("a slot's reported latency aligns parallel paths and a changed latency rebuilds the graph", "[integration]")
{
	constexpr uint32_t block = 64;
	constexpr uint32_t initialLatency = 64; // the latency reporter's default
	constexpr uint32_t changedLatency = 128;

	LatencyHost host;
	std::unique_ptr<plugin::Plugin> made = testformat::createTestPlugin("test:latency", host);
	REQUIRE(made != nullptr);
	REQUIRE(made->init());
	auto slot = std::make_shared<plugins::PluginSlot>(std::move(made));

	uint32_t frame = 0;
	const auto fill = [&frame](const graph::CompiledGraph& compiled)
	{
		for (uint32_t i = 0; i < block; ++i)
		{
			compiled.audio(0)[0][i] = static_cast<float>(frame + i + 1);
			compiled.audio(0)[1][i] = -static_cast<float>(frame + i + 1);
		}
	};
	// The input reaches the output twice, delayed by latency from the graph's origin: before that, nothing arrived.
	const auto check = [](const graph::CompiledGraph& compiled, uint32_t origin, uint32_t latency, uint32_t start)
	{
		for (uint32_t i = 0; i < block; ++i)
		{
			const uint32_t at = start + i;
			const float value = at >= origin + latency ? 2.0f * static_cast<float>(at - latency + 1) : 0.0f;
			CHECK(compiled.audio(2)[0][i] == value);
			CHECK(compiled.audio(2)[1][i] == -value);
		}
	};

	// The plugin slot is on one of the two paths, and its latency, which it reports when activated, reaches the
	// compile: the direct path gets a delay line of the same length.
	const graph::CompiledGraph compiled(parallelPaths(slot), 48000.0, block);
	CHECK(slot->latency() == initialLatency);
	CHECK(compiled.pathLatency(1) == initialLatency);
	CHECK(compiled.pathLatency(2) == initialLatency);
	CHECK(host.latencyChanges == 1); // reported while the graph activated it
	for (uint32_t start = 0; start < 3 * block; start += block)
	{
		fill(compiled);
		compiled.process(block);
		check(compiled, 0, initialLatency, start);
		frame += block;
	}

	// A new latency set while it plays reaches the plugin as a parameter change, which asks for a restart; the new
	// latency applies when it is activated again.
	slot->setParameters({{1, changedLatency}});
	fill(compiled);
	compiled.process(block);
	frame += block;
	CHECK(host.restarts == 1);
	CHECK(slot->latency() == initialLatency); // until the restart
	slot->deactivate();
	REQUIRE(slot->activate(48000.0, block));
	CHECK(slot->latency() == changedLatency);
	CHECK(host.latencyChanges == 2);

	// The rebuilt graph reads the new latency and sizes its delay lines anew. Its rings start from silence, so the
	// two paths carry input only once the longer delay has filled.
	const uint32_t origin = frame;
	const graph::CompiledGraph rebuilt(parallelPaths(slot), 48000.0, block);
	CHECK(rebuilt.pathLatency(1) == changedLatency);
	CHECK(rebuilt.pathLatency(2) == changedLatency);
	for (uint32_t start = origin; start < origin + (6 * block); start += block)
	{
		fill(rebuilt);
		rebuilt.process(block);
		check(rebuilt, origin, changedLatency, start);
		frame += block;
	}
}
#endif
