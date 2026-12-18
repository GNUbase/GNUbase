// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic IPC counts of a hosted plugin (#76): the audio path's messages, block transfers and bytes copied per
// block and instance are the same on any machine and in every hosting mode.
#include "engine/plugins/hostmanager.h"
#include "plugin/plugin.h"
#include "plugin/remote/proxy.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <memory>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;

TEST_CASE("a hosted plugin carries fixed IPC counts per block in every hosting mode", "[integration]")
{
	constexpr double sampleRate = 48000.0;
	constexpr uint32_t channels = 2;
	constexpr uint32_t maxFrames = 128;
	for (const engine::plugins::HostingMode mode :
		{engine::plugins::HostingMode::Shared, engine::plugins::HostingMode::PerVendor,
			engine::plugins::HostingMode::PerPlugin, engine::plugins::HostingMode::PerInstance})
	{
		INFO(engine::plugins::toString(mode));
		engine::plugins::HostManager::Options options;
		options.executable = GNUBASE_PLUGINHOST;
		engine::plugins::HostManager hosts(options);
		hosts.restoreHosting(mode, {});
		std::unique_ptr<plugin::remote::RemotePlugin> remote = hosts.create({"test:gain", "", "Vendor 1"});
		REQUIRE(remote);
		REQUIRE(remote->init());
		REQUIRE(remote->setProcessMode(plugin::ProcessMode::Offline));
		REQUIRE(remote->activate(sampleRate, 1, maxFrames));
		REQUIRE(remote->startProcessing());

		std::array<std::array<float, maxFrames>, channels> inputSamples{};
		std::array<std::array<float, maxFrames>, channels> outputSamples{};
		std::array<float*, channels> inputPointers{inputSamples[0].data(), inputSamples[1].data()};
		std::array<float*, channels> outputPointers{outputSamples[0].data(), outputSamples[1].data()};
		plugin::AudioBuffer input{};
		input.channels = inputPointers.data();
		input.channelCount = channels;
		plugin::AudioBuffer output{};
		output.channels = outputPointers.data();
		output.channelCount = channels;
		const plugin::EventList eventsIn(16);
		plugin::EventList eventsOut(16);
		plugin::TransportSegment transport{};
		transport.transport.flags = plugin::Transport::Playing | plugin::Transport::TempoValid;
		const auto processBlock = [&](uint32_t frames)
		{
			eventsOut.clear();
			const plugin::Process process{
				frames, 0, plugin::ProcessMode::Offline, &input, 1, &output, 1, eventsIn, eventsOut, &transport, 1};
			return remote->process(process);
		};
		for (int warmup = 0; warmup < 2; ++warmup)
			REQUIRE(processBlock(maxFrames) == plugin::ProcessStatus::Continue);

		for (const uint32_t frames : {32U, 64U, 128U})
		{
			INFO(frames);
			const plugin::remote::IpcStatistics before = remote->ipcStatistics();
			REQUIRE(processBlock(frames) == plugin::ProcessStatus::Continue);
			const plugin::remote::IpcStatistics after = remote->ipcStatistics();
			const uint64_t audioBytes = uint64_t{frames} * channels * sizeof(float);
			CHECK(after.messagesSent - before.messagesSent == 2);         // ProcessInfo, Transport
			CHECK(after.messagesReceived - before.messagesReceived == 1); // Result
			CHECK(after.blocksSent - before.blocksSent == 1);
			CHECK(after.blocksReceived - before.blocksReceived == 1);
			// ProcessInfo (16 bytes) with one input port mask (8), one TransportSegment (72), and the input audio.
			CHECK(after.bytesSent - before.bytesSent == 96 + audioBytes);
			// ProcessResult (8 bytes) with one output port mask (8), and the output audio.
			CHECK(after.bytesReceived - before.bytesReceived == 16 + audioBytes);
		}
		remote->stopProcessing();
		remote->deactivate();
	}
}
