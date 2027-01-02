// SPDX-License-Identifier: GPL-3.0-or-later
// Delay compensation across the processing graph and in renders (#71, #760, reference manual p. 994): a plugin's
// latency on one path delays the other paths into the node they merge at, so the main mix sums them sample-aligned
// and the output is the same for any number of processing threads; mixdown exports, render in place and freeze skip
// the latency of their paths so their files line up with the project timeline.
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/pluginslot.h"
#include "engine/processors/builtinplugin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "plugin/extensions.h"
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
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

namespace
{
	// Two monitored tracks with the same sine, one through the limiter, play into the main mix or a group channel.
	// With insert, a bypassed effect comes on what they play into while the audio plays, its only one, and goes again.
	std::vector<float> renderAcrossInsert(int threads, bool group, bool insert)
	{
		constexpr int64_t block = 64;
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", block}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		const ObjectId first = addMonitoredTrack(client);
		const ObjectId second = addMonitoredTrack(client);
		insertLimiter(client, second);
		ObjectId owner = 0;
		if (group)
		{
			owner = run(client, "track.add", {{"type", "group"}}).at("channel").at("id").get<ObjectId>();
			for (const ObjectId channel : {first, second})
				run(client, "channel.set", {{"channel", channel}, {"output", owner}});
		}
		else
		{
			owner = run(client, "project.get").at("channels").at(0).at("output").get<ObjectId>();
		}
		run(client, "audio.setProcessing", {{"threads", threads}});
		run(client, "audio.render", {{"frames", 8 * block}});
		ObjectId slot = 0;
		if (insert)
		{
			slot = run(client, "plugin.insert", {{"channel", owner}, {"plugin", "builtin:gainPan"}})
					   .at("slot")
					   .at("id")
					   .get<ObjectId>();
			run(client, "plugin.set", {{"slot", slot}, {"bypass", true}});
			gnubase::test::waitForPlugin(client, slot);
		}
		run(client, "audio.render", {{"frames", 8 * block}});
		if (insert)
			run(client, "plugin.remove", {{"slot", slot}});
		run(client, "audio.render", {{"frames", 8 * block}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 24 * block}})
			.at("samples")
			.get<std::vector<float>>();
	}
}

TEST_CASE(
	"the first insert on an output bus or a group channel, added and removed while playing, keeps the delay lines",
	"[integration]")
{
	for (const bool group : {false, true})
		for (const int threads : {1, 8})
		{
			CAPTURE(group, threads);
			const std::vector<float> reference = renderAcrossInsert(threads, group, false);
			REQUIRE(!silent(reference, reference.size() / 3, reference.size()));
			CHECK(renderAcrossInsert(threads, group, true) == reference);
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

namespace
{
	// How the delayed track reaches the main mix.
	enum class Delayed : uint8_t
	{
		Output, // by its output
		Group,  // through a group channel
		Send,   // by its output and a post-fader send to an effect channel
		Routes, // by its output and a direct route to a group channel
	};

	// Two monitored tracks with the same sine, the second one through the limiter, so the first is delayed. With
	// change, bypassed post-fader inserts are added, moved and removed on the first while the audio plays.
	std::vector<float> renderAcrossPostFaderInserts(int threads, Delayed path, bool change)
	{
		constexpr int64_t block = 64;
		constexpr int64_t blocks = 4; // between two changes: longer than the limiter's look-ahead
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", block}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		const ObjectId track = addMonitoredTrack(client);
		const ObjectId late = addMonitoredTrack(client);
		run(client, "channel.set", {{"channel", track}, {"preFaderSlots", 0}});
		insertLimiter(client, late);
		if (path != Delayed::Output)
		{
			const ObjectId other = run(client, "track.add", {{"type", path == Delayed::Send ? "effect" : "group"}})
									   .at("channel")
									   .at("id")
									   .get<ObjectId>();
			if (path == Delayed::Send)
				run(client, "channel.set",
					{{"channel", track},
						{"sends", Json::array({{{"send", 1}, {"destination", other}, {"on", true}, {"level", 0.0}}})}});
			else if (path == Delayed::Routes)
				run(client, "channel.set",
					{{"channel", track},
						{"directRouting",
							{{"summing", true},
								{"routes", Json::array({{{"slot", 2}, {"destination", other}, {"active", true}}})}}}});
			else
				run(client, "channel.set", {{"channel", track}, {"output", other}});
			if (path != Delayed::Output)
				run(client, "channel.set", {{"channel", late}, {"output", other}});
		}
		run(client, "audio.setProcessing", {{"threads", threads}});

		std::array<ObjectId, 2> slots{};
		const auto play = [&] { run(client, "audio.render", {{"frames", blocks * block}}); };
		play();
		for (ObjectId& slot : slots)
		{
			if (change)
			{
				slot = run(client, "plugin.insert", {{"channel", track}, {"plugin", "builtin:gainPan"}})
						   .at("slot")
						   .at("id")
						   .get<ObjectId>();
				run(client, "plugin.set", {{"slot", slot}, {"bypass", true}});
				gnubase::test::waitForPlugin(client, slot);
				CHECK(run(client, "plugin.get", {{"slot", slot}}).at("slot").at("preFader") == false);
			}
			play();
		}
		if (change)
			run(client, "plugin.move", {{"slot", slots[0]}, {"index", 1}});
		play();
		for (const ObjectId slot : slots)
		{
			if (change)
				run(client, "plugin.remove", {{"slot", slot}});
			play();
		}
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 6 * blocks * block}})
			.at("samples")
			.get<std::vector<float>>();
	}
}

TEST_CASE("post-fader inserts changed on a delayed track while playing change no sample", "[integration]")
{
	for (const Delayed path : {Delayed::Output, Delayed::Group, Delayed::Send, Delayed::Routes})
	{
		const std::vector<float> reference = renderAcrossPostFaderInserts(1, path, false);
		REQUIRE(!silent(reference, reference.size() / 2, reference.size()));
		for (const int threads : {1, 8})
		{
			CAPTURE(static_cast<int>(path), threads);
			CHECK(renderAcrossPostFaderInserts(threads, path, true) == reference);
		}
	}
}

namespace
{
	// A monitored track with the sine plays into the main mix, with a limiter in its slot if limiter is set; another
	// one plays into a spare output bus on the device's third and fourth outputs. Returns both outputs.
	std::array<std::vector<float>, 2> renderTwoOutputs(bool limiter, int threads)
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 2}, {"outputChannels", 4},
				{"captureSeconds", 1}, {"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		const ObjectId spare = run(client, "bus.add",
			{{"direction", "output"}, {"format", "stereo"}, {"ports", Json::array({"Output 3", "Output 4"})}})
								   .at("bus")
								   .at("id")
								   .get<ObjectId>();
		const ObjectId main = addMonitoredTrack(client);
		const ObjectId other = addMonitoredTrack(client);
		run(client, "channel.set", {{"channel", other}, {"output", spare}});
		if (limiter)
			insertLimiter(client, main);
		run(client, "audio.setProcessing", {{"threads", threads}});
		run(client, "audio.render", {{"frames", g_frames}});
		const auto capture = [&client](int channel)
		{
			return run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", g_frames}})
				.at("samples")
				.get<std::vector<float>>();
		};
		return {capture(0), capture(2)};
	}
}

TEST_CASE("a plugin's latency on the main mix delays the other output busses as well", "[integration]")
{
	const auto plain = renderTwoOutputs(false, 1);
	const auto compensated = renderTwoOutputs(true, 1);
	REQUIRE(plain[1].size() == g_frames);
	REQUIRE(!silent(plain[1], g_frames / 2, g_frames));

	// The main mix is late by the limiter's look-ahead, and so is the spare bus, which has no latency of its own: its
	// first frames are silent and it plays what it played before, the look-ahead later.
	for (const size_t output : {size_t{0}, size_t{1}})
	{
		CAPTURE(output);
		CHECK(silent(compensated[output], 0, g_limiterLatency));
		for (int64_t frame = g_limiterLatency; frame < g_frames; ++frame)
			CHECK(compensated[output][static_cast<size_t>(frame)] ==
				plain[output][static_cast<size_t>(frame - g_limiterLatency)]);
	}
	CHECK(renderTwoOutputs(true, 8) == compensated);
}

namespace
{
	// The main mix is late by a limiter on its track, so the spare output bus is delayed to it. With change, bypassed
	// inserts are added, swapped and removed on the spare bus while the audio plays. Returns the spare bus's output.
	std::vector<float> renderAcrossSpareInserts(int threads, int preFaderSlots, bool change)
	{
		constexpr int64_t block = 64;
		constexpr int64_t blocks = 4; // between two changes: longer than the limiter's look-ahead
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", block}, {"inputChannels", 2}, {"outputChannels", 4},
				{"captureSeconds", 1}, {"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		const ObjectId spare = run(client, "bus.add",
			{{"direction", "output"}, {"format", "stereo"}, {"ports", Json::array({"Output 3", "Output 4"})}})
								   .at("bus")
								   .at("id")
								   .get<ObjectId>();
		run(client, "bus.set", {{"bus", spare}, {"preFaderSlots", preFaderSlots}});
		const ObjectId main = addMonitoredTrack(client);
		const ObjectId other = addMonitoredTrack(client);
		run(client, "channel.set", {{"channel", other}, {"output", spare}});
		insertLimiter(client, main);
		run(client, "audio.setProcessing", {{"threads", threads}});

		const auto insert = [&]
		{
			const ObjectId slot = run(client, "plugin.insert", {{"channel", spare}, {"plugin", "builtin:gainPan"}})
									  .at("slot")
									  .at("id")
									  .get<ObjectId>();
			run(client, "plugin.set", {{"slot", slot}, {"bypass", true}});
			gnubase::test::waitForPlugin(client, slot);
			return slot;
		};
		const auto play = [&] { run(client, "audio.render", {{"frames", blocks * block}}); };
		std::array<ObjectId, 2> slots{};
		play();
		if (change)
			slots[0] = insert();
		play();
		if (change)
			slots[1] = insert();
		play();
		if (change)
			run(client, "plugin.move", {{"slot", slots[0]}, {"index", 1}});
		play();
		for (const ObjectId slot : slots)
		{
			if (change)
				run(client, "plugin.remove", {{"slot", slot}});
			play();
		}
		return run(client, "audio.capture", {{"channel", 2}, {"start", 0}, {"frames", 6 * blocks * block}})
			.at("samples")
			.get<std::vector<float>>();
	}
}

TEST_CASE("inserts changed while playing on an output bus that waits for a later one leave no gap", "[integration]")
{
	for (const int preFaderSlots : {16, 1})
		for (const int threads : {1, 8})
		{
			CAPTURE(preFaderSlots, threads);
			const std::vector<float> reference = renderAcrossSpareInserts(threads, preFaderSlots, false);
			CHECK(silent(reference, 0, g_limiterLatency)); // the spare bus waits for the main mix
			REQUIRE(!silent(reference, reference.size() / 2, reference.size()));
			CHECK(renderAcrossSpareInserts(threads, preFaderSlots, true) == reference);
		}
}

namespace
{
	// Where the first of two monitored tracks plays: into a child bus of a group channel with the limiter on the group,
	// or into a child bus of the main output bus, which has the limiter itself. The second one plays on a spare output
	// bus on the device's third and fourth outputs. Returns the main mix and the spare bus.
	enum class Child : uint8_t
	{
		OfGroup,
		OfOutputBus,
	};

	std::array<std::vector<float>, 2> renderChildBus(Child kind, bool limiter, int threads)
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 2}, {"outputChannels", 4},
				{"captureSeconds", 1}, {"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		ObjectId mainBus = 0;
		const Json project = run(client, "project.get");
		for (const Json& bus : project.at("busses"))
			if (mainBus == 0 && bus.at("direction") == "output")
				mainBus = bus.at("id").get<ObjectId>();
		const ObjectId spare = run(client, "bus.add",
			{{"direction", "output"}, {"format", "stereo"}, {"ports", Json::array({"Output 3", "Output 4"})}})
								   .at("bus")
								   .at("id")
								   .get<ObjectId>();
		const ObjectId first = addMonitoredTrack(client);
		const ObjectId second = addMonitoredTrack(client);
		run(client, "channel.set", {{"channel", second}, {"output", spare}});
		ObjectId parent = mainBus;
		if (kind == Child::OfGroup)
		{
			parent = run(client, "track.add", {{"type", "group"}}).at("channel").at("id").get<ObjectId>();
			if (limiter)
				insertLimiter(client, parent);
		}
		else if (limiter)
		{
			run(client, "bus.set", {{"bus", mainBus}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
		}
		const ObjectId child = run(client, "bus.add", {{"parent", parent}, {"format", "mono"}, {"parentChannels", {0}}})
								   .at("bus")
								   .at("id")
								   .get<ObjectId>();
		run(client, "channel.set", {{"channel", first}, {"output", child}});
		run(client, "audio.setProcessing", {{"threads", threads}});
		run(client, "audio.render", {{"frames", g_frames}});
		const auto capture = [&client](int channel)
		{
			return run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", g_frames}})
				.at("samples")
				.get<std::vector<float>>();
		};
		return {capture(0), capture(2)};
	}
}

TEST_CASE("a child bus doesn't get the output busses' latency: the main mix is late once", "[integration]")
{
	for (const Child kind : {Child::OfGroup, Child::OfOutputBus})
	{
		CAPTURE(static_cast<int>(kind));
		const auto plain = renderChildBus(kind, false, 1);
		const auto compensated = renderChildBus(kind, true, 1);
		REQUIRE(!silent(plain[0], g_frames / 2, g_frames));
		REQUIRE(!silent(plain[1], g_frames / 2, g_frames));

		// The limiter's look-ahead delays the main mix once, and the spare output bus follows it.
		for (const size_t output : {size_t{0}, size_t{1}})
		{
			CAPTURE(output);
			CHECK(silent(compensated[output], 0, g_limiterLatency));
			for (int64_t frame = g_limiterLatency; frame < g_frames; ++frame)
				CHECK(compensated[output][static_cast<size_t>(frame)] ==
					plain[output][static_cast<size_t>(frame - g_limiterLatency)]);
		}
		CHECK(renderChildBus(kind, true, 8) == compensated);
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
	CHECK(compiled.inputLatency(1) == 0);
	CHECK(compiled.inputLatency(2) == initialLatency);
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

namespace
{
	constexpr uint32_t g_testLatency = 64; // test:latency's default, in samples at 48 kHz
	constexpr int64_t g_eventStart = 1000;
	constexpr int64_t g_eventLength = 6000;

	// test:latency's state with its Latency (parameter 1) set to samples, as TestPlugin::saveState writes it.
	std::string latencyState(uint32_t samples)
	{
		std::vector<uint8_t> bytes;
		const auto append = [&bytes](auto value)
		{
			const size_t at = bytes.size();
			bytes.resize(at + sizeof(value));
			std::memcpy(bytes.data() + at, &value, sizeof(value));
		};
		append(uint32_t{0x50544247}); // "GBTP"
		append(uint32_t{1});
		append(uint32_t{1});
		append(static_cast<double>(samples));
		return toBase64(bytes);
	}

	Json with(Json base, const Json& extra)
	{
		base.update(extra);
		return base;
	}

	Json runRender(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		if (result.value.contains("job"))
		{
			const Json job = gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}
		return result.value;
	}

	void checkSame(const std::vector<float>& actual, const std::vector<float>& expected)
	{
		REQUIRE(actual.size() == expected.size());
		for (size_t i = 0; i < actual.size(); ++i)
			if (std::abs(actual[i] - expected[i]) > 1e-6f)
			{
				UNSCOPED_INFO("sample " << i << " is " << actual[i] << " instead of " << expected[i]);
				FAIL("rendered audio is not aligned");
			}
	}

	struct RenderSession
	{
		RenderSession()
		{
			engine.setRenderPluginFactory(
				[](const std::string& plugin, uint32_t channels, plugin::Host& host) -> std::unique_ptr<plugin::Plugin>
				{
					if (plugin == "test:latency" || plugin == "test:sidechaininstrument")
						return testformat::createTestPlugin(plugin, host);
					return processors::BuiltinFactory(channels).create(plugin, host);
				});
			plugin::Descriptor descriptor;
			descriptor.id = "test:latency";
			descriptor.format = "test";
			descriptor.formatId = "org.gnubase.test.latency";
			descriptor.name = "GNUbase Test Latency";
			descriptor.vendor = "GNUbase";
			descriptor.version = "1";
			descriptor.features = {"audio-effect"};
			engine.pluginManager().noteLoaded({"test:latency", "", "GNUbase"}, descriptor);
			run(client, "audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			gnubase::test::Audio audio;
			audio.channels = 2;
			for (int64_t frame = 0; frame < g_eventLength; ++frame)
				for (int c = 0; c < 2; ++c)
					audio.samples.push_back((c == 0 ? 1.0f : -0.5f) * static_cast<float>(frame + 1) / 8192.0f);
			const std::filesystem::path file = dir.path() / "ramp.wav";
			gnubase::test::writeWav(file, audio);
			const Json added = run(client, "media.add", {{"path", file.u8string()}});
			clip = run(client, "clip.add", {{"media", added.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
			run(client, "project.save", {{"path", (dir.path() / "project.dawproject").u8string()}});
		}

		struct Track
		{
			ObjectId track = 0;
			ObjectId channel = 0;
		};

		Track addTrack(const std::string& name)
		{
			const Json added =
				run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}, {"name", name}});
			const Track track{added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
			run(client, "audioEvent.add", {{"track", track.track}, {"clip", clip}, {"position", g_eventStart}});
			return track;
		}

		Track addSideChainInstrument(ObjectId source)
		{
			run(client, "channel.set", {{"channel", source}, {"output", 0}});
			plugin::Descriptor descriptor;
			descriptor.id = "test:sidechaininstrument";
			descriptor.format = "test";
			descriptor.formatId = "org.gnubase.test.sidechaininstrument";
			descriptor.name = "GNUbase Test Side-chain Instrument";
			descriptor.vendor = "GNUbase";
			descriptor.version = "1";
			descriptor.features = {"instrument"};
			engine.pluginManager().noteLoaded({descriptor.id, "", "GNUbase"}, descriptor);
			const Json added = run(client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}});
			const Track track{added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
			run(client, "channel.set", {{"channel", track.channel}, {"instrument", descriptor.id}});
			run(client, "audio.updatePlugins");
			run(client, "instrument.setSideChain",
				{{"channel", track.channel}, {"sideChain", {{{"input", 0}, {"channel", source}, {"level", 0.0}}}}});
			gnubase::test::waitForInstrument(client, track.channel);
			return track;
		}

		// Puts test:latency in a slot of channel, as plugin.insert takes built-ins only: saves, changes the slot's
		// plugin in the project's GNUbase entry, loads it back and waits until it plays.
		ObjectId addLatency(ObjectId channel, int index = 0, uint32_t latency = g_testLatency)
		{
			const ObjectId slot =
				run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}, {"index", index}})
					.at("slot")
					.at("id")
					.get<ObjectId>();
			const std::string saved = (dir.path() / "latency-source.dawproject").u8string();
			run(client, "project.save", {{"path", saved}, {"embedMedia", false}});
			std::map<std::string, std::string> entries = gnubase::test::readZip(saved);
			Json extension = Json::parse(entries.at("gnubase.json"));
			for (Json& item : extension.at("project").at("slots"))
				if (item.at("id") == slot)
				{
					item["plugin"] = "test:latency";
					item["parameters"] = Json::array({{{"parameter", 1}, {"value", latency}}});
					if (latency != g_testLatency)
						item["state"] = latencyState(latency);
				}
			entries["gnubase.json"] = extension.dump();
			const std::string loaded = (dir.path() / "latency.dawproject").u8string();
			gnubase::test::writeZip(loaded, entries);
			run(client, "project.load", {{"path", loaded}});
			gnubase::test::waitForPlugin(client, slot);
			return slot;
		}

		std::vector<float> exported(Json parameters, const char* name)
		{
			parameters["folder"] = dir.path().u8string();
			parameters["name"] = name;
			parameters["sampleFormat"] = "float32";
			parameters["conflicts"] = "overwrite";
			const Json result = runRender(client, "mixdown.export", std::move(parameters));
			const std::unique_ptr<AudioFileReader> reader =
				AudioFileReader::open(result.at("files").at(0).at("path").get<std::string>());
			const AudioFileInfo info = reader->info();
			std::vector<float> samples(static_cast<size_t>(info.frames * info.channels));
			REQUIRE(reader->read(samples.data(), static_cast<size_t>(info.frames)) == static_cast<size_t>(info.frames));
			return samples;
		}

		std::vector<float> preview()
		{
			run(client, "project.createPreview");
			const std::string path =
				(dir.path() / ("preview-" + std::to_string(++previewCount) + ".dawproject")).u8string();
			run(client, "project.save", {{"path", path}});
			const std::optional<DawProjectPreview> rendered = readDawProjectPreview(path);
			REQUIRE(rendered.has_value());
			if (!rendered.has_value())
				return {};
			REQUIRE(rendered->channels == 2);
			REQUIRE(rendered->sampleRate == 48000.0);
			return rendered->samples;
		}

		Engine engine;
		Client client{engine};
		gnubase::test::TempDir dir;
		ObjectId clip = 0;
		int previewCount = 0;
	};

	std::vector<float> ramp(int64_t frames, float gain = 1.0f)
	{
		std::vector<float> samples;
		for (int64_t frame = 0; frame < frames; ++frame)
			for (int c = 0; c < 2; ++c)
				samples.push_back(gain * (c == 0 ? 1.0f : -0.5f) * static_cast<float>(frame + 1) / 8192.0f);
		return samples;
	}
}

TEST_CASE("mixdown exports skip the plugin latency of their paths", "[integration]")
{
	RenderSession project;
	const RenderSession::Track a = project.addTrack("A");
	const RenderSession::Track b = project.addTrack("B");
	const Json range = {{"start", g_eventStart}, {"end", g_eventStart + 4000}};
	const std::vector<float> referenceMix = project.exported(range, "referenceMix");
	const std::vector<float> referenceA = project.exported(with(range, {{"channels", {a.channel}}}), "referenceA");
	const std::vector<float> referenceB = project.exported(with(range, {{"channels", {b.channel}}}), "referenceB");
	checkSame(referenceMix, ramp(4000, 2.0f));
	checkSame(referenceA, ramp(4000));

	project.addLatency(a.channel);
	const Json latency = run(project.client, "channel.latency", {{"channels", {a.channel}}});
	CHECK(latency.at("channels").at(0).at("total") == g_testLatency);
	const std::vector<float> mix = project.exported(range, "latencyMix");
	checkSame(mix, referenceMix);
	checkSame(project.exported(with(range, {{"channels", {a.channel}}}), "latencyA"), referenceA);
	checkSame(project.exported(with(range, {{"channels", {b.channel}}}), "latencyB"), referenceB);
}

TEST_CASE("clips on a track with a late internal input line up in playback and export", "[integration]")
{
	const bool bus = GENERATE(false, true);
	CAPTURE(bus);
	RenderSession project;
	Client& client = project.client;
	project.addTrack("Parallel");
	const RenderSession::Track clips = project.addTrack("Clips");
	const Json range = {{"start", g_eventStart}, {"end", g_eventStart + g_eventLength}};
	const auto expected = project.exported(range, "before");
	REQUIRE(!silent(expected, 0, expected.size()));

	const ObjectId source = (bus ? run(client, "bus.add", {{"direction", "output"}, {"format", "stereo"}}).at("bus")
								 : run(client, "track.add", {{"type", "group"}}).at("channel"))
								.at("id")
								.get<ObjectId>();
	project.addLatency(source);
	run(client, "channel.set", {{"channel", clips.channel}, {"input", source}});
	run(client, "transport.play");
	constexpr int64_t rebuildAt = 2048;
	constexpr int64_t end = g_eventStart + g_eventLength + g_testLatency;
	run(client, "audio.render", {{"frames", rebuildAt}});
	// This rebuild must carry the samples already waiting on the clip path over to the new graph.
	run(client, "track.add", {{"type", "group"}});
	run(client, "audio.render", {{"frames", end - rebuildAt}});
	const auto captured = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", end}})
							  .at("samples")
							  .get<std::vector<float>>();
	std::vector<float> left(static_cast<size_t>(end), 0.0f);
	for (int64_t frame = 0; frame < g_eventLength; ++frame)
		left[static_cast<size_t>(g_eventStart + g_testLatency + frame)] = expected[static_cast<size_t>(frame * 2)];
	checkSame(captured, left);
	run(client, "transport.stop");
	checkSame(project.exported(range, "late"), expected);
}

TEST_CASE("clips on a track with a modulator's late side-chain line up with the other tracks", "[integration]")
{
	RenderSession project;
	Client& client = project.client;
	const RenderSession::Track source = project.addTrack("Side-chain source");
	const RenderSession::Track clips = project.addTrack("Clips");
	constexpr uint32_t latency = 2048;
	project.addLatency(source.channel, 0, latency);
	CHECK(run(client, "channel.latency", {{"channels", {source.channel}}}).at("channels").at(0).at("total") == latency);
	const ObjectId modulator = run(client, "modulator.add",
		{{"track", clips.track}, {"type", "envelopeFollower"},
			{"parameters", {{"attack", 0.01}, {"release", 0.01}, {"gain", 1.0}}}})
								   .at("modulator")
								   .at("id")
								   .get<ObjectId>();
	const Json range = {{"start", g_eventStart}, {"end", g_eventStart + g_eventLength}};
	const std::vector<float> expected = project.exported(range, "withoutSideChain");
	REQUIRE(!silent(expected, 0, expected.size()));
	run(client, "modulator.set",
		{{"modulator", modulator}, {"sideChain", {{{"channel", source.channel}, {"level", 0.0}}}}});
	checkSame(project.exported(range, "withSideChain"), expected);
}

TEST_CASE("an instrument's MIDI plays in time with its late side-chain", "[integration]")
{
	const int route = GENERATE(0, 1, 2); // its own part, a routed MIDI track, or a MIDI send
	CAPTURE(route);
	RenderSession project;
	Client& client = project.client;
	const auto source = project.addTrack("Side-chain source");
	const auto destination = project.addSideChainInstrument(source.channel);
	const ObjectId track = destination.track;
	const ObjectId channel = destination.channel;
	const Json lane =
		run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "instrument"}, {"parameter", 1}}}})
			.at("lane")
			.at("id");
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	ObjectId midiTrack = track;
	if (route != 0)
	{
		const Json added = run(client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}});
		midiTrack = added.at("track").at("id").get<ObjectId>();
		const Json midiChannel = added.at("channel").at("id");
		if (route == 1)
			run(client, "channel.set", {{"channel", midiChannel}, {"output", channel}});
		else
			run(client, "channel.set",
				{{"channel", midiChannel},
					{"midiSends", {{"pre", true}, {"slots", {{{"effect", "transformer"}, {"output", channel}}}}}}});
	}
	const Json part =
		run(client, "midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", 12000}}).at("part").at("id");
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", gnubase::test::ticks(1400)}, {"length", gnubase::test::ticks(900)}, {"pitch", 60},
					{"velocity", 0.5}}}}});
	run(client, "controller.add",
		{{"part", part}, {"controllers", {{{"position", 0}, {"number", 64}, {"value", 1.0}}}}});
	const Json range = {{"start", g_eventStart}, {"end", 3000}};
	const auto expected = project.exported(range, "beforeLatency");
	REQUIRE(silent(expected, 0, 800));
	REQUIRE(!silent(expected, 800, 2600));
	REQUIRE(silent(expected, 2600, expected.size()));
	project.addLatency(source.channel);

	const auto pedals = [&]
	{
		std::vector<int> values;
		const Json capture = run(client, "midi.capture");
		REQUIRE(capture.at("dropped") == 0);
		for (const Json& message : capture.at("captured"))
			if (const auto bytes = message.at("bytes").get<std::vector<int>>();
				message.at("channel") == channel && bytes.at(0) == 0xB0 && bytes.at(1) == 64)
				values.push_back(bytes.at(2));
		return values;
	};
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.locate", {{"position", 1000}}); // chase the pedal already held there
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", g_testLatency}});
	CHECK(pedals().empty());
	run(client, "track.add", {{"type", "audio"}}); // keep the queued chase across an unrelated graph rebuild
	run(client, "audio.render", {{"frames", g_testLatency}});
	CHECK(pedals() == std::vector<int>{127});
	run(client, "transport.stop");
	checkSame(project.exported(range, "sideChainLatency"), expected);
}

TEST_CASE("rerouting a MIDI track ends notes whose note-offs are still in the delay", "[integration]")
{
	const bool stays = GENERATE(false, true);
	CAPTURE(stays);
	RenderSession project;
	Client& client = project.client;
	const auto source = project.addTrack("Side-chain source");
	const auto instrument = project.addSideChainInstrument(source.channel);
	const auto routeNote = [&](int64_t start, int64_t end)
	{
		const Json added = run(client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}});
		const Json track = added.at("track").at("id");
		const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"output", instrument.channel}});
		const Json part =
			run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 12000}}).at("part").at("id");
		run(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", gnubase::test::ticks(start)}, {"length", gnubase::test::ticks(end - start)},
						{"pitch", 60}, {"velocity", 0.5}}}}});
		return channel;
	};
	constexpr int64_t noteEnd = 2300;
	const ObjectId departing = routeNote(1400, noteEnd);
	if (stays)
		routeNote(1450, noteEnd + 25);
	project.addLatency(source.channel);

	const auto notes = [&]
	{
		std::vector<int> statuses;
		const Json capture = run(client, "midi.capture");
		REQUIRE(capture.at("dropped") == 0);
		for (const Json& message : capture.at("captured"))
			if (const auto bytes = message.at("bytes").get<std::vector<int>>();
				message.at("channel") == instrument.channel && (bytes.at(0) == 0x90 || bytes.at(0) == 0x80) &&
				bytes.at(1) == 60)
				statuses.push_back(bytes.at(0));
		return statuses;
	};
	constexpr int64_t rerouteAt = noteEnd + 32;
	run(client, "midi.capture", {{"start", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", rerouteAt}});
	REQUIRE(notes() == std::vector<int>(stays ? 2 : 1, 0x90));
	run(client, "channel.set", {{"channel", departing}, {"output", 0}});
	run(client, "audio.render", {{"frames", 16}});
	CHECK(run(client, "transport.get").at("playing") == true);
	if (!stays)
	{
		CHECK(notes() == std::vector<int>{0x80});
		return;
	}
	CHECK(notes().empty()); // the staying track still holds the note at the instrument
	run(client, "audio.render", {{"frames", g_testLatency}});
	CHECK(notes() == std::vector<int>{0x80});
}

TEST_CASE("a late instrument forgets routed notes at its stop and keeps notes played afterwards", "[integration]")
{
	RenderSession project;
	Client& client = project.client;
	const auto source = project.addTrack("Side-chain source");
	const auto instrument = project.addSideChainInstrument(source.channel);
	const auto route = [&]
	{
		const auto channel = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"output", instrument.channel}});
		return channel;
	};
	const ObjectId staying = route();
	const ObjectId leaving = route();
	project.addLatency(source.channel);

	const auto press = [&](ObjectId channel, int64_t frame, int pitch)
	{
		run(client, "midi.inject",
			{{"channel", channel}, {"messages", {{{"position", frame}, {"bytes", {0x90, pitch, 100}}}}}});
	};
	const auto notes = [&]
	{
		std::vector<std::pair<int, int>> messages;
		const Json capture = run(client, "midi.capture");
		REQUIRE(capture.at("dropped") == 0);
		for (const Json& message : capture.at("captured"))
			if (const auto bytes = message.at("bytes").get<std::vector<int>>();
				message.at("channel") == instrument.channel && (bytes.at(0) == 0x90 || bytes.at(0) == 0x80))
				messages.emplace_back(bytes.at(0), bytes.at(1));
		std::sort(messages.begin(), messages.end());
		return messages;
	};
	using Notes = std::vector<std::pair<int, int>>;
	run(client, "midi.capture", {{"start", true}});
	press(staying, 0, 64);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 128}});
	REQUIRE(notes() == Notes{{0x90, 64}});

	run(client, "transport.stop");
	press(staying, 128, 67); // reaches the instrument in its first stopped block
	run(client, "audio.render", {{"frames", 64}});
	CHECK(notes().empty()); // the instrument is still playing the old block
	run(client, "audio.render", {{"frames", 64}});
	REQUIRE(notes() == Notes{{0x80, 64}, {0x90, 67}});

	press(leaving, 256, 64);
	press(leaving, 256, 67);
	run(client, "audio.render", {{"frames", 128}});
	REQUIRE(notes() == Notes{{0x90, 64}, {0x90, 67}});
	run(client, "channel.set", {{"channel", leaving}, {"output", 0}});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(notes() == Notes{{0x80, 64}}); // 67 is still held by the staying track
}

TEST_CASE("the project preview skips the main mix's plugin latency", "[integration]")
{
	RenderSession project;
	const RenderSession::Track a = project.addTrack("A");
	project.addTrack("B");
	const std::vector<float> reference = project.preview();
	project.addLatency(a.channel);
	const Json latency = run(project.client, "channel.latency", {{"channels", {a.channel}}});
	CHECK(latency.at("channels").at(0).at("total") == g_testLatency);
	checkSame(project.preview(), reference);
}

TEST_CASE("render points skip the latency of their path", "[integration]")
{
	RenderSession project;
	const RenderSession::Track a = project.addTrack("A");
	project.addLatency(a.channel);
	// The strip's limiter adds its look-ahead after the inserts, so the inserts tap must skip only the plugin's
	// latency and the later taps the limiter's too. The limiter is transparent for the ramp below its ceiling.
	run(project.client, "channel.set",
		{{"channel", a.channel}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
	const Json range = {{"start", g_eventStart}, {"end", g_eventStart + 2000}};
	const std::vector<float> expected = ramp(2000);
	for (const char* point : {"source", "inserts", "strip", "fader", "panner", "output"})
	{
		CAPTURE(point);
		const std::vector<float> actual = project.exported(
			with(range, {{"channels", {a.channel}}, {"point", point}}), (std::string("point-") + point).c_str());
		checkSame(actual, expected);
	}

	// A channel without inserts whose strip has a late side-chain source: the channel's own node waits for that, its
	// source doesn't. The compressor leaves the audio as it is.
	const RenderSession::Track b = project.addTrack("B");
	run(project.client, "channel.set",
		{{"channel", b.channel},
			{"strip",
				{{"compressor", {{"on", true}, {"threshold", 0.0}, {"ratio", 1.0}, {"sideChain", true}}},
					{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
	run(project.client, "channel.setSideChain",
		{{"channel", b.channel}, {"sideChain", {{{"input", 1}, {"channel", a.channel}, {"level", 0.0}}}}});
	for (const char* point : {"source", "inserts", "strip", "fader", "panner", "output"})
	{
		CAPTURE(point);
		const std::vector<float> actual = project.exported(
			with(range, {{"channels", {b.channel}}, {"point", point}}), (std::string("strip-") + point).c_str());
		checkSame(actual, expected);
	}
}

TEST_CASE("render in place lines up with the source when plugins report latency", "[integration]")
{
	RenderSession project;
	const RenderSession::Track a = project.addTrack("A");
	project.addTrack("B");
	project.addLatency(a.channel);
	const Json range = {{"start", g_eventStart}, {"end", g_eventStart + 4000}};
	const std::vector<float> before = project.exported(range, "before");
	runRender(project.client, "track.renderInPlace", {{"tracks", {a.track}}, {"tail", 0}, {"sourceTracks", "remove"}});
	checkSame(project.exported(range, "after"), before);
}

TEST_CASE("freezing a track with plugin latency keeps the mix aligned", "[integration]")
{
	RenderSession project;
	const RenderSession::Track a = project.addTrack("A");
	project.addTrack("B");
	project.addLatency(a.channel);
	const Json range = {{"start", g_eventStart}, {"end", g_eventStart + 4000}};
	const std::vector<float> before = project.exported(range, "before");
	runRender(project.client, "track.freeze", {{"tracks", {a.track}}, {"tail", 0}});
	// The freeze file starts at the project's start and skips the slots' latency, so it is as long as the events.
	int64_t length = 0;
	const Json state = run(project.client, "project.get");
	for (const Json& track : state.at("tracks"))
		if (track.at("id") == a.track)
			length = track.at("frozen").at("length").get<int64_t>();
	CHECK(length == g_eventStart + g_eventLength);
	checkSame(project.exported(range, "after"), before);
}

namespace
{
	// Points at sample positions, from which each segment goes on in shape.
	struct Point
	{
		int64_t position = 0;
		double value = 0.0;
		const char* shape = "linear";
	};

	// A lane of owner, a track or a bus.
	void automate(Client& client, ObjectId owner, const Json& target, const std::vector<Point>& points,
		const char* kind = "track")
	{
		const ObjectId lane =
			run(client, "automationLane.add", {{kind, owner}, {"target", target}}).at("lane").at("id").get<ObjectId>();
		Json list = Json::array();
		for (const Point& point : points)
			list.push_back(
				{{"position", gnubase::test::ticks(point.position)}, {"value", point.value}, {"shape", point.shape}});
		run(client, "automationPoint.add", {{"lane", lane}, {"points", list}});
	}
}

TEST_CASE("modulation stays with the audio behind plugins with latency", "[integration]")
{
	// As the test of automation below: the mix with latency in front of what modulators move is the mix without.
	RenderSession project;
	Client& client = project.client;
	const RenderSession::Track a = project.addTrack("A");
	project.addTrack("B");
	const Json groupTrack = run(client, "track.add", {{"type", "group"}});
	const Json effectTrack = run(client, "track.add", {{"type", "effect"}});
	const auto channelOf = [](const Json& added) { return added.at("channel").at("id").get<ObjectId>(); };
	const auto trackOf = [](const Json& added) { return added.at("track").at("id").get<ObjectId>(); };
	run(client, "channel.set",
		{{"channel", a.channel}, {"output", channelOf(groupTrack)},
			{"sends",
				Json::array({{{"send", 1}, {"destination", channelOf(effectTrack)}, {"on", true}, {"level", -6.0}}})}});
	const ObjectId gain = run(client, "plugin.insert", {{"channel", a.channel}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, gain);

	// Notes 700 samples apart retrigger a ramp.
	const ObjectId notes = trackOf(run(client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}}));
	const Json part = run(client, "midiPart.add", {{"track", notes}, {"position", 0}, {"length", 12000}}).at("part");
	Json list = Json::array();
	for (int64_t at = 1125; at < 7000; at += 700)
		list.push_back({{"position", gnubase::test::ticks(at)}, {"length", 1000}, {"pitch", 60}, {"velocity", 0.5}});
	run(client, "note.add", {{"part", part.at("id")}, {"notes", list}});
	const auto modulate = [&client](ObjectId track, const Json& parameters, const std::vector<Json>& targets)
	{
		const Json modulator =
			run(client, "modulator.add", {{"track", track}, {"type", "lfo"}, {"parameters", parameters}})
				.at("modulator")
				.at("id");
		for (const Json& target : targets)
			run(client, "modulator.connect", {{"modulator", modulator}, {"target", target}, {"depth", -0.4}});
		return modulator;
	};
	const Json pulse = {{"retriggerMode", 1}, {"waveform", 3}, {"shape", 0.5}, {"note", 21}}; // 3000 samples
	const Json ramp = {{"retriggerMode", 2}, {"waveform", 4}, {"shape", 0.0}, {"note", 21}};
	modulate(a.track, pulse,
		{{{"type", "volume"}}, {{"type", "strip"}, {"parameter", uint32_t{StripParameter::PreGain}}},
			{{"type", "plugin"}, {"slot", gain}, {"parameter", 0}}});
	const Json retriggered = modulate(a.track, ramp, {{{"type", "sendLevel"}, {"number", 1}}, {{"type", "pan"}}});
	run(client, "modulator.set", {{"modulator", retriggered}, {"trigger", notes}});
	modulate(trackOf(groupTrack), pulse, {{{"type", "volume"}}});

	const Json whole = {{"start", 0}, {"end", g_eventStart + g_eventLength}};
	const std::vector<float> expected = project.exported(whole, "whole");
	REQUIRE(!silent(expected, 5800, 6200));

	// Not a number of the modulators' steps.
	for (const ObjectId channel : {a.channel, channelOf(groupTrack), channelOf(effectTrack)})
		project.addLatency(channel);
	run(client, "channel.set", {{"channel", a.channel}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
	for (const int threads : {1, 8})
	{
		CAPTURE(threads);
		run(client, "audio.setProcessing", {{"threads", threads}});
		checkSame(project.exported(whole, "wholeLate"), expected);
	}
}

TEST_CASE("automation stays with the audio behind plugins with latency", "[integration]")
{
	// Null tests with the latency reporter on parallel paths (reference manual p. 994): the mix with latency in front
	// of everything that plays automation is the mix without.
	RenderSession project;
	Client& client = project.client;
	const RenderSession::Track a = project.addTrack("A");
	project.addTrack("B");
	const Json groupTrack = run(client, "track.add", {{"type", "group"}});
	const Json effectTrack = run(client, "track.add", {{"type", "effect"}});
	const auto channelOf = [](const Json& added) { return added.at("channel").at("id").get<ObjectId>(); };
	const auto trackOf = [](const Json& added) { return added.at("track").at("id").get<ObjectId>(); };
	run(client, "channel.set",
		{{"channel", a.channel}, {"output", channelOf(groupTrack)},
			{"sends",
				Json::array({{{"send", 1}, {"destination", channelOf(effectTrack)}, {"on", true}, {"level", -6.0}}})}});
	const ObjectId gain = run(client, "plugin.insert", {{"channel", a.channel}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, gain);

	automate(client, a.track, {{"type", "volume"}}, {{1500, 0.0}, {3000, -20.0, "step"}, {3500, -3.0}, {5000, 0.0}});
	automate(client, a.track, {{"type", "pan"}}, {{1200, -1.0}, {4000, 1.0}});
	automate(client, a.track, {{"type", "mute"}}, {{0, 0.0, "step"}, {2000, 1.0, "step"}, {2700, 0.0, "step"}});
	automate(
		client, a.track, {{"type", "sendLevel"}, {"number", 1}}, {{1000, -30.0}, {2500, 0.0, "step"}, {4100, -12.0}});
	automate(client, a.track, {{"type", "strip"}, {"parameter", uint32_t{StripParameter::PreGain}}},
		{{1000, -6.0}, {2000, 0.0}});
	automate(client, a.track, {{"type", "strip"}, {"parameter", uint32_t{StripParameter::CompressorOn}}},
		{{0, 0.0, "step"}, {3700, 1.0, "step"}});
	automate(client, a.track, {{"type", "plugin"}, {"slot", gain}, {"parameter", 0}},
		{{0, 0.0, "step"}, {1775, -9.0, "step"}, {3325, 0.0, "step"}});
	automate(client, trackOf(groupTrack), {{"type", "volume"}}, {{1100, -12.0}, {4500, 0.0}});
	automate(client, trackOf(effectTrack), {{"type", "volume"}}, {{0, -6.0, "step"}, {2225, 0.0, "step"}});
	ObjectId mainOutput = 0;
	const Json content = run(client, "project.get");
	for (const Json& bus : content.at("busses"))
		if (bus.at("direction") == "output")
			mainOutput = bus.at("id").get<ObjectId>();
	automate(client, mainOutput, {{"type", "strip"}, {"parameter", uint32_t{StripParameter::PreGain}}},
		{{1300, -9.0}, {2900, 0.0, "step"}, {4300, -4.0, "step"}}, "bus");

	const Json whole = {{"start", 0}, {"end", g_eventStart + g_eventLength}};
	const Json inside = {{"start", 2345}, {"end", 5000}}; // starts within ramps
	const std::vector<float> expectedWhole = project.exported(whole, "whole");
	const std::vector<float> expectedInside = project.exported(inside, "inside");
	REQUIRE(!silent(expectedWhole, 5800, 6200));

	// Three times the reporter's 64 samples and the limiter's 48, so not a number of blocks: before the track's
	// automated plugin, and on the group and the effect channel.
	for (const ObjectId channel : {a.channel, channelOf(groupTrack), channelOf(effectTrack)})
		project.addLatency(channel);
	run(client, "channel.set", {{"channel", a.channel}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
	const Json latency = run(client, "channel.latency", {{"channels", {a.channel}}});
	REQUIRE(latency.at("channels").at(0).at("total") == g_testLatency + g_limiterLatency);
	for (const int threads : {1, 8})
	{
		CAPTURE(threads);
		run(client, "audio.setProcessing", {{"threads", threads}});
		checkSame(project.exported(whole, "wholeLate"), expectedWhole);
		checkSame(project.exported(inside, "insideLate"), expectedInside);
	}
}
#endif
