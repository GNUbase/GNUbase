// SPDX-License-Identifier: GPL-3.0-or-later
// Instrument hosting (#73): an instrument track plays a third-party instrument through the plugin API, in the engine's
// process or in a plugin host process. Its notes come from the track's parts, sample-accurately, its main output plays
// on the track's channel, and its reported latency counts for delay compensation.
#include "engine/audio/sequencer.h"
#include "engine/engine.h"
#include "engine/graph/processor.h"
#include "engine/plugins/hostmanager.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace gnubase::engine;
using gnubase::test::ticks;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}
}

TEST_CASE("an instrument channel reports its instrument's latency", "[unit]")
{
	// The graph reads the latency of the channel's source node from the instrument it plays (#71, #73).
	class LatencyInstrument final : public graph::Processor
	{
	public:
		void process(const graph::ProcessContext& /*context*/) noexcept override {}
		uint32_t latency() const override { return 123; }
	};

	const auto instrument = std::make_shared<LatencyInstrument>();
	const InstrumentChannel channel(nullptr, instrument);
	CHECK(channel.latency() == 123);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	constexpr int64_t g_frames = 57600; // 1.2 s at 48 kHz, with the notes' releases

	// An instrument track playing the test synth, rendered offline in the engine's process (the tests' plugin factory)
	// or through a plugin host process, with the given number of processing threads.
	std::vector<float> renderSynth(bool hosted, int threads, const std::string& mode = std::string())
	{
		Engine engine;
		Client client(engine);
		if (hosted)
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			if (!mode.empty())
				run(client, "pluginhost.setMode", {{"mode", mode}});
		}
		else
		{
			engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
											  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
				{ return gnubase::testformat::createTestPlugin(plugin, host); });
		}
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 5}});
		const Json track = run(client, "track.add", {{"type", "instrument"}});
		const ObjectId trackId = track.at("track").at("id").get<ObjectId>();
		const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
		const ObjectId part =
			run(client, "midiPart.add", {{"track", trackId}, {"position", 0}, {"length", ticks(g_frames)}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		run(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", ticks(9600)}, {"pitch", 60}, {"velocity", 1.0}},
						{{"position", ticks(9600)}, {"length", ticks(9600)}, {"pitch", 64}, {"velocity", 0.75}},
						{{"position", ticks(19200)}, {"length", ticks(19200)}, {"pitch", 67}, {"velocity", 1.0}},
						{{"position", ticks(38400)}, {"length", ticks(9600)}, {"pitch", 72}, {"velocity", 0.5}}}}});
		// Let the plugin be made and activated, then build the graph with it.
		run(client, "audio.updatePlugins");
		engine.pluginHosts().run([] {}).get();
		run(client, "audio.updatePlugins");
		run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", g_frames}});
		std::vector<float> samples = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", g_frames}})
										 .at("samples")
										 .get<std::vector<float>>();
		REQUIRE(samples.size() == static_cast<size_t>(g_frames));
		return samples;
	}

	bool audible(const std::vector<float>& samples)
	{
		return std::any_of(samples.begin(), samples.end(), [](float sample) { return std::abs(sample) > 0.01f; });
	}
}

TEST_CASE("a standalone rack instrument plays the test synth through a host process", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 2}});
	const Json rack = run(client, "track.add", {{"type", "rackInstrument"}, {"instrument", "test:synth"}});
	const ObjectId rackChannel = rack.at("channel").at("id").get<ObjectId>();
	const Json midiTrack = run(client, "track.add", {{"type", "midi"}});
	const ObjectId midi = midiTrack.at("channel").at("id").get<ObjectId>();
	const ObjectId midiTrackId = midiTrack.at("track").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", midi}, {"output", rackChannel}});
	const ObjectId part =
		run(client, "midiPart.add", {{"track", midiTrackId}, {"position", 0}, {"length", ticks(24000)}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", ticks(12000)}, {"pitch", 60}, {"velocity", 1.0}}}}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 24000}});
	const std::vector<float> samples = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 24000}})
										   .at("samples")
										   .get<std::vector<float>>();
	CHECK(audible(samples));
}

TEST_CASE("an instrument track plays the test synth in process and through a host process", "[integration]")
{
	const std::vector<float> inProcess = renderSynth(false, 1);
	const std::vector<float> inProcessThreads = renderSynth(false, 8);
	REQUIRE(audible(inProcess));
	CHECK(inProcess == inProcessThreads);
	// Every hosting mode gives the same output too, in a host process, and for any number of threads.
	for (const char* mode : {"shared", "perVendor", "perPlugin", "perInstance"})
	{
		CAPTURE(mode);
		const std::vector<float> hosted = renderSynth(true, 1, mode);
		CHECK(inProcess == hosted);
	}
	const std::vector<float> hostedThreads = renderSynth(true, 8, "perVendor");
	CHECK(inProcess == hostedThreads);

	gnubase::test::Audio audio;
	audio.channels = 1;
	audio.sampleRate = 48000;
	audio.samples = inProcess;
	const gnubase::test::AudioDiff diff = gnubase::test::compareWithGolden("instrument-hosted-synth", audio, 1e-5f);
	INFO(diff.report);
	CHECK(diff.equal);
}
#endif
