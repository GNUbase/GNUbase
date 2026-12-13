// SPDX-License-Identifier: GPL-3.0-or-later
// Delay compensation across the processing graph (#71, reference manual p. 994): a plugin's latency on one path delays
// the other paths into the node they merge at, so the main mix sums them sample-aligned, and the output is the same
// for any number of processing threads.
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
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
