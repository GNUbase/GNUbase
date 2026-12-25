// SPDX-License-Identifier: GPL-3.0-or-later
// Plugins with random access to audio, ARA 2 (#185, docs/features/extensions.md): the ARA test plugin
// (tests/plugins/common/ara.cpp) through the CLAP and VST3 adapters, in the test process and in a plugin host process.
// Its ARA library checks every call of the host and reports a wrong one to it, which logs it.
#include "engine/plugins/hostmanager.h"
#include "platform/log.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/clap/clapformat.h"
#include "pluginhost/formats.h"
#include "pluginhost/vst3/vst3format.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

using namespace gnubase;

namespace
{
	constexpr size_t g_frames = 1000;
	constexpr uint32_t g_block = 256;

	class DirtyHost final : public plugin::Host, public plugin::HostState
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override { return plugin::provide<plugin::HostState>(this, id); }
		void markStateDirty() override { ++dirty; }

		int dirty = 0;
	};

	std::string pluginFile(const std::string& format)
	{
		return (std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / format / ("gnubase-test-ara." + format)).u8string();
	}

	// A stereo ramp, so that a sample says which frame it is.
	plugin::AudioSource writeSource(const std::filesystem::path& file)
	{
		test::Audio audio;
		audio.channels = 2;
		for (size_t i = 0; i < g_frames; ++i)
		{
			audio.samples.push_back(static_cast<float>(i) / 1024.0f);
			audio.samples.push_back(static_cast<float>(i) / -2048.0f);
		}
		test::writeWav(file, audio);
		return {"source", "Ramp", file.u8string(), 48000.0, 2, g_frames};
	}

	void setGain(plugin::Plugin& plugin, double gain)
	{
		auto* params = plugin::extension<plugin::Params>(plugin);
		REQUIRE(params != nullptr);
		plugin::ParamInfo info;
		REQUIRE(params->paramInfo(0, info));
		plugin::EventList in(16);
		plugin::EventList out(16);
		plugin::Event event;
		event.type = plugin::EventType::ParamValue;
		event.param = info.id;
		event.value = info.maximum * gain / 2.0; // VST3 has it from 0 to 1, CLAP from 0 to 2
		REQUIRE(in.push(event));
		params->flushParams(in, out);
	}

	std::vector<uint8_t> stateOf(plugin::Plugin& plugin)
	{
		std::vector<uint8_t> data;
		REQUIRE(plugin::extension<plugin::State>(plugin)->saveState(data, plugin::StateContext::Project));
		return data;
	}

	// Plays the project from its start, with a block's worth beyond the audio's end, and checks that it is the source
	// at that gain.
	void checkPlays(plugin::Plugin& plugin, const plugin::AudioSource& source, float gain)
	{
		const test::Audio expected = test::readWav(std::filesystem::u8path(source.path));
		REQUIRE(plugin.setProcessMode(plugin::ProcessMode::Offline));
		REQUIRE(plugin.activate(source.sampleRate, 1, g_block));
		REQUIRE(plugin.startProcessing());
		std::array<std::vector<float>, 2> silence;
		std::array<std::vector<float>, 2> output;
		silence.fill(std::vector<float>(g_block));
		output.fill(std::vector<float>(g_block));
		std::array<float*, 2> inputs = {silence[0].data(), silence[1].data()};
		std::array<float*, 2> outputs = {output[0].data(), output[1].data()};
		size_t wrong = 0;
		for (size_t at = 0; at < g_frames + g_block; at += g_block)
		{
			const plugin::AudioBuffer input{inputs.data(), 2, 3};
			plugin::AudioBuffer played{outputs.data(), 2, 0};
			const plugin::EventList none(1);
			plugin::EventList out(16);
			plugin::TransportSegment segment;
			segment.transport.flags = plugin::Transport::Playing;
			segment.transport.position = static_cast<int64_t>(at);
			const plugin::Process process{g_block, static_cast<int64_t>(at), plugin::ProcessMode::Offline, &input, 1,
				&played, 1, none, out, &segment, 1};
			REQUIRE(plugin.process(process) != plugin::ProcessStatus::Error);
			for (size_t c = 0; c < 2; ++c)
				for (size_t i = 0; i < g_block; ++i)
					wrong += output[c][i] != (at + i < g_frames ? expected.samples[((at + i) * 2) + c] * gain : 0.0f)
						? 1
						: 0;
		}
		CHECK(wrong == 0);
		plugin.stopProcessing();
		plugin.deactivate();
	}
}

TEST_CASE("an ARA plugin edits, saves, restores and plays an audio file through its format's adapter", "[integration]")
{
	const std::string formatName = GENERATE("clap", "vst3");
	CAPTURE(formatName);
	const test::TempDir dir;
	const plugin::AudioSource source = writeSource(dir.path() / "source.wav");
	const std::filesystem::path log = dir.path() / "host.log";
	{
		const logging::Session session(log);
		const std::unique_ptr<pluginhost::Format> format =
			formatName == "clap" ? pluginhost::makeClapFormat() : pluginhost::makeVst3Format();
		const std::unique_ptr<plugin::Factory> factory = format->load(pluginFile(formatName));
		REQUIRE(factory->count() == 1);
		const plugin::Descriptor& descriptor = factory->descriptor(0);
		CHECK(std::count(descriptor.features.begin(), descriptor.features.end(), plugin::g_randomAccessFeature) == 1);

		DirtyHost host;
		const auto make = [&]
		{
			std::unique_ptr<plugin::Plugin> made = factory->create(descriptor.id, host);
			REQUIRE(made != nullptr);
			REQUIRE(made->init());
			return made;
		};
		const std::unique_ptr<plugin::Plugin> plugin = make();
		auto* access = plugin::extension<plugin::RandomAccess>(*plugin);
		REQUIRE(access != nullptr);
		REQUIRE(access->openAudioSource(source));
		CHECK_FALSE(access->openAudioSource(source)); // only once
		plugin->onMainThread();
		host.dirty = 0;
		checkPlays(*plugin, source, 1.0f);

		setGain(*plugin, 0.5);
		CHECK(host.dirty == 0); // an ARA plugin reports its edits when the host asks
		plugin->onMainThread();
		CHECK(host.dirty == 1);
		checkPlays(*plugin, source, 0.5f);

		const std::vector<uint8_t> edits = stateOf(*plugin);
		const std::unique_ptr<plugin::Plugin> other = make();
		REQUIRE(plugin::extension<plugin::RandomAccess>(*other)->openAudioSource(source));
		auto* state = plugin::extension<plugin::State>(*other);
		host.dirty = 0;
		REQUIRE(state->loadState(edits.data(), edits.size(), plugin::StateContext::Project));
		other->onMainThread();
		CHECK(host.dirty == 0); // loading edits is no edit
		CHECK(stateOf(*other) == edits);
		checkPlays(*other, source, 0.5f);

		// Not the plugin's archive.
		const std::vector<uint8_t> foreign = {'x', 0, 1, 2};
		CHECK_FALSE(state->loadState(foreign.data(), foreign.size(), plugin::StateContext::Project));
		CHECK_FALSE(state->loadState(foreign.data(), 1, plugin::StateContext::Project));

		// Audio that isn't there, or isn't what the engine says.
		plugin::AudioSource wrong = source;
		wrong.frames += 1;
		CHECK_FALSE(plugin::extension<plugin::RandomAccess>(*make())->openAudioSource(wrong));
		wrong = source;
		wrong.path += ".missing";
		CHECK_FALSE(plugin::extension<plugin::RandomAccess>(*make())->openAudioSource(wrong));
	}
	CHECK_THAT(test::readText(log), !Catch::Matchers::ContainsSubstring("refuses a call"));
}

TEST_CASE("a plugin without ARA has no random access", "[integration]")
{
	const std::string file =
		(std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "vst3" / "gnubase-test-gain.vst3").u8string();
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeVst3Format()->load(file);
	DirtyHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
	REQUIRE(plugin->init());
	CHECK(plugin::extension<plugin::RandomAccess>(*plugin) == nullptr);
}

TEST_CASE("an ARA plugin works in a plugin host process and moves to another one with its edits", "[integration]")
{
	const std::string formatName = GENERATE("clap", "vst3");
	CAPTURE(formatName);
	const test::TempDir dir;
	const plugin::AudioSource source = writeSource(dir.path() / "source.wav");
	const std::string file = pluginFile(formatName);
	const std::string id = (formatName == "clap" ? pluginhost::makeClapFormat() : pluginhost::makeVst3Format())
							   ->load(file)
							   ->descriptor(0)
							   .id;

	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.launchTimeout = std::chrono::seconds(60);
	engine::plugins::HostManager manager(options);
	DirtyHost host;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = manager.create({id, file, "GNUbase"}, &host);
	REQUIRE(remote->init());
	auto* access = plugin::extension<plugin::RandomAccess>(*remote);
	REQUIRE(access != nullptr);
	REQUIRE(access->openAudioSource(source));
	CHECK_FALSE(access->openAudioSource(source));
	setGain(*remote, 0.25);
	const auto giveUp = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (host.dirty == 0 && std::chrono::steady_clock::now() < giveUp)
	{
		REQUIRE(remote->refresh());
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	CHECK(host.dirty != 0);
	checkPlays(*remote, source, 0.25f);

	const uint32_t before = remote->host()->processId();
	CHECK(manager.setMode(engine::plugins::HostingMode::PerInstance).get().empty());
	CHECK(remote->host()->processId() != before);
	checkPlays(*remote, source, 0.25f);
}
