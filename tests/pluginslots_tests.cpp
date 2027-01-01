// SPDX-License-Identifier: GPL-3.0-or-later
// Plugins in slots in the audio engine (#282): a channel's audio passes its slots from top to bottom before the fader,
// a bypassed or inactive plugin passes it unchanged, and the engine makes, activates and destroys the plugins as the
// slots change.
#include "engine/document/document.h"
#include "engine/dsp/delay.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/pluginslot.h"
#include "engine/plugins/slotinstances.h"
#include "engine/processors/builtinplugin.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "platform/rt/workerpool.h"
#include "plugin/remote/proxy.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::StartsWith;
using Catch::Matchers::WithinAbs;
using gnubase::test::waitForPlugin;

namespace
{
	constexpr int64_t g_block = 4800; // frames measured at a time, after twice as many that let changes settle

	// The parametric EQ's third band, a bell at 500 Hz: its gain (dsp::Equalizer::parameter).
	constexpr uint32_t g_bellGain = 16;
	constexpr uint32_t g_gain = 0;           // gainPan's gain in dB
	constexpr uint32_t g_limiterCeiling = 1; // the limiter's ceiling in dB

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// An offline device with a sine of the peak level in dBFS on its input.
	void setSineDevice(Client& client, double frequency, double dbfs)
	{
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"captureSeconds", 60},
				{"input",
					{{"processor", "sine"},
						{"parameters", {{"Frequency", frequency}, {"Level", std::pow(10.0, dbfs / 20.0)}}}}}});
	}

	// An audio track that monitors a sine of the peak level in dBFS on the device input, rendered offline.
	ObjectId monitorSine(Client& client, double frequency, double dbfs)
	{
		const ObjectId channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
		setSineDevice(client, frequency, dbfs);
		return channel;
	}

	// Renders three blocks and measures the left output's peak level in dBFS in the last: monitoring, the fader and
	// the EQ's parameters glide.
	double peakDb(Client& client)
	{
		run(client, "audio.render", {{"frames", 3 * g_block}});
		const auto captured = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
		const Json measured =
			run(client, "audio.analyze", {{"channels", {0}}, {"start", captured - g_block}, {"frames", g_block}});
		const double peak = measured.at("channels").at(0).at("peak").get<double>();
		return peak > 0.0 ? 20.0 * std::log10(peak) : -200.0;
	}

	std::string status(Client& client, const Json& slot)
	{
		return run(client, "plugin.get", {{"slot", slot}}).at("slot").at("status").get<std::string>();
	}

	Json insert(Client& client, ObjectId channel, const char* plugin)
	{
		return run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}}).at("slot").at("id");
	}

	void setParameter(Client& client, ObjectId channel, const Json& slot, uint32_t parameter, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}}},
				{"value", value}});
	}

	class TestHost final : public gnubase::plugin::Host
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override { ++processRequests; }
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }

		std::atomic<int> restarts{0};
		std::atomic<int> processRequests{0};
	};

	// A plugin with parameters 0 to count - 1 that keeps the last value each got in a block; one that doesn't
	// initialize, if asked. It has no audio ports. It plays flood parameter events out per block, then those of played.
	class CountingPlugin final : public gnubase::plugin::Plugin, public gnubase::plugin::Params
	{
	public:
		CountingPlugin(uint32_t count, bool initializes) : values(count, -1.0), m_initializes(initializes)
		{
			m_descriptor.id = "test:counting";
		}

		std::vector<double> values; // -1 until it gets one
		std::atomic<size_t> changes{0};
		std::array<gnubase::plugin::TransportSegment, 4> transport{}; // of the last block
		uint32_t transportCount = 0;
		std::atomic<uint32_t> flood{0};
		uint16_t floodFlags = 0; // Event::Flags of the played events
		std::vector<gnubase::plugin::Event> played;
		std::vector<gnubase::plugin::Event> notes;                                  // the note-ons and note-offs it got
		gnubase::plugin::ProcessMode mode = gnubase::plugin::ProcessMode::Prefetch; // of the last block

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return m_initializes; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& process) noexcept override
		{
			mode = process.mode;
			transportCount = std::min(process.transportCount, static_cast<uint32_t>(transport.size()));
			std::copy_n(process.transport, transportCount, transport.begin());
			for (const gnubase::plugin::Event& event : process.eventsIn)
				if (event.type == gnubase::plugin::EventType::ParamValue && event.param < values.size())
				{
					values[event.param] = event.value;
					++changes;
				}
				else if (event.type == gnubase::plugin::EventType::NoteOn ||
					event.type == gnubase::plugin::EventType::NoteOff)
				{
					notes.push_back(event);
				}
			gnubase::plugin::Event flooded;
			flooded.type = gnubase::plugin::EventType::ParamValue;
			flooded.flags = floodFlags;
			for (uint32_t i = 0; i < flood; ++i)
				process.eventsOut.push(flooded);
			for (const gnubase::plugin::Event& event : played)
				process.eventsOut.push(event);
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params>(this, id);
		}

		uint32_t paramCount() const override { return static_cast<uint32_t>(values.size()); }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			if (index >= values.size())
				return false;
			info.id = index;
			info.name = "Parameter " + std::to_string(index);
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			if (param >= values.size())
				return false;
			value = values[param];
			return true;
		}
		bool paramValueToText(uint32_t /*param*/, double /*value*/, std::string& /*text*/) const override
		{
			return false;
		}
		bool paramTextToValue(uint32_t /*param*/, std::string_view /*text*/, double& /*value*/) const override
		{
			return false;
		}
		bool paramChangesInterpolated() const override { return false; }
		void flushParams(
			const gnubase::plugin::EventList& /*in*/, gnubase::plugin::EventList& /*out*/) noexcept override
		{
		}

	private:
		gnubase::plugin::Descriptor m_descriptor;
		bool m_initializes = true;
	};

	// A plugin without ports that reports the latency the test sets and says whether it is active.
	class LatentPlugin final : public gnubase::plugin::Plugin, public gnubase::plugin::Latency
	{
	public:
		explicit LatentPlugin(uint32_t latency) : reported(latency) { m_descriptor.id = "test:latent"; }

		uint32_t reported = 0;
		bool active = false;

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override
		{
			active = true;
			return true;
		}
		void deactivate() override { active = false; }
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& /*process*/) noexcept override
		{
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Latency>(this, id);
		}

		uint32_t latency() const override { return reported; }

	private:
		gnubase::plugin::Descriptor m_descriptor;
	};

	// A plugin whose state is set by the test; saving it fails while there is none.
	class StatePlugin final : public gnubase::plugin::Plugin, public gnubase::plugin::State
	{
	public:
		std::optional<std::vector<uint8_t>> state;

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
			return gnubase::plugin::provide<gnubase::plugin::State>(this, id);
		}
		bool saveState(std::vector<uint8_t>& data, gnubase::plugin::StateContext /*context*/) override
		{
			data = state.value_or(std::vector<uint8_t>());
			return state.has_value();
		}
		bool loadState(const uint8_t* /*data*/, size_t /*size*/, gnubase::plugin::StateContext /*context*/) override
		{
			return true;
		}

	private:
		gnubase::plugin::Descriptor m_descriptor{
			"test:state", "test", "org.gnubase.test.state", "GNUbase State", "GNUbase", "1", {"audio-effect"}};
	};

	// A plugin with a fake editor that counts every Gui call it gets; once failProcess is set, its blocks fail.
	class EditorPlugin final : public gnubase::plugin::Plugin, public gnubase::plugin::Gui
	{
	public:
		mutable uint32_t guiCalls = 0;
		uint32_t hides = 0;
		uint32_t destroys = 0;
		bool failProcess = false;
		bool created = false;
		bool floatingOnly = false;
		std::optional<gnubase::plugin::WindowApi> showsNothingOn;
		std::vector<gnubase::plugin::WindowApi> createdOn;
		std::string owner;
		double scale = 0.0; // the last one it was given
		uint32_t width = 640;
		uint32_t height = 480;

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& /*process*/) noexcept override
		{
			return failProcess ? gnubase::plugin::ProcessStatus::Error : gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Gui>(this, id);
		}

		bool guiIsApiSupported(gnubase::plugin::WindowApi /*api*/, bool floating) const override
		{
			++guiCalls;
			return floating || !floatingOnly;
		}
		bool guiCreate(gnubase::plugin::WindowApi api, bool /*floating*/) override
		{
			++guiCalls;
			if (created)
				return false;
			createdOn.push_back(api);
			created = true;
			return true;
		}
		void guiDestroy() override
		{
			++guiCalls;
			++destroys;
			created = false;
		}
		bool guiSetScale(double newScale) override
		{
			++guiCalls;
			scale = newScale;
			return created && newScale > 0.0;
		}
		bool guiSize(uint32_t& outWidth, uint32_t& outHeight) const override
		{
			++guiCalls;
			if (!created)
				return false;
			outWidth = width;
			outHeight = height;
			return true;
		}
		bool guiCanResize() const override
		{
			++guiCalls;
			return created;
		}
		bool guiAdjustSize(uint32_t& outWidth, uint32_t& outHeight) const override
		{
			++guiCalls;
			if (!created)
				return false;
			outWidth = ((outWidth + 15) / 16) * 16;
			outHeight = ((outHeight + 15) / 16) * 16;
			return true;
		}
		bool guiSetSize(uint32_t newWidth, uint32_t newHeight) override
		{
			++guiCalls;
			if (!created || newWidth == 0 || newHeight == 0)
				return false;
			width = newWidth;
			height = newHeight;
			return true;
		}
		bool guiSetParent(const gnubase::plugin::WindowHandle& /*parent*/) override
		{
			++guiCalls;
			return created;
		}
		bool guiSetTransient(const gnubase::plugin::WindowHandle& window) override
		{
			++guiCalls;
			owner = window.exported;
			return created;
		}
		bool guiShow() override
		{
			++guiCalls;
			return created && (!showsNothingOn || createdOn.back() != *showsNothingOn);
		}
		bool guiHide() override
		{
			++guiCalls;
			++hides;
			return created;
		}

	private:
		gnubase::plugin::Descriptor m_descriptor{
			"test:editor", "test", "org.gnubase.test.editor", "GNUbase Editor", "GNUbase", "1", {"audio-effect"}};
	};

	// Processes a stereo block of 128 frames of the samples.
	void processBlock(plugins::PluginSlot& slot, std::vector<float>& left, std::vector<float>& right,
		const std::vector<graph::ProcessEvent>& events = {})
	{
		graph::EventBuffer eventsIn(4);
		for (const graph::ProcessEvent& event : events)
			REQUIRE(eventsIn.add(event));
		graph::EventBuffer eventsOut(4);
		const graph::TransportBlock transport;
		const std::array<float*, 2> audio{left.data(), right.data()};
		slot.process({audio.data(), 2, static_cast<uint32_t>(left.size()), eventsIn, eventsOut, transport});
	}

	// The data of the events since the last call, by name.
	std::map<std::string, std::vector<Json>> events(Client& client)
	{
		std::map<std::string, std::vector<Json>> found;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				found[event->name].push_back(event->data);
		return found;
	}
}

TEST_CASE(
	"a built-in effect in a slot processes the channel's audio before the fader, and undo removes it", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.01));

	const Json slot = insert(client, channel, "builtin:eq");
	waitForPlugin(client, slot, "active");
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.01)); // the EQ is flat by default
	setParameter(client, channel, slot, g_bellGain, 12.0);
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.1));
	const Json spectrum = run(client, "audio.analyze", {{"channels", {0}}, {"peaks", 1}});
	CHECK_THAT(spectrum.at("channels").at(0).at("spectrum").at("peaks").at(0).at("frequency").get<double>(),
		WithinAbs(500.0, 1.0));

	run(client, "channel.set", {{"channel", channel}, {"volume", -6.0}});
	CHECK_THAT(peakDb(client), WithinAbs(-18.0, 0.1));

	run(client, "history.undo"); // the volume
	run(client, "history.undo"); // the gain
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.01));
	setParameter(client, channel, slot, g_bellGain, 12.0);
	run(client, "history.undo");
	run(client, "history.undo"); // the plugin
	CHECK(run(client, "plugin.list", {{"channel", channel}}).at("slots").empty());
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.01));

	run(client, "history.redo"); // a new instance of the plugin
	waitForPlugin(client, slot, "active");
	run(client, "history.redo");
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.1));
}

TEST_CASE("a bypassed or inactive plugin passes the audio unchanged", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	const Json slot = insert(client, channel, "builtin:eq");
	waitForPlugin(client, slot, "active");
	setParameter(client, channel, slot, g_bellGain, 12.0);
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.1));

	run(client, "plugin.set", {{"slot", slot}, {"bypass", true}});
	CHECK(status(client, slot) == "active"); // a bypassed plugin keeps processing
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.01));
	run(client, "plugin.set", {{"slot", slot}, {"bypass", false}});
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.1));

	run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	waitForPlugin(client, slot, "inactive");
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.01));
	run(client, "plugin.set", {{"slot", slot}, {"active", true}});
	waitForPlugin(client, slot, "active");
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.1)); // with its parameters
}

TEST_CASE("the audio passes the slots from top to bottom", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 1000.0, -6.0);
	const Json gain = insert(client, channel, "builtin:gainPan");
	const Json limiter = insert(client, channel, "builtin:limiter");
	waitForPlugin(client, gain, "active");
	waitForPlugin(client, limiter, "active");
	setParameter(client, channel, gain, g_gain, -12.0);
	setParameter(client, channel, limiter, g_limiterCeiling, -20.0);
	CHECK_THAT(peakDb(client), WithinAbs(-20.0, 0.5)); // -18 dB, limited to -20 dB

	run(client, "plugin.move", {{"slot", gain}, {"index", 1}});
	CHECK_THAT(peakDb(client), WithinAbs(-32.0, 0.5)); // limited to -20 dB, then 12 dB less
}

TEST_CASE("a post-fader slot processes the channel after its fader, and the graph puts it after the channel node",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 1000.0, -6.0);
	const Json gain = insert(client, channel, "builtin:gainPan");
	const Json limiter = insert(client, channel, "builtin:limiter");
	waitForPlugin(client, gain, "active");
	waitForPlugin(client, limiter, "active");
	setParameter(client, channel, gain, g_gain, -12.0);
	setParameter(client, channel, limiter, g_limiterCeiling, -20.0);
	run(client, "channel.set", {{"channel", channel}, {"volume", -6.0}});
	// Both slots before the fader: gain to -18 dB, limited to -20 dB, then the fader to -26 dB.
	CHECK_THAT(peakDb(client), WithinAbs(-26.0, 0.5));
	// With the limiter after the fader: gain to -18 dB, the fader to -24 dB, below the ceiling.
	run(client, "channel.set", {{"channel", channel}, {"preFaderSlots", 1}});
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.5));

	const Json nodes = run(client, "graph.get").at("nodes");
	const auto nodeAt = [&nodes](const char* kind, const Json& object)
	{
		const auto found = std::find_if(nodes.begin(), nodes.end(),
			[kind, &object](const Json& node) { return node.at("kind") == kind && node.at("object") == object; });
		REQUIRE(found != nodes.end());
		return static_cast<size_t>(std::distance(nodes.begin(), found));
	};
	const size_t sourceNode = nodeAt("channelSource", channel);
	const size_t gainNode = nodeAt("pluginSlot", gain);
	const size_t channelNode = nodeAt("channel", channel);
	const size_t limiterNode = nodeAt("pluginSlot", limiter);
	CHECK(nodes.at(gainNode).at("audioInputs") == Json::array({static_cast<int64_t>(sourceNode)}));
	CHECK(nodes.at(channelNode).at("audioInputs") == Json::array({static_cast<int64_t>(gainNode)}));
	CHECK(nodes.at(limiterNode).at("audioInputs") == Json::array({static_cast<int64_t>(channelNode)}));
}

TEST_CASE("a plugin moves with its slot to another channel, and a mono channel's plugin is mono", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	const ObjectId mono =
		run(client, "track.add", {{"type", "audio"}, {"format", "mono"}}).at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "builtin:eq");
	waitForPlugin(client, slot, "active");
	setParameter(client, channel, slot, g_bellGain, 12.0);
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.1));

	run(client, "plugin.move", {{"slot", slot}, {"channel", mono}, {"index", 0}});
	waitForPlugin(client, slot, "active"); // made again for one channel
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.01));
	CHECK(run(client, "plugin.get", {{"slot", slot}}).at("slot").at("parameters").size() == 1);
}

TEST_CASE("plugins in slots render the same with any number of processing threads", "[integration]")
{
	const auto render = [](int threads)
	{
		Engine engine;
		Client client(engine);
		std::vector<ObjectId> channels{monitorSine(client, 500.0, -12.0)};
		for (int t = 1; t < 4; ++t)
		{
			channels.push_back(run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>());
			run(client, "channel.set", {{"channel", channels.back()}, {"monitor", true}});
		}
		run(client, "audio.setProcessing", {{"threads", threads}});
		std::vector<Json> slots;
		for (size_t t = 0; t < channels.size(); ++t)
		{
			slots.push_back(insert(client, channels[t], "builtin:eq"));
			setParameter(client, channels[t], slots.back(), g_bellGain, 3.0 * static_cast<double>(t));
			slots.push_back(insert(client, channels[t], "builtin:limiter"));
			setParameter(client, channels[t], slots.back(), g_limiterCeiling, -6.0);
		}
		for (const Json& slot : slots)
			waitForPlugin(client, slot, "active");
		run(client, "audio.render", {{"frames", g_block}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", g_block}}).at("samples");
	};
	const Json single = render(1);
	CHECK(single == render(4));
	CHECK(single.at(g_block - 1).get<double>() != 0.0);
}

TEST_CASE("switching bypass crossfades over a block, so it doesn't click", "[unit]")
{
	TestHost host;
	std::unique_ptr<gnubase::plugin::Plugin> gain = processors::BuiltinFactory().create("builtin:gainPan", host);
	REQUIRE(gain->init());
	plugins::PluginSlot slot(std::move(gain));
	slot.setParameters({{g_gain, -12.0}});
	REQUIRE(slot.activate(48000.0, 128));

	std::vector<float> left;
	std::vector<float> right;
	const graph::EventBuffer eventsIn(4);
	graph::EventBuffer eventsOut(4);
	const graph::TransportBlock transport;
	std::vector<float> played;
	for (int block = 0; block < 40; ++block)
	{
		if (block == 20)
			slot.setBypass(true);
		left.assign(128, 0.5f);
		right.assign(128, 0.5f);
		const std::array<float*, 2> audio{left.data(), right.data()};
		slot.process({audio.data(), 2, 128, eventsIn, eventsOut, transport});
		played.insert(played.end(), left.begin(), left.end());
	}
	CHECK_THAT(played[(20 * 128) - 1], WithinAbs(0.5 * std::pow(10.0, -12.0 / 20.0), 1e-4));
	CHECK(played.back() == 0.5f);
	float largestStep = 0.0f;
	for (size_t i = 1; i < played.size(); ++i)
		largestStep = std::max(largestStep, std::abs(played[i] - played[i - 1]));
	CHECK(largestStep < 0.01f); // 0.37 at once without the crossfade
}

TEST_CASE("plugins change while the device plays, and a new sample rate activates them again", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	const ObjectId other = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	run(client, "audio.start");
	const Json limiter = insert(client, channel, "builtin:limiter");
	const Json eq = insert(client, other, "builtin:eq");
	waitForPlugin(client, limiter, "active");
	waitForPlugin(client, eq, "active");

	const auto node = [&client](const Json& object)
	{
		const Json graph = run(client, "graph.get");
		for (const Json& n : graph.at("nodes"))
			if (n.at("object") == object)
				return n;
		return Json();
	};
	CHECK(node(limiter).at("kind") == "pluginSlot");

	// Deactivating, bypassing and removing while blocks are processed: the plugin leaves the graph first.
	run(client, "plugin.set", {{"slot", limiter}, {"active", false}});
	waitForPlugin(client, limiter, "inactive");
	run(client, "plugin.set", {{"slot", limiter}, {"active", true}, {"bypass", true}});
	waitForPlugin(client, limiter, "active");
	run(client, "plugin.remove", {{"slot", eq}});
	run(client, "history.undo");
	waitForPlugin(client, eq, "active");
	// A new sample rate activates them again.
	run(client, "audio.stop");
	run(client, "audio.setDevice", {{"sampleRate", 44100.0}});
	run(client, "audio.start");
	waitForPlugin(client, limiter, "active");
	waitForPlugin(client, eq, "active");
	run(client, "audio.stop");
	CHECK(run(client, "plugin.get", {{"slot", limiter}}).at("slot").at("bypass") == true);
}

TEST_CASE("bypassing a plugin with latency delays the input by as much, so the timing stays", "[unit]")
{
	TestHost host;
	std::unique_ptr<gnubase::plugin::Plugin> limiter = processors::BuiltinFactory().create("builtin:limiter", host);
	REQUIRE(limiter->init());
	plugins::PluginSlot slot(std::move(limiter));
	slot.setParameters({{g_limiterCeiling, 0.0}}); // far above the input: it only delays it
	REQUIRE(slot.activate(48000.0, 128));
	const uint32_t latency = slot.latency();
	REQUIRE(latency == 48);

	std::vector<float> input;
	std::vector<float> played;
	std::vector<float> left(128);
	std::vector<float> right(128);
	for (int block = 0; block < 40; ++block)
	{
		slot.setBypass(block >= 30 || (block >= 10 && block < 20));
		for (size_t i = 0; i < left.size(); ++i)
		{
			const double t = static_cast<double>(input.size()) / 48000.0;
			left[i] = static_cast<float>(0.25 * std::sin(2.0 * 3.14159265358979 * 440.0 * t));
			right[i] = left[i];
			input.push_back(left[i]);
		}
		processBlock(slot, left, right);
		played.insert(played.end(), left.begin(), left.end());
		CHECK(slot.latency() == latency);
	}
	float largest = 0.0f;
	for (size_t i = latency; i < played.size(); ++i)
		largest = std::max(largest, std::abs(played[i] - input[i - latency]));
	CHECK(largest < 1e-3f); // 0.23 where the undelayed input comes in
}

TEST_CASE("a plugin that reports a latency above the limit is not activated", "[unit]")
{
	// 2^32 - 128 and 2^32 - 1: with a block of 128 frames, the delayed input's ring would have a 32-bit length of 0
	// and of 127. And one frame more than a plugin can have.
	const uint32_t latency = GENERATE(0xffffff80U, 0xffffffffU, gnubase::plugin::g_maxPluginLatency + 1);
	CAPTURE(latency);
	auto created = std::make_unique<LatentPlugin>(latency);
	LatentPlugin* plugin = created.get();
	REQUIRE(created->init());
	plugins::PluginSlot slot(std::move(created));
	REQUIRE(!slot.activate(48000.0, 128));
	CHECK(!plugin->active); // activated to ask for its latency, and deactivated again
	CHECK(slot.latency() == 0);
	CHECK(!slot.activeFor(48000.0, 128));

	// It plays nothing meanwhile, like any plugin that isn't active.
	std::vector<float> left(128, 0.5f);
	std::vector<float> right(128, 0.5f);
	processBlock(slot, left, right);
	CHECK(left == std::vector<float>(128, 0.0f));

	// Once it reports a latency that a plugin can have, it is activated with it.
	plugin->reported = 64;
	REQUIRE(slot.activate(48000.0, 128));
	CHECK(plugin->active);
	CHECK(slot.latency() == 64);
	processBlock(slot, left, right);
}

TEST_CASE("a plugin sees which segments of a block record", "[unit]")
{
	auto made = std::make_unique<CountingPlugin>(0, true);
	CountingPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made));
	REQUIRE(slot.activate(48000.0, 128));
	const std::array<graph::TransportSegment, 2> segments{{{0, 64, 1000, false}, {64, 64, 1064, true}}};
	graph::TransportBlock transport;
	transport.playing = true;
	transport.recording = true;
	transport.position = 1000;
	transport.tempo = 90.0;
	transport.segments = segments.data();
	transport.segmentCount = segments.size();
	const graph::EventBuffer eventsIn(4);
	graph::EventBuffer eventsOut(4);
	std::vector<float> left(128);
	std::vector<float> right(128);
	const std::array<float*, 2> audio{left.data(), right.data()};
	slot.process({audio.data(), 2, 128, eventsIn, eventsOut, transport});
	REQUIRE(plugin.transportCount == 2);
	using gnubase::plugin::Transport;
	// Every segment has the block's tempo.
	CHECK(plugin.transport[0].transport.flags == (Transport::Playing | Transport::TempoValid));
	CHECK(plugin.transport[1].transport.flags == (Transport::Playing | Transport::Recording | Transport::TempoValid));
	CHECK(plugin.transport[0].transport.tempo == 90.0);
	CHECK(plugin.transport[1].transport.tempo == 90.0);
	CHECK(plugin.transport[1].offset == 64);
	CHECK(plugin.transport[1].transport.position == 1064);
}

TEST_CASE("a plugin sees a block where playback starts within it as stopped until then", "[unit]")
{
	// The block in which a count-in ends: playback starts at frame 64.
	auto made = std::make_unique<CountingPlugin>(0, true);
	CountingPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made));
	REQUIRE(slot.activate(48000.0, 128));
	const std::array<graph::TransportSegment, 1> segments{{{64, 64, 24000, false}}};
	graph::TransportBlock transport;
	transport.playing = true;
	transport.position = 28000; // the cursor the count-in counted toward
	transport.segments = segments.data();
	transport.segmentCount = segments.size();
	const graph::EventBuffer eventsIn(4);
	graph::EventBuffer eventsOut(4);
	std::vector<float> left(128);
	std::vector<float> right(128);
	const std::array<float*, 2> audio{left.data(), right.data()};
	slot.process({audio.data(), 2, 128, eventsIn, eventsOut, transport});
	REQUIRE(plugin.transportCount == 2);
	CHECK(plugin.transport[0].offset == 0);
	using gnubase::plugin::Transport;
	CHECK(plugin.transport[0].transport.flags == Transport::TempoValid); // stopped
	CHECK(plugin.transport[0].transport.position == 28000);
	CHECK(plugin.transport[1].offset == 64);
	CHECK(plugin.transport[1].transport.flags == (Transport::Playing | Transport::TempoValid));
	CHECK(plugin.transport[1].transport.position == 24000);
}

TEST_CASE(
	"a plugin's transport segments have the tempo where they start, and a new one starts where it changes", "[unit]")
{
	using gnubase::time::TempoMap;
	using gnubase::time::TempoPoint;
	constexpr gnubase::time::Ticks beat = gnubase::time::g_ticksPerQuarter;
	// 120 BPM, then 60 from the second beat on, which is at 24000 at 48 kHz.
	const TempoMap jump(std::vector<TempoPoint>{{0, 120.0, false}, {beat, 60.0, false}});
	// The block plays up to the cycle's end at 24032, then from its start at 23950.
	const std::array<graph::TransportSegment, 2> segments{{{0, 64, 23968, false}, {64, 64, 23950, false}}};
	graph::TransportBlock transport;
	transport.playing = true;
	transport.position = 23968;
	transport.tempo = 120.0;
	transport.segments = segments.data();
	transport.segmentCount = segments.size();
	transport.tempoMap = &jump;
	std::vector<gnubase::plugin::TransportSegment> converted(8);
	REQUIRE(plugins::convertTransport(transport, 48000.0, converted) == 4);
	const std::array<std::array<double, 3>, 4> expected{
		{{0, 23968, 120.0}, {32, 24000, 60.0}, {64, 23950, 120.0}, {114, 24000, 60.0}}};
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("segment " << i);
		CHECK(converted[i].offset == static_cast<uint32_t>(expected[i][0]));
		CHECK(converted[i].transport.position == static_cast<int64_t>(expected[i][1]));
		CHECK(converted[i].transport.tempo == expected[i][2]);
		CHECK(converted[i].transport.flags ==
			(gnubase::plugin::Transport::Playing | gnubase::plugin::Transport::TempoValid));
	}
	// Without a sample rate there is only the block's tempo.
	REQUIRE(plugins::convertTransport(transport, 0.0, converted) == 2);
	CHECK(converted[1].transport.tempo == 120.0);

	// Under a ramp each segment has the tempo of its first frame.
	const TempoMap ramp(std::vector<TempoPoint>{{0, 120.0, false}, {4 * beat, 60.0, true}});
	transport.tempoMap = &ramp;
	REQUIRE(plugins::convertTransport(transport, 48000.0, converted) == 2);
	CHECK(converted[0].transport.tempo == ramp.bpmAt(ramp.toTicks(int64_t{23968}, 48000.0)));
	CHECK(converted[1].transport.tempo == ramp.bpmAt(ramp.toTicks(int64_t{23950}, 48000.0)));
	CHECK(converted[1].transport.tempo < 120.0);
}

TEST_CASE("tempo points closer than a sample start one transport segment, with the later point's tempo", "[unit]")
{
	using gnubase::time::TempoMap;
	using gnubase::time::TempoPoint;
	constexpr gnubase::time::Ticks beat = gnubase::time::g_ticksPerQuarter;
	// 120 BPM, 60 from the second beat on, at 24000 at 48 kHz, and 90 ten ticks later, on the same sample.
	const TempoMap close(std::vector<TempoPoint>{{0, 120.0, false}, {beat, 60.0, false}, {beat + 10, 90.0, false}});
	const std::array<graph::TransportSegment, 1> segments{{{0, 64, 23968, false}}};
	graph::TransportBlock transport;
	transport.playing = true;
	transport.position = 23968;
	transport.tempo = 120.0;
	transport.segments = segments.data();
	transport.segmentCount = segments.size();
	transport.tempoMap = &close;
	std::vector<gnubase::plugin::TransportSegment> converted(8);
	REQUIRE(plugins::convertTransport(transport, 48000.0, converted) == 2);
	CHECK(converted[0].transport.tempo == 120.0);
	CHECK(converted[1].offset == 32);
	CHECK(converted[1].transport.position == 24000);
	CHECK(converted[1].transport.tempo == 90.0);
	// A built-in processor behind the plugin wrapper gets no segment of no frames from them.
	const gnubase::plugin::EventList in(4);
	gnubase::plugin::EventList out(4);
	const gnubase::plugin::Process process{
		64, -1, gnubase::plugin::ProcessMode::Realtime, nullptr, 0, nullptr, 0, in, out, converted.data(), 2};
	std::vector<graph::TransportSegment> blocks(4);
	const graph::TransportBlock block = processors::toTransportBlock(process, blocks);
	REQUIRE(block.segmentCount == 2);
	CHECK(block.segments[0].frames == 32);
	CHECK(block.segments[1].frames == 32);
}

TEST_CASE("a built-in delay in a plugin slot follows the transport's tempo with its note values", "[unit]")
{
	TestHost host;
	std::unique_ptr<gnubase::plugin::Plugin> delay = processors::BuiltinFactory().create("builtin:delay", host);
	REQUIRE(delay);
	REQUIRE(delay->init());
	plugins::PluginSlot slot(std::move(delay));
	REQUIRE(slot.activate(48000.0, 480));
	// A quarter note (the default), the echo alone.
	slot.setParameters({{gnubase::engine::dsp::Delay::Sync, 1.0}, {gnubase::engine::dsp::Delay::Feedback, 0.0},
		{gnubase::engine::dsp::Delay::Mix, 100.0}});
	graph::TransportBlock transport;
	transport.tempo = 60.0;
	const graph::EventBuffer eventsIn(4);
	graph::EventBuffer eventsOut(4);
	std::vector<float> left(480);
	std::vector<float> right(480);
	const std::array<float*, 2> audio{left.data(), right.data()};
	std::vector<float> played;
	// A second for the time and the mix to glide where they go, then an impulse.
	for (int block = 0; block < 250; ++block)
	{
		std::fill(left.begin(), left.end(), 0.0f);
		std::fill(right.begin(), right.end(), 0.0f);
		left[0] = right[0] = block == 100 ? 1.0f : 0.0f;
		eventsOut.clear();
		slot.process({audio.data(), 2, 480, eventsIn, eventsOut, transport});
		if (block >= 100)
			played.insert(played.end(), left.begin(), left.end());
	}
	const auto loudest =
		std::max_element(played.begin(), played.end(), [](float a, float b) { return std::abs(a) < std::abs(b); });
	// A quarter note at 60 BPM is a second; at 120 it would be half of that.
	CHECK(std::abs(std::distance(played.begin(), loudest) - 48000) <= 1);
}

TEST_CASE("a built-in processor behind the plugin wrapper sees which segments record", "[unit]")
{
	std::array<gnubase::plugin::TransportSegment, 2> transport{};
	using gnubase::plugin::Transport;
	transport[0].transport.flags = Transport::Playing;
	transport[0].transport.position = 1000;
	transport[1].offset = 64;
	transport[1].transport.flags = Transport::Playing | Transport::Recording;
	transport[1].transport.position = 1064;
	const gnubase::plugin::EventList in(4);
	gnubase::plugin::EventList out(4);
	const gnubase::plugin::Process process{
		128, -1, gnubase::plugin::ProcessMode::Realtime, nullptr, 0, nullptr, 0, in, out, transport.data(), 2};
	std::vector<graph::TransportSegment> segments(4);
	const graph::TransportBlock block = processors::toTransportBlock(process, segments);
	CHECK(block.playing);
	CHECK(block.recording);
	REQUIRE(block.segmentCount == 2);
	CHECK(!block.segments[0].recording);
	CHECK(block.segments[1].recording);
	CHECK(block.segments[1].offset == 64);
	CHECK(block.segments[1].frames == 64);
	CHECK(block.segments[1].position == 1064);
}

TEST_CASE("more parameter changes than a block has room for reach the plugin in the next blocks", "[unit]")
{
	constexpr uint32_t count = 3000; // almost three times graph::g_maxEventsPerBlock
	auto made = std::make_unique<CountingPlugin>(count, true);
	CountingPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made));
	REQUIRE(slot.activate(48000.0, 128));
	std::map<uint32_t, double> values;
	for (uint32_t i = 0; i < count; ++i)
		values[i] = 0.5;
	slot.setParameters(values);

	std::vector<float> left(128);
	std::vector<float> right(128);
	processBlock(slot, left, right);
	CHECK(plugin.changes > 0);
	CHECK(plugin.changes <= graph::g_maxEventsPerBlock / 2); // room for the block's own events
	for (int block = 0; block < 10; ++block)
		processBlock(slot, left, right);
	CHECK(plugin.changes == count);
	CHECK(std::all_of(plugin.values.begin(), plugin.values.end(), [](double value) { return value == 0.5; }));

	// Later changes come once.
	values[7] = 0.25;
	slot.setParameters(values);
	processBlock(slot, left, right);
	processBlock(slot, left, right);
	CHECK(plugin.changes == count + 1);
	CHECK(plugin.values[7] == 0.25);
}

TEST_CASE("a note whose plugin is restarted, or off at the note-off, ends once in its next block (#3168)", "[unit]")
{
	const bool offWhileInactive = GENERATE(false, true);
	CAPTURE(offWhileInactive);
	auto made = std::make_unique<CountingPlugin>(0, true);
	CountingPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made));
	REQUIRE(slot.activate(48000.0, 128));
	std::vector<float> left(128);
	std::vector<float> right(128);
	graph::ProcessEvent on;
	on.type = graph::ProcessEvent::Type::NoteOn;
	on.channel = 3;
	on.key = 60;
	on.velocity = 0x8000;
	graph::ProcessEvent off = on;
	off.type = graph::ProcessEvent::Type::NoteOff;
	graph::ProcessEvent ended = on;
	ended.key = 64;
	graph::ProcessEvent endedOff = off;
	endedOff.key = 64;
	processBlock(slot, left, right, {on, ended, endedOff});
	REQUIRE(plugin.notes.size() == 3);
	plugin.notes.clear();

	// As when the plugin asks for a restart, e.g. as its latency changed with the note.
	slot.deactivate();
	if (offWhileInactive)
		processBlock(slot, left, right, {off});
	CHECK(plugin.notes.empty());
	REQUIRE(slot.activate(48000.0, 128));
	processBlock(slot, left, right);
	processBlock(slot, left, right);
	REQUIRE(plugin.notes.size() == 1); // not the note that had its note-off
	CHECK(plugin.notes[0].type == gnubase::plugin::EventType::NoteOff);
	CHECK(plugin.notes[0].channel == 3);
	CHECK(plugin.notes[0].key == 60);
	CHECK(plugin.notes[0].offset == 0);
}

TEST_CASE("a plugin's output parameter change keeps the DontRecord flag for the engine", "[unit]")
{
	gnubase::rt::MpmcQueue<plugins::ParameterChange> changes{8};
	auto made = std::make_unique<CountingPlugin>(1, true);
	CountingPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made), 7, &changes);
	REQUIRE(slot.activate(48000.0, 128));
	std::vector<float> left(128);
	std::vector<float> right(128);
	plugin.flood = 1;
	processBlock(slot, left, right);
	plugins::ParameterChange change;
	REQUIRE(changes.tryPop(change));
	CHECK(change.kind == plugins::ParameterChange::Kind::Value);
	CHECK(change.record);
	plugin.floodFlags = gnubase::plugin::Event::DontRecord;
	processBlock(slot, left, right);
	REQUIRE(changes.tryPop(change));
	CHECK(change.kind == plugins::ParameterChange::Kind::Value);
	CHECK(!change.record);
}

namespace
{
	// A plugin whose presets "short" and "long" each come with a parameter list of their own: "short" has the ids 0 to
	// 299, "long" 1299 down to 100, and any other preset keeps the list. Every value of a parameter has its id before
	// the decimal point, so the plugin sees a value that got to another parameter. Each block it plays what play asks
	// for on parameter 200, which both lists have.
	class PresetListPlugin final : public gnubase::plugin::Plugin,
								   public gnubase::plugin::Params,
								   public gnubase::plugin::Presets
	{
	public:
		enum class Play : uint8_t
		{
			Nothing,
			Begin,
			Value,
			End,
			Gesture, // begin, value and end
		};

		static constexpr uint32_t g_played = 200;

		std::atomic<Play> play{Play::Nothing};
		std::atomic<uint16_t> playFlags{0}; // Event::Flags of the played events
		std::atomic<size_t> blocks{0};
		std::atomic<size_t> changes{0};
		std::atomic<size_t> mixedUp{0};    // changes whose value is another parameter's
		std::array<double, 1300> values{}; // audio thread: the last value each id got
		std::function<void()> whileLoading;

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& process) noexcept override
		{
			using gnubase::plugin::EventType;
			for (const gnubase::plugin::Event& event : process.eventsIn)
			{
				if (event.type != EventType::ParamValue)
					continue;
				if (std::floor(event.value) != static_cast<double>(event.param))
					++mixedUp;
				if (event.param < values.size())
					values[event.param] = event.value;
				++changes;
			}
			const Play wanted = play;
			const auto push = [this, &process](EventType type)
			{
				gnubase::plugin::Event event;
				event.type = type;
				event.param = g_played;
				event.value = g_played;
				event.flags = playFlags;
				process.eventsOut.push(event);
			};
			if (wanted == Play::Begin || wanted == Play::Gesture)
				push(EventType::ParamGestureBegin);
			if (wanted == Play::Value || wanted == Play::Gesture)
				push(EventType::ParamValue);
			if (wanted == Play::End || wanted == Play::Gesture)
				push(EventType::ParamGestureEnd);
			++blocks;
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params, gnubase::plugin::Presets>(this, id);
		}

		uint32_t paramCount() const override { return m_long ? 1200 : 300; }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			if (index >= paramCount())
				return false;
			info.id = m_long ? 1299 - index : index;
			info.name = "Parameter " + std::to_string(info.id);
			info.maximum = 2000.0;
			info.defaultValue = info.id + 0.125;
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			value = param + 0.125;
			return true;
		}
		bool paramValueToText(uint32_t /*param*/, double /*value*/, std::string& /*text*/) const override
		{
			return false;
		}
		bool paramTextToValue(uint32_t /*param*/, std::string_view /*text*/, double& /*value*/) const override
		{
			return false;
		}
		bool paramChangesInterpolated() const override { return false; }
		void flushParams(
			const gnubase::plugin::EventList& /*in*/, gnubase::plugin::EventList& /*out*/) noexcept override
		{
		}

		std::vector<gnubase::plugin::PresetInfo> presets() override { return {}; }
		bool loadPreset(const gnubase::plugin::PresetInfo& preset) override
		{
			if (preset.key == "short" || preset.key == "long")
				m_long = preset.key == "long";
			if (whileLoading)
				whileLoading();
			return true;
		}

	private:
		gnubase::plugin::Descriptor m_descriptor{
			"test:presetlist", "test", "org.gnubase.test.presetlist", "GNUbase Preset List", "GNUbase", "1", {}};
		bool m_long = false; // main thread
	};

	gnubase::plugin::PresetInfo presetKey(const char* key)
	{
		gnubase::plugin::PresetInfo preset;
		preset.name = key;
		preset.key = key;
		return preset;
	}

	// Values for the parameters 0 to 1299, each its id and the fraction.
	std::map<uint32_t, double> idValues(double fraction)
	{
		std::map<uint32_t, double> values;
		for (uint32_t id = 0; id < 1300; ++id)
			values[id] = id + fraction;
		return values;
	}
}

TEST_CASE("a slot tells when its plugin's parameters may have other values than the events gave them", "[unit]")
{
	gnubase::rt::MpmcQueue<plugins::ParameterChange> changes{8};
	auto made = std::make_unique<CountingPlugin>(2, true);
	CountingPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made), 7, &changes);
	REQUIRE(slot.activate(48000.0, 128));
	uint64_t serial = slot.settingsSerial();
	CHECK(serial != 0);
	const auto changed = [&] { return std::exchange(serial, slot.settingsSerial()) != serial; };
	std::vector<float> left(128);
	std::vector<float> right(128);
	const std::array<float*, 2> audio{left.data(), right.data()};
	const auto process = [&](std::optional<double> value)
	{
		graph::EventBuffer in{4};
		graph::EventBuffer out{4};
		if (value)
		{
			graph::ProcessEvent event;
			event.type = graph::ProcessEvent::Type::Parameter;
			event.parameterValue = *value;
			in.add(event);
		}
		slot.process({audio.data(), 2, 128, in, out, graph::TransportBlock{}});
	};

	// The plugin's own changes of a parameter without events, such as a meter's, don't count.
	plugin.flood = 1;
	process({});
	plugins::ParameterChange change;
	CHECK(changes.tryPop(change));
	CHECK(!changed());
	plugin.flood = 0;
	process(0.5);
	CHECK(!changed());
	// It plays 0, not the value it got.
	plugin.flood = 1;
	process({});
	CHECK(changes.tryPop(change));
	CHECK(changed());
	// A processor's report of the value it just got is no change of its own.
	plugin.floodFlags = gnubase::plugin::Event::DontRecord;
	process(0.0);
	CHECK(!changes.tryPop(change));
	CHECK(!changed());
	plugin.floodFlags = 0;
	process({});
	CHECK(changes.tryPop(change)); // but one of its editor's knob is
	CHECK(changed());
	plugin.flood = 0;

	slot.setParameters({{1, 0.25}});
	CHECK(changed());
	process({});
	CHECK(changed());
	slot.setParameters({{1, 0.25}});
	process({});
	CHECK(!changed());
	// Asked again for its values: only if they are others.
	slot.deactivate();
	CHECK(slot.refreshParameters(gnubase::plugin::HostParams::Values));
	CHECK(changed());
	CHECK(slot.refreshParameters(gnubase::plugin::HostParams::Values));
	CHECK(!changed());

	auto listed = std::make_unique<PresetListPlugin>();
	PresetListPlugin& list = *listed;
	plugins::PluginSlot presets(std::move(listed), 7, &changes);
	const uint64_t before = presets.settingsSerial();
	CHECK(before != slot.settingsSerial());
	uint64_t during = before;
	list.whileLoading = [&] { during = presets.settingsSerial(); };
	REQUIRE(presets.loadPreset(presetKey("same")));
	CHECK(during == 0); // no modulator sends values that would replace the preset's
	CHECK(presets.settingsSerial() != before);
	CHECK(presets.settingsSerial() != 0);
}

TEST_CASE("a plugin's reports of the values it got are told apart from its own changes back to them", "[unit]")
{
	using Points = std::vector<std::pair<uint32_t, double>>; // offsets and values of parameter 0
	gnubase::rt::MpmcQueue<plugins::ParameterChange> changes{8};
	auto made = std::make_unique<CountingPlugin>(1, true);
	CountingPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made), 7, &changes);
	REQUIRE(slot.activate(48000.0, 128));
	uint64_t serial = slot.settingsSerial();
	const auto changed = [&] { return std::exchange(serial, slot.settingsSerial()) != serial; };
	std::vector<float> left(128);
	std::vector<float> right(128);
	const std::array<float*, 2> audio{left.data(), right.data()};
	// Plays a block with the events, in which the plugin reports the values, and returns what reached the queue.
	const auto process = [&](const Points& events, const Points& reports)
	{
		graph::EventBuffer in{4};
		graph::EventBuffer out{4};
		for (const auto& [offset, value] : events)
		{
			graph::ProcessEvent event;
			event.type = graph::ProcessEvent::Type::Parameter;
			event.offset = offset;
			event.parameterValue = value;
			in.add(event);
		}
		plugin.played.clear();
		for (const auto& [offset, value] : reports)
		{
			gnubase::plugin::Event event;
			event.type = gnubase::plugin::EventType::ParamValue;
			event.flags = gnubase::plugin::Event::DontRecord;
			event.offset = offset;
			event.value = value;
			plugin.played.push_back(event);
		}
		slot.process({audio.data(), 2, 128, in, out, graph::TransportBlock{}});
		std::vector<double> queued;
		for (plugins::ParameterChange change; changes.tryPop(change);)
			queued.push_back(change.value);
		return queued;
	};
	using Values = std::vector<double>;

	// The mod wheel, mapped to the parameter, goes up and back to the value that the event gave.
	CHECK(process({{0, 0.0}}, {}).empty());
	CHECK(process({}, {{0, 0.5}}) == Values{0.5});
	CHECK(changed());
	CHECK(process({}, {{0, 0.0}}) == Values{0.0});
	CHECK(changed());
	// Also within the event's block.
	CHECK(process({{0, 0.0}}, {{10, 0.5}, {20, 0.0}}) == Values{0.5, 0.0});
	CHECK(changed());
	// A value told again is no change.
	CHECK(process({}, {{0, 0.0}}).empty());
	CHECK(!changed());

	// A processor that tells every value it got in the block.
	CHECK(process({{0, 0.25}, {64, 0.75}}, {{0, 0.25}, {64, 0.75}}).empty());
	CHECK(!changed());
	// All of them at the block's start, or one of them after a change of its own before the event.
	CHECK(process({{0, 0.5}, {64, 0.25}, {100, 0.75}}, {{0, 0.5}, {0, 0.25}, {0, 0.75}}).empty());
	CHECK(!changed());
	CHECK(process({{0, 0.5}, {64, 0.25}, {100, 0.75}}, {{10, 1.0}, {64, 0.25}, {100, 0.75}}) == Values{1.0});
	CHECK(changed());

	// A value that was set replaces the one of the events.
	slot.setParameters({{0, 0.5}});
	CHECK(process({}, {{0, 0.5}}).empty());
	CHECK(process({}, {{0, 0.75}}) == Values{0.75});
}

TEST_CASE("a plugin's change back to the value it had before a preset loaded reaches the document", "[unit]")
{
	gnubase::rt::MpmcQueue<plugins::ParameterChange> changes{8};
	auto made = std::make_unique<PresetListPlugin>();
	PresetListPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made), 7, &changes);
	REQUIRE(slot.activate(48000.0, 128));
	std::vector<float> left(128);
	std::vector<float> right(128);
	const std::array<float*, 2> audio{left.data(), right.data()};
	graph::EventBuffer in{4};
	graph::EventBuffer out{4};
	graph::ProcessEvent event;
	event.type = graph::ProcessEvent::Type::Parameter;
	event.parameter = PresetListPlugin::g_played;
	event.parameterValue = PresetListPlugin::g_played;
	in.add(event);
	plugin.playFlags = gnubase::plugin::Event::DontRecord;
	plugin.play = PresetListPlugin::Play::Value;
	slot.process({audio.data(), 2, 128, in, out, graph::TransportBlock{}});
	plugins::ParameterChange change;
	CHECK(!changes.tryPop(change));
	REQUIRE(slot.loadPreset(presetKey("same")));
	processBlock(slot, left, right);
	CHECK(changes.tryPop(change));
}

TEST_CASE("presets load into a slot while the audio thread processes it", "[unit]")
{
	gnubase::rt::MpmcQueue<plugins::ParameterChange> queue{64};
	auto made = std::make_unique<PresetListPlugin>();
	PresetListPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made), 7, &queue);
	REQUIRE(slot.activate(48000.0, 128));
	plugin.play = PresetListPlugin::Play::Gesture;

	// The audio thread processes without a pause and the command thread sets values all the while; this one, the
	// plugin's main thread, loads presets that keep the parameter list or change it. The sanitizers report a table
	// that is replaced or freed under the audio thread.
	std::atomic<bool> stop{false};
	size_t unknownGestures = 0;
	std::thread audio(
		[&slot, &stop, &queue, &unknownGestures]
		{
			std::vector<float> left(128);
			std::vector<float> right(128);
			plugins::ParameterChange change;
			while (!stop)
			{
				processBlock(slot, left, right);
				// Here, so that the queue is never full: a gesture whose begin it has no room for has no id.
				while (queue.tryPop(change))
					if (change.gesture == 0)
						++unknownGestures;
			}
		});
	std::thread command(
		[&slot, &stop]
		{
			const std::array<std::map<uint32_t, double>, 2> values{idValues(0.25), idValues(0.5)};
			for (size_t i = 0; !stop; ++i)
			{
				slot.setParameters(values[i % values.size()]);
				static_cast<void>(slot.parameters());
			}
		});
	const std::array<const char*, 4> presets{"same", "long", "same", "short"};
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	size_t loads = 0;
	bool loaded = true;
	while ((loads < 400 || plugin.blocks < 400 || plugin.changes == 0) && std::chrono::steady_clock::now() < deadline)
	{
		loaded = slot.loadPreset(presetKey(presets[loads % presets.size()])) && loaded;
		++loads;
	}
	stop = true;
	audio.join();
	command.join();
	CHECK(loaded);
	CHECK(loads >= 400);
	CHECK(plugin.blocks >= 400);
	CHECK(plugin.changes > 0);
	CHECK(plugin.mixedUp == 0);
	CHECK(unknownGestures == 0);

	// The last list is the one that values go to.
	REQUIRE(slot.loadPreset(presetKey("long")));
	plugin.values.fill(0.0);
	slot.setParameters(idValues(0.75));
	std::vector<float> left(128);
	std::vector<float> right(128);
	for (int block = 0; block < 8; ++block)
		processBlock(slot, left, right);
	size_t arrived = 0;
	for (size_t id = 0; id < plugin.values.size(); ++id)
		if (plugin.values[id] == static_cast<double>(id) + 0.75)
			++arrived;
	CHECK(arrived == 1200);
	CHECK(plugin.mixedUp == 0);
}

TEST_CASE("a gesture stays open while a preset loads into its plugin, and values that waited are dropped", "[unit]")
{
	gnubase::rt::MpmcQueue<plugins::ParameterChange> queue{8};
	auto made = std::make_unique<PresetListPlugin>();
	PresetListPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made), 7, &queue);
	REQUIRE(slot.activate(48000.0, 128));
	std::vector<float> left(128);
	std::vector<float> right(128);
	const auto played = [&](PresetListPlugin::Play play)
	{
		plugin.play = play;
		processBlock(slot, left, right);
		plugins::ParameterChange change;
		REQUIRE(queue.tryPop(change));
		return change.gesture;
	};
	const uint64_t gesture = played(PresetListPlugin::Play::Begin);
	CHECK(gesture != 0);
	for (const char* const preset : {"same", "long", "short"})
	{
		INFO("preset " << preset);
		slot.setParameters(idValues(0.25)); // the preset's values replace these before a block has them
		REQUIRE(slot.loadPreset(presetKey(preset)));
		CHECK(played(PresetListPlugin::Play::Value) == gesture);
		CHECK(plugin.changes == 0);
	}
	CHECK(played(PresetListPlugin::Play::End) == gesture);
	CHECK(played(PresetListPlugin::Play::Value) == 0);
}

TEST_CASE(
	"events that don't fit a plugin's event lists are dropped, and the log says so once while it drops them", "[unit]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gnubase.log";
	gnubase::logging::flush(); // what earlier tests logged goes to stderr, not into this log
	const gnubase::logging::Session log(file);
	auto made = std::make_unique<CountingPlugin>(0, true);
	CountingPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made));
	REQUIRE(slot.activate(48000.0, 128));
	std::vector<float> left(128);
	std::vector<float> right(128);
	// Three blocks that drop events, one that doesn't, and one that does again.
	plugin.flood = 2 * graph::g_maxEventsPerBlock;
	for (int block = 0; block < 3; ++block)
		processBlock(slot, left, right);
	plugin.flood = 0;
	processBlock(slot, left, right);
	plugin.flood = 2 * graph::g_maxEventsPerBlock;
	processBlock(slot, left, right);
	gnubase::logging::flush();
	const std::string text = gnubase::test::readText(file);
	CHECK_THAT(text, ContainsSubstring("test:counting dropped events"));
	size_t lines = 0;
	for (size_t at = text.find("dropped events"); at != std::string::npos; at = text.find("dropped events", at + 1))
		++lines;
	CHECK(lines == 2);
}

TEST_CASE("a slot whose plugin can't be made is unavailable, and one whose plugin doesn't initialize failed", "[unit]")
{
	plugins::HostManager jobs;
	std::atomic<int> changed{0};
	plugins::SlotInstances slots(
		jobs, [&changed] { ++changed; }, [](uint64_t /*generation*/) { return true; },
		[](const std::string& plugin, uint32_t /*channels*/,
			gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin == "test:broken")
				return std::make_unique<CountingPlugin>(1, false);
			if (plugin == "test:working")
				return std::make_unique<CountingPlugin>(1, true);
			return nullptr;
		});
	RenderSlot missing;
	missing.id = 1;
	missing.plugin = "test:missing";
	RenderSlot broken;
	broken.id = 2;
	broken.plugin = "test:broken";
	RenderSlot working;
	working.id = 3;
	working.plugin = "test:working";
	const std::vector<plugins::SlotInstances::Wanted> wanted{{&missing, 2}, {&broken, 2}, {&working, 2}};
	slots.update(wanted, 48000.0, 128);
	jobs.run([] {}).get(); // after the jobs that make them
	CHECK(slots.status(1) == "unavailable");
	CHECK(slots.status(2) == "failed");
	CHECK(slots.processor(2) == nullptr);
	CHECK(slots.status(3) == "active");
	CHECK(changed == 3);

	// Neither is tried again until the slot changes.
	slots.update(wanted, 48000.0, 128);
	slots.retire(1);
	jobs.run([] {}).get();
	CHECK(changed == 3);
	CHECK(slots.status(1) == "unavailable");
	CHECK(slots.processor(3) != nullptr);
	CHECK(slots.status(4).empty());
}

TEST_CASE("an effect slot's plugin comes from the remote factory, and built-in ids stay local", "[unit]")
{
	plugins::HostManager jobs;
	std::atomic<int> remoteCalls{0};
	const plugins::SlotInstances::RemoteFactory remote =
		[&remoteCalls](
			const std::string& plugin, gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
	{
		++remoteCalls;
		if (plugin != "test:counting")
			return nullptr;
		auto made = std::make_unique<CountingPlugin>(1, true);
		made->init();
		return made;
	};
	plugins::SlotInstances slots(jobs, [] {}, [](uint64_t /*generation*/) { return true; }, {}, remote);
	RenderSlot effect;
	effect.id = 1;
	effect.plugin = "test:counting";
	RenderSlot gain;
	gain.id = 2;
	gain.plugin = "builtin:gainPan";
	RenderSlot midi;
	midi.id = 3;
	midi.plugin = "builtin:chordGenerator";
	const std::vector<plugins::SlotInstances::Wanted> wanted{{&effect, 2}, {&gain, 2}, {&midi, 2}};
	slots.update(wanted, 48000.0, 128);
	jobs.run([] {}).get();
	slots.update(wanted, 48000.0, 128); // in the graph now
	CHECK(slots.status(1) == "active");
	CHECK(slots.processor(1) != nullptr);
	CHECK(slots.status(2) == "active");
	CHECK(slots.status(3) == "unavailable");
	CHECK(remoteCalls == 1);
}

TEST_CASE("an audio plugin slot that names a built-in MIDI effect is unavailable", "[unit]")
{
	plugins::HostManager jobs;
	plugins::SlotInstances slots(jobs, [] {}, [](uint64_t /*generation*/) { return true; });
	RenderSlot effect;
	effect.id = 1;
	effect.plugin = "builtin:chordGenerator";
	RenderSlot gain;
	gain.id = 2;
	gain.plugin = "builtin:gainPan";
	const std::vector<plugins::SlotInstances::Wanted> wanted{{&effect, 2}, {&gain, 2}};
	slots.update(wanted, 48000.0, 128);
	jobs.run([] {}).get();
	CHECK(slots.status(1) == "unavailable");
	CHECK(slots.processor(1) == nullptr);
	CHECK(slots.status(2) == "active");
}

TEST_CASE("the states saved for one caller stay as they are, and equal ones are kept once (#3055)", "[unit]")
{
	using Bytes = std::vector<uint8_t>;
	plugins::HostManager jobs;
	StatePlugin* made = nullptr;
	plugins::SlotInstances slots(
		jobs, [] {}, [](uint64_t /*generation*/) { return true; },
		[&made](const std::string& /*plugin*/, uint32_t /*channels*/,
			gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			auto plugin = std::make_unique<StatePlugin>();
			made = plugin.get();
			return plugin;
		});
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:state";
	slots.update({{&slot, 2}}, 48000.0, 128);
	jobs.run([] {}).get();
	REQUIRE(made != nullptr);
	// The plugin job thread has nothing to do between the saves, so the test can change the plugin there.
	const auto save = [&](std::optional<Bytes> state)
	{
		made->state = std::move(state);
		const plugins::SlotInstances::PendingStates pending = slots.saveStates();
		REQUIRE(pending.wait(gnubase::test::g_waitTimeout));
		return pending;
	};
	const auto stateOf = [](const plugins::SlotInstances::PendingStates& pending)
	{
		const plugins::SlotInstances::LiveStates states = pending.get();
		return states.count(1) != 0 ? states.at(1).state : nullptr;
	};

	const plugins::SlotInstances::PendingStates none = save(std::nullopt);
	const plugins::SlotInstances::PendingStates first = save(Bytes{1, 2, 3});
	const plugins::SlotInstances::PendingStates same = save(Bytes{1, 2, 3});
	const plugins::SlotInstances::PendingStates failed = save(std::nullopt);
	const plugins::SlotInstances::PendingStates second = save(Bytes{4});
	CHECK(stateOf(none) == nullptr);
	REQUIRE(stateOf(first) != nullptr);
	CHECK(*stateOf(first) == Bytes{1, 2, 3});
	CHECK(stateOf(same) == stateOf(first)); // the same buffer: many renders of one command hold it
	// A plugin that doesn't save has what it saved last by then, not what it saves later.
	CHECK(stateOf(failed) == stateOf(first));
	std::vector<uint64_t> outdated;
	static_cast<void>(failed.get(&outdated));
	CHECK(outdated == std::vector<uint64_t>{1});
	REQUIRE(stateOf(second) != nullptr);
	CHECK(*stateOf(second) == Bytes{4});
}

TEST_CASE("the slots' plugins get offline blocks while the engine renders offline, e.g. an export", "[unit]")
{
	plugins::HostManager jobs;
	CountingPlugin* made = nullptr;
	plugins::SlotInstances slots(
		jobs, [] {}, [](uint64_t /*generation*/) { return true; },
		[&made](const std::string& /*plugin*/, uint32_t /*channels*/,
			gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			auto plugin = std::make_unique<CountingPlugin>(1, true);
			made = plugin.get();
			return plugin;
		});
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:counting";
	const std::vector<plugins::SlotInstances::Wanted> wanted{{&slot, 2}};
	slots.update(wanted, 48000.0, 128);
	jobs.run([] {}).get();
	slots.update(wanted, 48000.0, 128); // in the graph now
	const std::shared_ptr<plugins::PluginSlot> processor = slots.processor(1);
	REQUIRE(processor != nullptr);
	REQUIRE(made != nullptr);
	std::vector<float> left(128);
	std::vector<float> right(128);
	processBlock(*processor, left, right);
	CHECK(made->mode == gnubase::plugin::ProcessMode::Realtime);
	slots.setProcessMode(gnubase::plugin::ProcessMode::Offline);
	processBlock(*processor, left, right);
	CHECK(made->mode == gnubase::plugin::ProcessMode::Offline);
	slots.setProcessMode(gnubase::plugin::ProcessMode::Realtime);
	processBlock(*processor, left, right);
	CHECK(made->mode == gnubase::plugin::ProcessMode::Realtime);
}

#ifdef __linux__
TEST_CASE("a slot's editor opens on Wayland while GNUbase names its window there, else on X11", "[unit]")
{
	using gnubase::plugin::WindowApi;
	plugins::HostManager jobs;
	EditorPlugin* made = nullptr;
	plugins::SlotInstances slots(
		jobs, [] {}, [](uint64_t /*generation*/) { return true; },
		[&made](const std::string& /*plugin*/, uint32_t /*channels*/,
			gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			auto plugin = std::make_unique<EditorPlugin>();
			made = plugin.get();
			return plugin;
		});
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:editor";
	slots.update({{&slot, 2}}, 48000.0, 128);
	jobs.run([] {}).get();
	slots.update({{&slot, 2}}, 48000.0, 128); // in the graph now
	REQUIRE(made != nullptr);
	const auto opens = [&]
	{
		made->createdOn.clear();
		plugins::SlotInstances::PendingEditor opening = slots.openEditor(1, false, 1.0);
		plugins::SlotInstances::PendingEditor closing = slots.closeEditor(1);
		CHECK(opening.result.get().ok);
		CHECK(closing.result.get().changed);
		return made->createdOn;
	};

	CHECK(opens() == std::vector{WindowApi::X11});
	CHECK(made->owner.empty());
	jobs.setEditorOwner("exported-7");
	CHECK(opens() == std::vector{WindowApi::Wayland});
	CHECK(made->owner == "exported-7");
	// Such as one that says it can, but finds something missing.
	made->showsNothingOn = WindowApi::Wayland;
	CHECK(opens() == std::vector{WindowApi::Wayland, WindowApi::X11});
}
#endif

TEST_CASE("plugin.setEditorScale scales a plugin's editors, the open ones at once", "[unit]")
{
	Engine engine;
	Client client(engine);
	std::vector<EditorPlugin*> made; // on the plugin job thread, which waitForPlugin and settle wait for
	engine.setRenderPluginFactory(
		[&made](const std::string& /*plugin*/, uint32_t /*channels*/,
			gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			auto plugin = std::make_unique<EditorPlugin>();
			made.push_back(plugin.get());
			return plugin;
		});
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
	const auto insert = [&](const char* plugin)
	{
		const Json slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}}).at("slot").at("id");
		waitForPlugin(client, slot);
		return slot;
	};
	const Json slot = insert("builtin:gainPan");
	insert("builtin:gainPan");
	const Json other = insert("builtin:eq");
	REQUIRE(made.size() == 3);
	const auto settle = [&] { engine.pluginHosts().run([] {}).get(); };
	const auto open = [&](const Json& which, Json parameters = Json::object())
	{
		parameters["slot"] = which;
		const Json job = run(client, "plugin.openEditor", std::move(parameters)).at("job");
		REQUIRE(gnubase::test::waitForJob(client, job.at("id").get<uint64_t>()).at("state") == "done");
	};

	CHECK(run(client, "plugin.setEditorScale", {{"slot", slot}, {"scale", 1.5}}) ==
		Json{{"plugin", "builtin:gainPan"}, {"scale", 1.5}});
	const auto setting = [&] { return run(client, "settings.get", {{"key", "plugins.editorScale"}}).at("value"); };
	CHECK(setting() == Json{{"builtin:gainPan", 1.5}});
	settle();
	CHECK(made[0]->scale == 0.0); // no editor is open
	open(slot);
	CHECK(made[0]->scale == 1.5);
	open(other, {{"scale", 2.0}});
	CHECK(made[2]->scale == 2.0); // another plugin has its own

	// On top of the UI scale, and at once for an open editor.
	run(client, "settings.set", {{"key", "ui.scale"}, {"value", 2.0}});
	run(client, "plugin.setEditorScale", {{"slot", slot}, {"scale", 0.75}});
	settle();
	CHECK(made[0]->scale == 1.5);
	CHECK(made[1]->scale == 0.0); // its editor isn't open
	CHECK(made[2]->scale == 2.0);
	run(client, "plugin.setEditorScale", {{"slot", slot}, {"scale", 1.0}});
	settle();
	CHECK(made[0]->scale == 2.0);
	CHECK(setting() == Json::object());

	CHECK(!client.call("plugin.setEditorScale", {{"slot", slot}, {"scale", 0.25}}).ok());
	CHECK(!client.call("plugin.setEditorScale", {{"slot", 9999}, {"scale", 1.5}}).ok());
}

TEST_CASE("resizing a slot's editor updates its tracked size and requires an open editor", "[unit]")
{
	plugins::HostManager jobs;
	EditorPlugin* made = nullptr;
	plugins::SlotInstances slots(
		jobs, [] {}, [](uint64_t /*generation*/) { return true; },
		[&made](const std::string& /*plugin*/, uint32_t /*channels*/,
			gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			auto plugin = std::make_unique<EditorPlugin>();
			made = plugin.get();
			return plugin;
		});
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:editor";
	slots.update({{&slot, 2}}, 48000.0, 128);
	jobs.run([] {}).get();
	slots.update({{&slot, 2}}, 48000.0, 128); // in the graph now
	REQUIRE(made != nullptr);
	REQUIRE(slots.status(1) == "active");

	plugins::SlotInstances::PendingEditor opening = slots.openEditor(1, false, 1.0);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult opened = opening.result.get();
	REQUIRE(opened.ok);
	CHECK(opened.changed);
	CHECK(opened.width == 640);
	CHECK(opened.height == 480);
	CHECK(opened.canResize);

	plugins::SlotInstances::PendingEditor resizing = slots.resizeEditor(1, 801, 601);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult resized = resizing.result.get();
	REQUIRE(resized.ok);
	CHECK(resized.width == 816);
	CHECK(resized.height == 608);

	plugins::SlotInstances::PendingEditor reopening = slots.openEditor(1, false, 1.0);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult reopened = reopening.result.get();
	REQUIRE(reopened.ok);
	CHECK(!reopened.changed);
	CHECK(reopened.width == 816);
	CHECK(reopened.height == 608);
	CHECK(reopened.canResize);

	plugins::SlotInstances::PendingEditor closing = slots.closeEditor(1);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult closed = closing.result.get();
	REQUIRE(closed.ok);
	CHECK(closed.changed);

	// A plugin that only has a floating editor opens that one.
	made->floatingOnly = true;
	plugins::SlotInstances::PendingEditor openingOther = slots.openEditor(1, false, 1.0);
	plugins::SlotInstances::PendingEditor closingOther = slots.closeEditor(1);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult other = openingOther.result.get();
	CHECK(other.ok);
	CHECK(other.floating);
	CHECK(closingOther.result.get().changed);

	const uint32_t callsAfterClose = made->guiCalls;
	plugins::SlotInstances::PendingEditor refused = slots.resizeEditor(1, 800, 600);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult rejected = refused.result.get();
	CHECK(!rejected.ok);
	CHECK(rejected.error == "the slot's editor isn't open");
	CHECK(made->guiCalls == callsAfterClose);

	made->failProcess = true;
	std::vector<float> left(128);
	std::vector<float> right(128);
	const std::shared_ptr<plugins::PluginSlot> processor = slots.processor(1);
	REQUIRE(processor != nullptr);
	processBlock(*processor, left, right);
	const uint32_t callsAfterFailure = made->guiCalls;
	plugins::SlotInstances::PendingEditor failedResize = slots.resizeEditor(1, 800, 600);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult failed = failedResize.result.get();
	CHECK(!failed.ok);
	CHECK(failed.error == "the plugin failed");
	CHECK(made->guiCalls == callsAfterFailure);
}

TEST_CASE("showing and hiding a slot's editor updates its tracked shown state", "[unit]")
{
	plugins::HostManager jobs;
	EditorPlugin* made = nullptr;
	plugins::SlotInstances slots(
		jobs, [] {}, [](uint64_t /*generation*/) { return true; },
		[&made](const std::string& /*plugin*/, uint32_t /*channels*/,
			gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			auto plugin = std::make_unique<EditorPlugin>();
			made = plugin.get();
			return plugin;
		});
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:editor";
	slots.update({{&slot, 2}}, 48000.0, 128);
	jobs.run([] {}).get();
	slots.update({{&slot, 2}}, 48000.0, 128); // in the graph now
	REQUIRE(made != nullptr);
	REQUIRE(slots.status(1) == "active");
	plugins::SlotInstances::PendingEditor opening = slots.openEditor(1, false, 1.0);
	jobs.run([] {}).get();
	REQUIRE(opening.result.get().ok);
	const uint32_t callsAfterOpen = made->guiCalls;

	plugins::SlotInstances::PendingEditor hiding = slots.setEditorShown(1, false);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult hidden = hiding.result.get();
	REQUIRE(hidden.ok);
	CHECK(hidden.changed);
	CHECK(!hidden.shown);
	CHECK(made->hides == 1);
	CHECK(made->guiCalls == callsAfterOpen + 1);

	// Hiding it again changes nothing and calls the plugin not at all.
	plugins::SlotInstances::PendingEditor hidingAgain = slots.setEditorShown(1, false);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult hiddenAgain = hidingAgain.result.get();
	REQUIRE(hiddenAgain.ok);
	CHECK(!hiddenAgain.changed);
	CHECK(!hiddenAgain.shown);
	CHECK(made->hides == 1);
	CHECK(made->guiCalls == callsAfterOpen + 1);

	plugins::SlotInstances::PendingEditor showing = slots.setEditorShown(1, true);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult shown = showing.result.get();
	REQUIRE(shown.ok);
	CHECK(shown.changed);
	CHECK(shown.shown);
	CHECK(made->guiCalls == callsAfterOpen + 2);

	plugins::SlotInstances::PendingEditor closing = slots.closeEditor(1);
	jobs.run([] {}).get();
	REQUIRE(closing.result.get().changed);
	const uint32_t callsAfterClose = made->guiCalls;
	plugins::SlotInstances::PendingEditor refused = slots.setEditorShown(1, true);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult rejected = refused.result.get();
	CHECK(!rejected.ok);
	CHECK(rejected.error == "the slot's editor isn't open");
	CHECK(made->guiCalls == callsAfterClose);

	plugins::SlotInstances::PendingEditor reopening = slots.openEditor(1, false, 1.0);
	jobs.run([] {}).get();
	REQUIRE(reopening.result.get().ok);
	made->failProcess = true;
	std::vector<float> left(128);
	std::vector<float> right(128);
	const std::shared_ptr<plugins::PluginSlot> processor = slots.processor(1);
	REQUIRE(processor != nullptr);
	processBlock(*processor, left, right);
	const uint32_t callsAfterFailure = made->guiCalls;
	plugins::SlotInstances::PendingEditor failed = slots.setEditorShown(1, false);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult error = failed.result.get();
	CHECK(!error.ok);
	CHECK(error.error == "the plugin failed");
	CHECK(made->guiCalls == callsAfterFailure);
}

TEST_CASE("a plugin reporting its editor destroyed still gets the GUI destroyed without a hide", "[unit]")
{
	plugins::HostManager jobs;
	EditorPlugin* made = nullptr;
	gnubase::plugin::Host* host = nullptr;
	plugins::SlotInstances slots(
		jobs, [] {}, [](uint64_t /*generation*/) { return true; },
		[&made, &host](const std::string& /*plugin*/, uint32_t /*channels*/,
			gnubase::plugin::Host& pluginHost) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			auto plugin = std::make_unique<EditorPlugin>();
			made = plugin.get();
			host = &pluginHost;
			return plugin;
		});
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:editor";
	slots.update({{&slot, 2}}, 48000.0, 128);
	jobs.run([] {}).get();
	slots.update({{&slot, 2}}, 48000.0, 128); // in the graph now
	REQUIRE(made != nullptr);
	REQUIRE(host != nullptr);
	REQUIRE(slots.status(1) == "active");

	plugins::SlotInstances::PendingEditor opening = slots.openEditor(1, false, 1.0);
	jobs.run([] {}).get();
	REQUIRE(opening.result.get().ok);
	REQUIRE(made->created);

	auto* hostGui = gnubase::plugin::extension<gnubase::plugin::HostGui>(*host);
	REQUIRE(hostGui != nullptr);
	hostGui->guiClosed(true);
	CHECK(!made->created);
	CHECK(made->hides == 0);
	CHECK(made->destroys == 1);

	plugins::SlotInstances::PendingEditor reopening = slots.openEditor(1, false, 1.0);
	jobs.run([] {}).get();
	const plugins::SlotInstances::EditorResult reopened = reopening.result.get();
	REQUIRE(reopened.ok);
	CHECK(reopened.width == 640);
	CHECK(reopened.height == 480);
	CHECK(made->created);
}

TEST_CASE("the engine closes while plugins in slots are made and changed", "[integration]")
{
	for (int i = 0; i < 5; ++i)
	{
		Engine engine;
		Client client(engine);
		const ObjectId channel = monitorSine(client, 500.0, -24.0);
		run(client, "audio.start");
		insert(client, channel, "builtin:eq");
		const Json limiter = insert(client, channel, "builtin:limiter");
		run(client, "plugin.set", {{"slot", limiter}, {"active", false}});
		// The engine goes now, with the plugins' jobs queued.
	}
	SUCCEED();
}

TEST_CASE("plugin.changed announces a slot once its plugin's status changed", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	const Json slot = insert(client, channel, "builtin:eq");
	waitForPlugin(client, slot, "active");
	run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	waitForPlugin(client, slot, "inactive");
	run(client, "audio.updatePlugins"); // announces nothing new

	const std::vector<Json> announced = events(client)["plugin.changed"];
	std::vector<std::string> statuses;
	statuses.reserve(announced.size());
	for (const Json& changed : announced)
		statuses.push_back(changed.at("slot").at("status").get<std::string>());
	REQUIRE(!statuses.empty());
	CHECK(std::count(statuses.begin(), statuses.end(), "active") >= 1);
	CHECK(std::count(statuses.begin(), statuses.end(), "inactive") == 1);
	CHECK(statuses.back() == "inactive");
}

namespace
{
	// SlotInstances whose slots all get a CountingPlugin, with the audio thread's newest graph in started; asked counts
	// how often they ask whether a generation is retired.
	struct RetiringSlots
	{
		plugins::HostManager jobs;
		std::atomic<uint64_t> started{1};
		std::atomic<int> asked{0};
		plugins::SlotInstances slots{jobs, [] {},
			[this](uint64_t generation)
			{
				++asked;
				return started.load() >= generation;
			},
			[](const std::string& /*plugin*/, uint32_t /*channels*/,
				gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
			{ return std::make_unique<CountingPlugin>(1, true); }};
		RenderSlot slot;

		// Makes the slot's plugin and puts it into the graph.
		RetiringSlots()
		{
			slot.id = 1;
			slot.plugin = "test:counting";
			update();
			jobs.run([] {}).get();
			update();
		}

		void update() { slots.update({{&slot, 2}}, 48000.0, 128); }

		// How often retired was asked once that stopped changing for 20 ms.
		int settled() const
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			int seen = asked;
			auto since = std::chrono::steady_clock::now();
			while (std::chrono::steady_clock::now() < deadline &&
				(seen == 0 || std::chrono::steady_clock::now() - since < std::chrono::milliseconds(20)))
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				if (asked != seen)
				{
					seen = asked;
					since = std::chrono::steady_clock::now();
				}
			}
			return seen;
		}

		// Waits until the slot's plugin has the status.
		bool waitFor(const std::string& wanted) const
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (slots.status(1) != wanted && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			return slots.status(1) == wanted;
		}
	};
}

TEST_CASE("a plugin leaving the graph waits for the audio thread's signal, and nothing polls meanwhile", "[unit]")
{
	RetiringSlots retiring;
	REQUIRE(retiring.slots.processor(1) != nullptr);
	REQUIRE(retiring.slots.status(1) == "active");

	// Deactivated: it leaves the graph of generation 2, which the audio thread hasn't started yet.
	retiring.slot.active = false;
	retiring.update();
	CHECK(retiring.slots.processor(1) == nullptr);
	retiring.slots.retire(2);
	// Once when it was retired, or twice if the retirer thread had just started; then not again and again.
	const int asked = retiring.settled();
	CHECK(asked >= 1);
	CHECK(asked <= 2);
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	retiring.jobs.run([] {}).get(); // other jobs run meanwhile
	CHECK(retiring.slots.status(1) == "loading");
	CHECK(retiring.asked == asked);

	// The audio thread starts generation 2 and says so: the plugin is deactivated right away.
	retiring.started = 2;
	retiring.slots.wake();
	CHECK(retiring.waitFor("inactive"));
	CHECK(retiring.asked == asked + 1);

	// Waking without a new graph changes nothing.
	retiring.slot.active = true;
	retiring.update();
	retiring.slots.retire(3);
	retiring.slots.wake();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (retiring.asked < asked + 3 && std::chrono::steady_clock::now() < deadline) // for retire and the wake
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	CHECK(retiring.asked == asked + 3);
	retiring.jobs.run([] {}).get();
	CHECK(retiring.slots.status(1) == "loading");
	retiring.started = 3;
	retiring.slots.wake();
	CHECK(retiring.waitFor("active"));
}

TEST_CASE("slots close while a plugin waits for the audio thread to leave its graph", "[unit]")
{
	for (const bool active : {false, true})
	{
		RetiringSlots retiring;
		retiring.slot.active = active;
		if (active)
			retiring.slot.plugin = "test:other"; // replaced: the old plugin is destroyed once retired
		retiring.update();
		// The audio thread never starts generation 2: the slots go now, without waiting for it.
		retiring.slots.retire(2);
	}
	SUCCEED();
}

namespace
{
	// Holds the plugin job thread until open or the end of its scope, so that what a command queues there waits and the
	// command's events show the status before. Goes before the engine.
	class JobGate
	{
	public:
		explicit JobGate(Engine& engine)
		{
			static_cast<void>(engine.pluginHosts().run([gate = m_gate] { gate->wait(); }));
		}
		~JobGate() { open(); }
		JobGate(const JobGate&) = delete;
		JobGate& operator=(const JobGate&) = delete;
		JobGate(JobGate&&) = delete;
		JobGate& operator=(JobGate&&) = delete;

		void open() noexcept
		{
			if (!std::exchange(m_opened, true))
				m_gate->release();
		}

	private:
		std::shared_ptr<gnubase::rt::Semaphore> m_gate = std::make_shared<gnubase::rt::Semaphore>();
		bool m_opened = false;
	};

	// Waits for an event that matches, and returns the events that came until then, the one that matched last; empty
	// if none did within 10 s.
	template <typename Match> std::vector<Event> eventsUntil(Client& client, const std::string& name, Match match)
	{
		std::vector<Event> received;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = client.wait(std::chrono::milliseconds(50));
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event == nullptr)
				continue;
			received.push_back(*event);
			if (event->name == name && match(event->data))
				return received;
		}
		return {};
	}

	// The statuses plugin.changed announced among the events, and the events of the same command after them, by slot.
	std::map<ObjectId, std::vector<std::string>> announcedStatuses(Client& client, std::vector<Event> received)
	{
		run(client, "audio.get"); // after the events of the commands before it
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				received.push_back(*event);
		std::map<ObjectId, std::vector<std::string>> statuses;
		for (const Event& event : received)
			if (event.name == "plugin.changed")
				statuses[event.data.at("slot").at("id").get<ObjectId>()].push_back(
					event.data.at("slot").at("status").get<std::string>());
		return statuses;
	}
}

TEST_CASE("plugin.changed announces the slots whose status changes when the device closes or opens", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	const Json eq = insert(client, channel, "builtin:eq");
	const Json limiter = insert(client, channel, "builtin:limiter");
	run(client, "plugin.set", {{"slot", limiter}, {"active", false}});
	waitForPlugin(client, eq, "active");
	waitForPlugin(client, limiter, "inactive");
	events(client);

	// A reset closes the device and opens it again as it was: no slot's status changes.
	run(client, "audio.reset");
	CHECK(events(client)["plugin.changed"].empty());

	// The device goes away.
	run(client, "audio.simulateDeviceLoss", {{"connected", false}});
	std::vector<Event> received =
		eventsUntil(client, "audio.changed", [](const Json& data) { return !data.at("lost").is_null(); });
	REQUIRE(!received.empty());
	std::map<ObjectId, std::vector<std::string>> statuses = announcedStatuses(client, received);
	CHECK(statuses[eq.get<ObjectId>()] == std::vector<std::string>{"noDevice"});
	CHECK(statuses[limiter.get<ObjectId>()] == std::vector<std::string>{"noDevice"});
	CHECK(status(client, eq) == "noDevice");
	// A slot added meanwhile has no device either.
	const Json added = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot");
	CHECK(added.at("status") == "noDevice");
	const Json& gain = added.at("id");

	// It returns, with the same format: the plugins are as they were, and the new one is made, from noDevice to
	// loading in the events of the command that opened the device.
	{
		const JobGate gate(engine);
		run(client, "audio.simulateDeviceLoss", {{"connected", true}});
		received = eventsUntil(client, "audio.changed",
			[](const Json& data) { return data.at("lost").is_null() && !data.at("device").is_null(); });
		REQUIRE(!received.empty());
		statuses = announcedStatuses(client, received);
		CHECK(statuses[eq.get<ObjectId>()] == std::vector<std::string>{"active"});
		CHECK(statuses[limiter.get<ObjectId>()] == std::vector<std::string>{"inactive"});
		CHECK(statuses[gain.get<ObjectId>()] == std::vector<std::string>{"loading"});
	}
	waitForPlugin(client, gain, "active");
	events(client);
	run(client, "audio.updatePlugins");
	CHECK(events(client)["plugin.changed"].empty());

	// Another sample rate activates the active plugin again: loading until its job ran, then active. So does a new
	// project sample rate, which the device follows.
	for (const auto& [command, parameters] : std::vector<std::pair<std::string, Json>>{
			 {"audio.set", {{"sampleRate", 44100.0}}}, {"project.set", {{"sampleRate", 96000.0}}}})
	{
		INFO(command);
		JobGate gate(engine);
		run(client, command, parameters);
		statuses = announcedStatuses(client, {});
		CHECK(statuses[eq.get<ObjectId>()] == std::vector<std::string>{"loading"});
		CHECK(statuses.count(limiter.get<ObjectId>()) == 0);
		gate.open();
		waitForPlugin(client, eq, "active");
		statuses = announcedStatuses(client, {});
		CHECK(statuses[eq.get<ObjectId>()] == std::vector<std::string>{"active"});
	}
	CHECK(run(client, "audio.get").at("device").at("sampleRate") == 96000.0);
}

TEST_CASE("a plugin leaving the graph goes when the device stops before it starts the new graph", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	// Blocks of about a second: the audio thread doesn't get to the new graph before the device stops.
	run(client, "audio.setDevice", {{"sampleRate", 8000.0}, {"blockSize", 8192}});
	const Json slot = insert(client, channel, "builtin:gainPan");
	waitForPlugin(client, slot, "active");
	run(client, "audio.start");
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (run(client, "audio.get").at("position").get<int64_t>() == 0 && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	run(client, "audio.stop");
	waitForPlugin(client, slot, "inactive"); // nothing else wakes the retirer
}

TEST_CASE("a loaded project's audio slot that names a built-in MIDI effect is unavailable and passes the audio",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	const Json slot = insert(client, channel, "builtin:gainPan");
	waitForPlugin(client, slot, "active");
	setParameter(client, channel, slot, g_gain, -12.0);
	CHECK_THAT(peakDb(client), WithinAbs(-36.0, 0.1));

	// The file names a MIDI effect in the slot, which slotFromJson keeps as any <format>:<id>.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "midi effect in a slot.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	Json saved = Json::parse(entries.at("gnubase.json"));
	Json& slots = saved.at("project").at("slots");
	REQUIRE(slots.size() == 1);
	slots[0]["plugin"] = "builtin:chordGenerator";
	slots[0].erase("parameters");
	entries["gnubase.json"] = saved.dump();
	gnubase::test::writeZip(file, entries);
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});

	waitForPlugin(client, slot, "unavailable");
	CHECK(run(client, "plugin.get", {{"slot", slot}}).at("slot").at("plugin") == "builtin:chordGenerator");
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.01));
}

namespace
{
	// The peak levels in dBFS of the device's channels 0 and 1 in the last of three rendered blocks.
	std::pair<double, double> outputPeaksDb(Client& client)
	{
		run(client, "audio.render", {{"frames", 3 * g_block}});
		const auto captured = run(client, "audio.analyze", {{"channels", {0, 1}}}).at("frames").get<int64_t>();
		const Json measured =
			run(client, "audio.analyze", {{"channels", {0, 1}}, {"start", captured - g_block}, {"frames", g_block}});
		const auto db = [](const Json& channel)
		{
			const double peak = channel.at("peak").get<double>();
			return peak > 0.0 ? 20.0 * std::log10(peak) : -200.0;
		};
		return {db(measured.at("channels").at(0)), db(measured.at("channels").at(1))};
	}

	// A mono audio track with no input, panned to one side of the device's stereo output: with no input there is no
	// monitoring gate, so it plays what the graph feeds it, as a group channel does.
	ObjectId monoTrack(Client& client, double pan)
	{
		const ObjectId channel =
			run(client, "track.add", {{"type", "audio"}, {"format", "mono"}}).at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"pan", pan}, {"input", 0}});
		return channel;
	}

	// The index of a graph.get node of a kind and object.
	size_t nodeAt(const Json& nodes, const char* kind, const Json& object)
	{
		const auto found = std::find_if(nodes.begin(), nodes.end(),
			[kind, &object](const Json& node) { return node.at("kind") == kind && node.at("object") == object; });
		REQUIRE(found != nodes.end());
		return static_cast<size_t>(std::distance(nodes.begin(), found));
	}
}

TEST_CASE(
	"a slot's split output plays its stereo pair into two mono tracks and silences its own channel", "[integration]")
{
	Engine engine;
	Client client(engine);
	// A stereo track that monitors a sine, with a gain/pan slot panned hard left: the plugin's output is left only.
	const ObjectId source = monitorSine(client, 500.0, -24.0);
	const Json slot = insert(client, source, "builtin:gainPan");
	waitForPlugin(client, slot, "active");
	setParameter(client, source, slot, 1, -1.0); // Pan
	// Two mono tracks, the left one on the device's left output, the right one on its right; the source on the right.
	const ObjectId left = monoTrack(client, -1.0);
	const ObjectId right = monoTrack(client, 1.0);
	run(client, "channel.set", {{"channel", source}, {"pan", 1.0}});

	// Split on: the left mono track carries the plugin's left side on the device's left; the right one gets the
	// plugin's silent right side, and the source's own channel is silent too, though it plays on the right.
	run(client, "plugin.set", {{"slot", slot}, {"split", {{"left", left}, {"right", right}}}});
	const auto [leftDb, rightDb] = outputPeaksDb(client);
	CHECK_THAT(leftDb, WithinAbs(-24.0, 0.1));
	CHECK_THAT(rightDb, WithinAbs(-200.0, 0.1));

	// In the graph the slot feeds the two mono channels' nodes, by a mapped connection each, and no longer its own
	// channel's: the slot node passes its input on, and the channel node after it receives nothing.
	const Json nodes = run(client, "graph.get").at("nodes");
	const size_t slotNode = nodeAt(nodes, "pluginSlot", slot);
	CHECK(nodes.at(slotNode).at("audioInputs") ==
		Json::array({static_cast<int64_t>(nodeAt(nodes, "channelSource", source))}));
	CHECK(nodes.at(nodeAt(nodes, "channel", source)).at("audioInputs") == Json::array());
	CHECK(nodes.at(nodeAt(nodes, "channel", left)).at("audioInputs") == Json::array({static_cast<int64_t>(slotNode)}));
	CHECK(nodes.at(nodeAt(nodes, "channel", right)).at("audioInputs") == Json::array({static_cast<int64_t>(slotNode)}));

	// Split off with the plugin panned center: the mono tracks get nothing, and the source's own stereo output plays
	// again, panned right.
	run(client, "plugin.set", {{"slot", slot}, {"split", nullptr}});
	setParameter(client, source, slot, 1, 0.0); // Pan
	const auto [offLeftDb, offRightDb] = outputPeaksDb(client);
	CHECK_THAT(offLeftDb, WithinAbs(-200.0, 0.1));
	CHECK_THAT(offRightDb, WithinAbs(-24.0, 0.1));

	// Split on again with the plugin panned center: each side reaches its own track, and the source's own output would
	// add 6 dB where it plays had it not gone silent.
	run(client, "plugin.set", {{"slot", slot}, {"split", {{"left", left}, {"right", right}}}});
	setParameter(client, source, slot, 1, 0.0);
	const auto [centerLeftDb, centerRightDb] = outputPeaksDb(client);
	CHECK_THAT(centerLeftDb, WithinAbs(-24.0, 0.1));
	CHECK_THAT(centerRightDb, WithinAbs(-24.0, 0.1));
}

TEST_CASE("a split slot on a mono channel runs in stereo, so both sides of the plugin's output reach their tracks",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	// A mono track that monitors a sine, with a gain/pan slot panned hard left.
	const ObjectId source =
		run(client, "track.add", {{"type", "audio"}, {"format", "mono"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", source}, {"monitor", true}, {"pan", 1.0}});
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"captureSeconds", 60},
			{"input",
				{{"processor", "sine"},
					{"parameters", {{"Frequency", 500.0}, {"Level", std::pow(10.0, -24.0 / 20.0)}}}}}});
	const Json slot = insert(client, source, "builtin:gainPan");
	waitForPlugin(client, slot, "active"); // made for one channel
	const ObjectId left = monoTrack(client, -1.0);
	const ObjectId right = monoTrack(client, 1.0);

	// Split on: the plugin is made again for two channels, and its node runs in stereo, so its right side survives to
	// the right track. The mono channel feeds it through the usual mono to stereo conversion, at the pan law's
	// center gain (unity with the default 0 dB law).
	run(client, "plugin.set", {{"slot", slot}, {"split", {{"left", left}, {"right", right}}}});
	waitForPlugin(client, slot, "active");
	setParameter(client, source, slot, 1, -1.0); // Pan
	const Json nodes = run(client, "graph.get").at("nodes");
	const size_t slotNode = nodeAt(nodes, "pluginSlot", slot);
	CHECK(nodes.at(slotNode).at("format") == "stereo");
	CHECK(nodes.at(slotNode).at("channels") == 2);

	const auto [leftDb, rightDb] = outputPeaksDb(client);
	CHECK_THAT(leftDb, WithinAbs(-24.0, 0.1));
	CHECK_THAT(rightDb, WithinAbs(-200.0, 0.1)); // the plugin's silent right side, and the silent source channel
}

#ifndef GNUBASE_NO_TEST_PLUGINS
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

namespace
{
	constexpr size_t g_vst3LatencyFrames = 64;
	constexpr size_t g_vst3RenderFrames = 1024;

	std::filesystem::path vst3LatencyPlugin()
	{
		return std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "vst3" / "gnubase-test-latency.vst3";
	}

	// Scans a VST3 file with one plugin and returns the plugin's id.
	std::string scanVst3Plugin(Client& client, const std::filesystem::path& path)
	{
		const Json started =
			run(client, "plugins.scan", {{"paths", Json::array({path.u8string()})}, {"timeout", 30000}});
		CHECK(started.at("started") == true);
		const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
		REQUIRE(scanned.has_value());
		const Json result = scanned.value_or(Json::object());
		INFO(result.dump());
		REQUIRE(result.at("plugins").size() == 1);
		const Json& plugins = result.at("plugins").at(0).at("plugins");
		REQUIRE(plugins.size() == 1);
		return plugins.at(0).get<std::string>();
	}

	// Two monitored tracks with the same sine: with the plugin, one carries it through the scanned VST3 latency
	// effect, which delays it by its reported latency; the graph compensates the other path by as much.
	std::vector<float> renderVst3Latency(
		bool withPlugin, const char* mode, int threads, const std::filesystem::path& bundle = vst3LatencyPlugin())
	{
		Engine engine;
		Client client(engine);
		engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
		gnubase::test::setPatientDeadlines(engine);
		run(client, "pluginhost.setMode", {{"mode", mode}});
		std::string plugin;
		if (withPlugin)
			plugin = scanVst3Plugin(client, bundle);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 1000.0}, {"Level", 0.5}}}}}});
		const ObjectId first = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		const ObjectId second = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", first}, {"monitor", true}});
		run(client, "channel.set", {{"channel", second}, {"monitor", true}});
		if (withPlugin)
		{
			const Json slot =
				run(client, "plugin.insert", {{"channel", second}, {"plugin", plugin}}).at("slot").at("id");
			waitForPlugin(client, slot, "active");
			CHECK(run(client, "channel.latency", {{"channels", {second}}}).at("channels").at(0).at("total") ==
				static_cast<int64_t>(g_vst3LatencyFrames));
		}
		run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		run(client, "audio.render", {{"frames", g_vst3RenderFrames}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", g_vst3RenderFrames}})
			.at("samples")
			.get<std::vector<float>>();
	}

	// The effect's output against the same tracks' without it: silence for the latency, then the same samples.
	void checkDelayed(const std::vector<float>& rendered, const std::vector<float>& plain)
	{
		REQUIRE(plain.size() == g_vst3RenderFrames);
		REQUIRE(rendered.size() == plain.size());
		for (size_t i = 0; i < g_vst3LatencyFrames; ++i)
			CHECK(rendered[i] == 0.0f);
		for (size_t i = g_vst3LatencyFrames; i < g_vst3RenderFrames; ++i)
			CHECK(rendered[i] == plain[i - g_vst3LatencyFrames]);
	}

	// A name with letters beyond ASCII, the last in no Western code page: "Gerät 音".
	constexpr const char* g_foreignName = "Ger\xC3\xA4t \xE9\x9F\xB3";

	// Copies the VST3 latency effect's bundle and returns the copy's binary. On Windows and Linux the binary has the
	// bundle's name, so it is renamed too; on macOS the bundle's Info.plist names it.
	std::filesystem::path copyVst3Latency(const std::filesystem::path& bundle)
	{
		const std::filesystem::path source = vst3LatencyPlugin();
		std::filesystem::create_directories(bundle.parent_path());
		std::filesystem::copy(
			source, bundle, std::filesystem::copy_options::recursive | std::filesystem::copy_options::copy_symlinks);
#ifdef __APPLE__
		return bundle / "Contents" / "MacOS" / source.stem();
#else
#ifdef _WIN32
		const std::string extension = ".vst3";
#else
		const std::string extension = ".so";
#endif
		// Contents/<architecture>/<name>, the only architecture that the test plugins are built for
		for (const auto& folder : std::filesystem::directory_iterator(bundle / "Contents"))
		{
			const std::filesystem::path original = folder.path() / (source.stem().string() + extension);
			if (!std::filesystem::exists(original))
				continue;
			std::filesystem::path binary = folder.path() / bundle.stem();
			binary += extension;
			std::filesystem::rename(original, binary);
			return binary;
		}
		throw std::logic_error("the test plugin has no binary");
#endif
	}
}

TEST_CASE("a scanned VST3 latency effect in an insert slot renders sample-exactly and latency-compensated in every "
		  "hosting mode",
	"[integration]")
{
	const std::vector<float> plain = renderVst3Latency(false, "shared", 1);
	REQUIRE(plain.size() == g_vst3RenderFrames);
	CHECK(std::any_of(plain.begin(), plain.end(), [](float sample) { return sample != 0.0f; }));
	for (const char* mode : {"shared", "perVendor", "perPlugin", "perInstance"})
	{
		CAPTURE(mode);
		checkDelayed(renderVst3Latency(true, mode, 1), plain);
	}
	checkDelayed(renderVst3Latency(true, "perVendor", 8), plain);
}

TEST_CASE("a VST3 bundle scans, loads and plays from a path with letters beyond ASCII", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path foreign = std::filesystem::u8path(g_foreignName);
	std::filesystem::path bundle;
	SECTION("in the name of a folder above it")
	{
		bundle = dir.path() / foreign / "latency.vst3";
	}
	SECTION("in its own name")
	{
		bundle = dir.path() / foreign;
		bundle += ".vst3";
	}
	copyVst3Latency(bundle);
	const std::vector<float> plain = renderVst3Latency(false, "shared", 1);
	checkDelayed(renderVst3Latency(true, "shared", 1, bundle), plain);
}

TEST_CASE("the error of a VST3 bundle that doesn't load names its path in UTF-8", "[integration]")
{
	const gnubase::test::TempDir dir;
	std::filesystem::path bundle = dir.path() / std::filesystem::u8path(g_foreignName);
	bundle += ".vst3";
	const std::filesystem::path binary = copyVst3Latency(bundle);
	[[maybe_unused]] std::string windowsError = "LoadLibraryW failed";
	SECTION("its binary is no library")
	{
		std::ofstream(binary, std::ios::binary | std::ios::trunc) << "no plugin";
	}
	SECTION("its binary is missing")
	{
		std::filesystem::remove(binary);
	}
	SECTION("its binary is a folder")
	{
		std::filesystem::remove(binary);
		std::filesystem::create_directories(binary);
		windowsError = "the bundle's binary is a folder";
	}

	// Loaded in a plugin host process, which turns off Windows' message about a broken library.
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	run(client, "plugins.scan", {{"paths", Json::array({bundle.u8string()})}, {"timeout", 30000}});
	const Json scanned = gnubase::test::waitForEvent(client, "plugins.scanned").value_or(Json());
	REQUIRE(scanned.is_object());
	REQUIRE(scanned.at("blocklisted").size() == 1);
	const Json& reason = scanned.at("blocklisted").at(0).at("reason");
	CHECK_NOTHROW(reason.dump()); // throws for text that isn't UTF-8
	CHECK_THAT(reason.get<std::string>(), StartsWith("cannot load the VST3 module " + bundle.u8string() + ": "));
#ifdef _WIN32
	// The SDK words a failed load in two ways: Windows has no complete text for a file that is no library.
	CHECK_THAT(reason.get<std::string>(), ContainsSubstring(windowsError));
	CHECK_THAT(reason.get<std::string>(), ContainsSubstring(binary.u8string()));
#endif
}

TEST_CASE("a scanned CLAP analyzer plugin is an effect that can be inserted and passes its audio through unchanged",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	gnubase::test::setPatientDeadlines(engine);
	const std::string path =
		(std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-analyzer.clap").u8string();
	const Json started = run(client, "plugins.scan", {{"paths", Json::array({path})}, {"timeout", 30000}});
	CHECK(started.at("started") == true);
	const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());

	const std::string id = "clap:org.gnubase.test.analyzer";
	const Json state = run(client, "plugins.get");
	Json plugin = nullptr;
	for (const Json& each : state.at("plugins"))
		if (each.at("id") == id)
			plugin = each;
	REQUIRE(!plugin.is_null());
	CHECK(plugin.at("kind") == "effect");
	CHECK(plugin.at("features") == Json::array({"analyzer"}));
	CHECK(std::find(plugin.at("collections").begin(), plugin.at("collections").end(), "Default") !=
		plugin.at("collections").end());
	const Json defaultCollection = state.at("collections").at("effect").at("collections").at(0);
	REQUIRE(defaultCollection.at("name") == "Default");
	bool listed = false;
	for (const Json& entry : defaultCollection.at("entries"))
		if (entry.at("type") == "plugin" && entry.at("id") == id)
			listed = true;
	CHECK(listed);

	const auto setUpDevice = [](Client& renderClient)
	{
		run(renderClient, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 1000.0}, {"Level", 0.5}}}}}});
		const ObjectId channel =
			run(renderClient, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		run(renderClient, "channel.set", {{"channel", channel}, {"monitor", true}});
		return channel;
	};
	Engine dryEngine;
	Client dryClient(dryEngine);
	setUpDevice(dryClient);
	run(dryClient, "audio.render", {{"frames", g_vst3RenderFrames}});
	const std::vector<float> dry =
		run(dryClient, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", g_vst3RenderFrames}})
			.at("samples")
			.get<std::vector<float>>();

	const ObjectId channel = setUpDevice(client);
	const Json slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", id}}).at("slot").at("id");
	waitForPlugin(client, slot, "active");
	run(client, "audio.render", {{"frames", g_vst3RenderFrames}});
	const std::vector<float> wet =
		run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", g_vst3RenderFrames}})
			.at("samples")
			.get<std::vector<float>>();
	REQUIRE(wet.size() == dry.size());
	CHECK(wet == dry);
}

namespace
{
	// Inserts a plugin of the test plugin host into a slot, as if the engine had loaded it before.
	Json insertHosted(Engine& engine, Client& client, ObjectId channel, const std::string& plugin)
	{
		engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
		// A block that is late on a busy machine isn't silence here.
		engine.pluginHosts().setDeadlines(gnubase::plugin::remote::Deadlines{}.patient());
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = plugin;
		descriptor.format = "test";
		descriptor.name = plugin;
		descriptor.vendor = "GNUbase";
		descriptor.features = {"audio-effect"};
		engine.pluginManager().noteLoaded({plugin, "", "GNUbase"}, descriptor);
		return insert(client, channel, plugin.c_str());
	}

	// Waits until the plugin's failure is reported, and returns the instance pluginhost.reload takes.
	uint64_t failedInstance(Client& client, const std::string& plugin)
	{
		const std::optional<Json> failed = gnubase::test::waitForEvent(
			client, "plugin.failed", [&plugin](const Json& data) { return data.at("plugin") == plugin; });
		INFO("no plugin.failed for " << plugin);
		REQUIRE(failed.has_value());
		return failed ? failed->at("instance").get<uint64_t>() : 0;
	}

	// Reloads the instance and returns the name of the first event that tells how that went.
	std::string reload(Client& client, uint64_t instance)
	{
		run(client, "pluginhost.reload", {{"instance", instance}});
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = client.wait(std::chrono::milliseconds(100));
			const Event* const event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event != nullptr && (event->name == "plugin.recovered" || event->name == "plugin.reloadFailed") &&
				event->data.at("instance") == instance)
				return event->name;
		}
		return "no event";
	}

	// Kills the plugin's host process and waits until the plugin has failed.
	void killHost(plugins::HostManager& hosts, const gnubase::plugin::remote::RemotePlugin& plugin)
	{
		REQUIRE(hosts.kill(plugin.host()->processId()));
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (
			plugin.failure() == gnubase::plugin::remote::Failure::None && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		REQUIRE(plugin.failure() != gnubase::plugin::remote::Failure::None);
	}

	// Reloads the instance without an engine; the error, or "" if it recovered.
	std::string reload(plugins::HostManager& hosts, uint64_t instance)
	{
		REQUIRE(hosts.reloadInstance(instance).empty());
		hosts.run([] {}).get();
		const std::vector<plugins::PluginRecovery> recoveries = hosts.takeRecoveries();
		REQUIRE(recoveries.size() == 1);
		CHECK(recoveries[0].recovered == recoveries[0].error.empty());
		return recoveries[0].error;
	}

	// How many plugin instances live in the host process.
	size_t instancesIn(gnubase::plugin::remote::HostConnection& host)
	{
		namespace remote = gnubase::plugin::remote;
		remote::Writer request;
		request.u8(static_cast<uint8_t>(gnubase::plugin::StateContext::Project));
		size_t instances = 0;
		const uint32_t next = host.newInstance();
		for (uint32_t id = 1; id < next; ++id)
			instances +=
				host.request(remote::Message::SaveState, id, request.data(), std::chrono::seconds(30)).ok ? 1 : 0;
		return instances;
	}

	std::vector<uint8_t> savedState(gnubase::plugin::Plugin& plugin)
	{
		std::vector<uint8_t> state;
		REQUIRE(gnubase::plugin::extension<gnubase::plugin::State>(plugin)->saveState(
			state, gnubase::plugin::StateContext::Project));
		return state;
	}

	// Compares without printing thousands of bytes when a check fails.
	bool sameBytes(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
	{
		return a == b;
	}

	// A hosted test:lateparams in a slot that is active, for offline blocks.
	struct LateParams
	{
		static plugins::HostManager::Options options()
		{
			plugins::HostManager::Options options;
			options.executable = GNUBASE_PLUGINHOST;
			options.deadlines.query = std::chrono::seconds(30);
			return options;
		}

		// Deadlines that let a block the plugin holds return late after 100 ms, without the plugin failing as hung.
		static plugins::HostManager::Options heldOptions()
		{
			plugins::HostManager::Options result = options();
			result.deadlines.offline = std::chrono::milliseconds(100);
			result.deadlines.hang = std::chrono::minutes(5);
			return result;
		}

		LateParams() : LateParams(options()) {}

		explicit LateParams(const plugins::HostManager::Options& chosen) : hosts(chosen)
		{
			auto created = hosts.create({"test:lateparams", "", "GNUbase"}, &host);
			REQUIRE(created->init());
			remote = created.get();
			instance = hosts.instanceOf(*remote);
			slot = std::make_unique<plugins::PluginSlot>(std::move(created));
			slot->setProcessMode(gnubase::plugin::ProcessMode::Offline);
			REQUIRE(slot->activate(48000.0, 128));
		}

		void block(const std::map<uint32_t, double>& values = {}) const
		{
			if (!values.empty())
				slot->setParameters(values);
			std::vector<float> left(128);
			std::vector<float> right(128);
			processBlock(*slot, left, right);
		}

		void flush(uint32_t param, double value) const
		{
			gnubase::plugin::EventList in(1);
			gnubase::plugin::EventList out(1);
			gnubase::plugin::Event event;
			event.type = gnubase::plugin::EventType::ParamValue;
			event.param = param;
			event.value = value;
			in.push(event);
			remote->flushParams(in, out);
		}

		double value(uint32_t param) const
		{
			double value = -1.0;
			remote->paramValue(param, value);
			return value;
		}

		// The value of the parameter in the state the plugin saves now.
		int saved(uint32_t param) const { return savedState(*remote).at(param - 1); }

		// Saves the state on another thread, and returns once the plugin does so and waits for a block (Hold 1).
		std::future<bool> holdSave()
		{
			std::future<bool> done = std::async(std::launch::async,
				[this]
				{
					std::vector<uint8_t> state;
					return remote->saveState(state, gnubase::plugin::StateContext::Project);
				});
			waitForHold();
			return done;
		}

		// Waits until the plugin's main thread waits for a block. The answers to stops and starts tell, and they give
		// the plugin no parameter values. It processes then.
		void waitForHold() const
		{
			waitUntil(
				[this]
				{
					remote->stopProcessing();
					return remote->startProcessing() && host.processRequests > 0;
				});
		}

		template <typename Condition> static void waitUntil(const Condition& condition)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (!condition() && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			REQUIRE(condition());
		}

		TestHost host;
		plugins::HostManager hosts;
		std::unique_ptr<plugins::PluginSlot> slot;
		gnubase::plugin::remote::RemotePlugin* remote = nullptr;
		uint64_t instance = 0;
	};

	// The state of a test:manyparams in this process that got the values.
	std::vector<uint8_t> manyParamsState(const std::map<uint32_t, double>& values)
	{
		TestHost host;
		const std::unique_ptr<gnubase::plugin::Plugin> plugin =
			gnubase::testformat::createTestPlugin("test:manyparams", host);
		REQUIRE(plugin);
		REQUIRE(plugin->init());
		gnubase::plugin::EventList in(values.size(), 0, 0);
		for (const auto& [id, value] : values)
		{
			gnubase::plugin::Event event;
			event.type = gnubase::plugin::EventType::ParamValue;
			event.param = id;
			event.value = value;
			in.push(event);
		}
		gnubase::plugin::EventList out(1);
		gnubase::plugin::extension<gnubase::plugin::Params>(*plugin)->flushParams(in, out);
		return savedState(*plugin);
	}

	// A value for each of test:manyparams' parameters but Stall.
	std::map<uint32_t, double> manyValues()
	{
		std::map<uint32_t, double> values;
		for (uint32_t id = 1; id <= 5000; ++id)
			values[id] = id + 0.5;
		return values;
	}
}

TEST_CASE("a plugin that crashed in activate processes after a reload at another sample rate", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	run(client, "audio.setDevice", {{"sampleRate", 44100.0}, {"captureSeconds", 60}});
	const Json slot = insertHosted(engine, client, channel, "test:activatecrash");
	const uint64_t instance = failedInstance(client, "test:activatecrash");
	waitForPlugin(client, slot, "failed");

	// At the same sample rate it crashes again: it never recovered.
	CHECK(reload(client, instance) == "plugin.reloadFailed");
	waitForPlugin(client, slot, "failed");

	// At 48 kHz it activates. Off and on again, the slot shows when it tried that with the failed plugin.
	run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	waitForPlugin(client, slot, "inactive");
	setSineDevice(client, 500.0, -24.0);
	run(client, "plugin.set", {{"slot", slot}, {"active", true}});
	waitForPlugin(client, slot, "failed");
	CHECK(reload(client, instance) == "plugin.recovered");
	waitForPlugin(client, slot);
	CHECK(peakDb(client) > -30.0);
	CHECK(status(client, slot) == "active");
}

TEST_CASE("a plugin that crashed in activate is not activated by a reload once its slot is off", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = monitorSine(client, 500.0, -24.0);
	run(client, "audio.setDevice", {{"sampleRate", 44100.0}, {"captureSeconds", 60}});
	const Json slot = insertHosted(engine, client, channel, "test:activatecrash");
	const uint64_t instance = failedInstance(client, "test:activatecrash");
	waitForPlugin(client, slot, "failed");
	run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	waitForPlugin(client, slot, "inactive");
	CHECK(reload(client, instance) == "plugin.recovered"); // activated, it would crash
	CHECK(status(client, slot) == "inactive");
}

TEST_CASE("a reload whose plugin refuses to activate fails and leaves no instance behind", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	plugins::HostManager hosts(options);
	TestHost host;
	const auto plugin = hosts.create({"test:activatecrash", "", "GNUbase"}, &host);
	REQUIRE(plugin->init());
	const uint64_t instance = hosts.instanceOf(*plugin);
	CHECK(!plugin->activate(96000.0, 1, 128));
	CHECK(plugin->failure() == gnubase::plugin::remote::Failure::None);
	killHost(hosts, *plugin);
	const auto other = hosts.create({"test:gain", "", "GNUbase"}); // the reload shares its process
	REQUIRE(other->init());

	CHECK_THAT(reload(hosts, instance), ContainsSubstring("cannot be activated"));
	CHECK(plugin->failure() != gnubase::plugin::remote::Failure::None);
	CHECK(host.restarts == 0);
	CHECK(instancesIn(*other->host()) == 1);

	CHECK(!plugin->activate(48000.0, 1, 128)); // it has failed, but a reload activates it for this
	CHECK(reload(hosts, instance).empty());
	CHECK(plugin->host() == other->host());
	CHECK(plugin->activeFor(48000.0, 128, gnubase::plugin::ProcessMode::Realtime));
	CHECK(host.restarts == 1);
}

TEST_CASE("a slot goes on with the plugin its reload activated, without another activation", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	plugins::HostManager hosts(options);
	gnubase::plugin::remote::RemotePlugin* remote = nullptr;
	plugins::SlotInstances slots(
		hosts, [] {}, [](uint64_t /*generation*/) { return true; }, {},
		[&hosts, &remote](const std::string& plugin, gnubase::plugin::Host& host)
		{
			auto created = hosts.loadHere({plugin, "", "GNUbase"}, &host);
			remote = created.get();
			return created;
		});
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:activatecrash";
	// Updates the slot as audio.updatePlugins does, and returns the status its plugin has then.
	const auto update = [&slots, &slot](double sampleRate)
	{
		slots.update({{&slot, 2}}, sampleRate, 128);
		slots.retire(1);
		LateParams::waitUntil([&slots] { return slots.status(1) != "loading"; });
		return slots.status(1);
	};
	REQUIRE(update(44100.0) == "failed"); // it crashed in activate
	REQUIRE(update(48000.0) == "failed"); // but its reload activates it for this
	REQUIRE(remote != nullptr);
	LateParams::waitUntil([&remote] { return remote->failure() != gnubase::plugin::remote::Failure::None; });
	REQUIRE(reload(hosts, hosts.instanceOf(*remote)).empty());
	REQUIRE(update(48000.0) == "active");
	CHECK(savedState(*remote) == std::vector<uint8_t>{1});
}

namespace
{
	// Plays a note on a test:multioutput whose second output is on: it plays the main one's signal at a half.
	void checkSecondOutput(plugins::PluginSlot& slot)
	{
		std::vector<float> left(128);
		std::vector<float> right(128);
		const std::array<float*, 2> audio{left.data(), right.data()};
		graph::EventBuffer eventsIn(4);
		graph::EventBuffer eventsOut(4);
		const graph::TransportBlock transport;
		graph::ProcessEvent note;
		note.type = graph::ProcessEvent::Type::NoteOn;
		note.key = 60;
		note.velocity = 65535;
		eventsIn.add(note);
		const graph::ProcessContext context{audio.data(), 2, 128, eventsIn, eventsOut, transport};
		slot.process(context);
		slot.process(context); // it plays one block after its input
		const float played = left.back();
		CHECK(played != 0.0f);
		slot.copyOutput(1, context);
		CHECK(left.back() == played / 2.0f);
	}
}

TEST_CASE("outputs switched on while a plugin has failed play once its slot goes on after a reload", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	plugins::HostManager hosts(options);
	auto created = hosts.create({"test:multioutput", "", "GNUbase"});
	REQUIRE(created->init());
	const gnubase::plugin::remote::RemotePlugin& remote = *created;
	const uint64_t instance = hosts.instanceOf(remote);
	plugins::PluginSlot slot(std::move(created));
	slot.setProcessMode(gnubase::plugin::ProcessMode::Offline);
	REQUIRE(slot.activate(48000.0, 128));
	killHost(hosts, remote);
	CHECK(slot.setOutputs({1}));
	slot.deactivate();
	CHECK(!slot.activate(48000.0, 128));
	REQUIRE(reload(hosts, instance).empty());
	REQUIRE(slot.activate(48000.0, 128));
	checkSecondOutput(slot);
}

TEST_CASE("outputs whose switch crashed the plugin play once its slot goes on after a reload", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.query = std::chrono::seconds(30);
	plugins::HostManager hosts(options);
	auto created = hosts.create({"test:switchcrash", "", "GNUbase"});
	REQUIRE(created->init());
	gnubase::plugin::remote::RemotePlugin& remote = *created;
	const uint64_t instance = hosts.instanceOf(remote);
	plugins::PluginSlot slot(std::move(created));
	slot.setProcessMode(gnubase::plugin::ProcessMode::Offline);
	REQUIRE(!savedState(remote).empty()); // the reload comes back with this one, so it doesn't crash again
	gnubase::plugin::EventList in(1, 0, 0);
	gnubase::plugin::EventList out(1);
	gnubase::plugin::Event event;
	event.type = gnubase::plugin::EventType::ParamValue;
	event.param = 1;
	event.value = 1.0;
	REQUIRE(in.push(event));
	remote.flushParams(in, out);
	CHECK(slot.setOutputs({1}));
	CHECK(!slot.activate(48000.0, 128)); // switching the output on takes the host process down
	LateParams::waitUntil([&remote] { return remote.failure() != gnubase::plugin::remote::Failure::None; });
	REQUIRE(reload(hosts, instance).empty());
	REQUIRE(slot.activate(48000.0, 128));
	checkSecondOutput(slot);
}

TEST_CASE("a plugin that failed while its slot processed is no failure any more once reloaded with the slot off",
	"[integration]")
{
	LateParams late;
	late.block();
	REQUIRE(!late.slot->failed());
	killHost(late.hosts, *late.remote);
	late.block();
	CHECK(late.slot->failed());
	late.slot->deactivate();
	CHECK(late.slot->failed()); // the plugin has still failed
	REQUIRE(reload(late.hosts, late.instance).empty());
	CHECK(!late.slot->failed());
}

TEST_CASE("a plugin whose info the engine refuses stays uninitialized, without an instance", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	plugins::HostManager hosts(options);
	// More channels than an audio connection has, and counts that add up to 2 in 32 bits.
	const char* id = GENERATE("test:toowide", "test:wrapports");
	CAPTURE(id);
	const auto plugin = hosts.create({id, "", "GNUbase"});
	CHECK(!plugin->init());
	CHECK(!plugin->init());
	CHECK(instancesIn(*plugin->host()) == 0);
}

TEST_CASE("a hosted plugin whose channel counts wrap around once it is active is not activated", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	plugins::HostManager hosts(options);
	// Outputs of 2, 2 and 1 channels until it is activated, and of 0xffffffff, 2 and 4 then: 5 both times for whoever
	// adds them in 32 bits, so the audio connection made for 5 channels would be written far past its end.
	const auto plugin = hosts.create({"test:wrapactiveports", "", "GNUbase"});
	REQUIRE(plugin->init());
	REQUIRE(plugin->audioPortCount(false) == 3);
	REQUIRE(!plugin->activate(48000.0, 1, 128));
	CHECK(!plugin->host()->exited());
	CHECK(instancesIn(*plugin->host()) == 1);
}

TEST_CASE(
	"a hosted plugin that reports a latency above the limit is not activated until it reports less", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	plugins::HostManager hosts(options);
	auto created = hosts.create({"test:reportedlatency", "", "GNUbase"});
	REQUIRE(created->init());
	gnubase::plugin::remote::RemotePlugin* remote = created.get();
	const auto report = [remote](double latency)
	{
		gnubase::plugin::EventList in(1);
		gnubase::plugin::EventList out(1);
		gnubase::plugin::Event event;
		event.type = gnubase::plugin::EventType::ParamValue;
		event.param = 1;
		event.value = latency;
		in.push(event);
		remote->flushParams(in, out);
	};
	plugins::PluginSlot slot(std::move(created));
	slot.setProcessMode(gnubase::plugin::ProcessMode::Offline);
	// 2^32 - 128, so that the latency and a block of 128 frames are 0 in 32 bits, and one frame above the limit.
	for (const double latency : {4294967168.0, static_cast<double>(gnubase::plugin::g_maxPluginLatency) + 1.0})
	{
		CAPTURE(latency);
		report(latency);
		REQUIRE(!slot.activate(48000.0, 128));
		CHECK(slot.latency() == 0);
		CHECK(!remote->host()->exited());
	}

	// The engine refused what the host process answered, and deactivated the instance there again: it activates as
	// soon as the plugin reports a latency that one can have.
	report(64.0);
	REQUIRE(slot.activate(48000.0, 128));
	CHECK(slot.latency() == 64);
	std::vector<float> left(128, 0.5f);
	std::vector<float> right(128, 0.25f);
	processBlock(slot, left, right);
	CHECK(left == std::vector<float>(128, 0.5f));
	CHECK(right == std::vector<float>(128, 0.25f));
}

TEST_CASE("flushed values that a plugin's state lacks until it processes survive a move and a reload", "[integration]")
{
	LateParams late;
	late.slot->deactivate();
	late.flush(1, 11.0);
	CHECK(savedState(*late.remote) == std::vector<uint8_t>{0, 0, 0, 0, 0, 0, 0, 0});
	REQUIRE(late.hosts.setMode(plugins::HostingMode::PerInstance).get().empty());
	late.flush(2, 22.0);
	CHECK(savedState(*late.remote) == std::vector<uint8_t>{0, 0, 0, 0, 0, 0, 0, 0});
	late.flush(3, 33.0); // after the state was saved, so the reload drops it
	killHost(late.hosts, *late.remote);
	CHECK(reload(late.hosts, late.instance).empty());
	REQUIRE(late.slot->activate(48000.0, 128));
	late.block();
	CHECK(savedState(*late.remote) == std::vector<uint8_t>{11, 22, 0, 0, 0, 0, 0, 0});
	CHECK(late.value(2) == 22.0);
	CHECK(late.value(3) == 0.0);
}

TEST_CASE("a reload keeps a value that a block changed while the state was saved", "[integration]")
{
	LateParams late;
	late.block({{1, 11.0}, {8, 1.0}});
	late.remote->stopProcessing();
	late.flush(1, 12.0); // waits in the plugin for its next block
	REQUIRE(late.remote->startProcessing());
	std::future<bool> saved = late.holdSave();
	late.block({{1, 13.0}, {8, 1.0}}); // the plugin saves its state after this one
	REQUIRE(saved.get());
	killHost(late.hosts, *late.remote);
	REQUIRE(reload(late.hosts, late.instance).empty());
	CHECK(late.value(1) == 13.0);
	late.block();
	CHECK(late.saved(1) == 13);
}

TEST_CASE("values that reach a plugin with its stop survive a saved state and a reload", "[integration]")
{
	LateParams late;
	late.flush(1, 11.0);
	REQUIRE(late.remote->startProcessing());
	REQUIRE(late.hosts.setMode(plugins::HostingMode::PerInstance).get().empty()); // now the value waits for a block
	late.remote->stopProcessing();
	CHECK(late.saved(1) == 0);
	killHost(late.hosts, *late.remote);
	REQUIRE(reload(late.hosts, late.instance).empty());
	CHECK(late.value(1) == 11.0);
	late.block();
	CHECK(late.saved(1) == 11);
}

TEST_CASE("a flushed value doesn't replace a newer one from a block", "[integration]")
{
	LateParams late;
	late.block({{1, 11.0}, {8, 1.0}});
	std::future<bool> saved = late.holdSave();
	late.remote->stopProcessing();
	std::thread flush([&late] { late.flush(1, 12.0); }); // waits for the plugin's main thread, which saves the state
	LateParams::waitUntil([&late] { return late.value(1) == 12.0; });
	const bool started = late.remote->startProcessing();
	late.block({{1, 13.0}, {8, 1.0}});
	flush.join();
	CHECK(started);
	CHECK(saved.get());
	CHECK(late.value(1) == 13.0);
	late.block();
	CHECK(late.value(1) == 13.0);
	CHECK(late.saved(1) == 13);
}

TEST_CASE("a rescan that read an older value doesn't replace a flushed one", "[integration]")
{
	LateParams late;
	late.block({{1, 11.0}, {8, 2.0}});
	late.waitForHold(); // the rescan has read 11
	late.remote->stopProcessing();
	std::thread flush([&late] { late.flush(1, 12.0); });
	LateParams::waitUntil([&late] { return late.value(1) == 12.0; });
	const bool started = late.remote->startProcessing();
	late.block(); // ends the rescan
	late.remote->stopProcessing();
	flush.join();
	late.hosts.run([] {}).get();
	CHECK(started);
	CHECK(late.value(1) == 12.0);
	CHECK(late.remote->startProcessing());
	late.block();
	CHECK(late.saved(1) == 12);
}

TEST_CASE("a block the host never got survives a state load that reports other values", "[integration]")
{
	LateParams late(LateParams::heldOptions());
	// The plugin holds its first block until the test asks for a text of Hold, so the host's block ring fills: the
	// third block's value never reaches the host and waits in the proxy.
	late.block({{8, 3.0}});
	const gnubase::test::TempDir dir;
	const std::filesystem::path gate = dir.path() / "hold";
	std::ofstream(gate).close();
	const std::filesystem::path entered = dir.path() / "hold.entered";
	std::vector<uint8_t> state(8, 0);
	state[0] = 5;
	const std::string name = gate.u8string();
	state.insert(state.end(), name.begin(), name.end());
	std::future<bool> loaded = std::async(std::launch::async, [&late, &state]
		{ return late.remote->loadState(state.data(), state.size(), gnubase::plugin::StateContext::Project); });
	LateParams::waitUntil(
		[&entered]
		{
			std::error_code error;
			return std::filesystem::exists(entered, error);
		});
	late.block({{1, 11.0}}); // queued behind the held block
	late.block({{1, 12.0}}); // kept in the proxy: the host's block ring is full
	std::filesystem::remove(gate);
	REQUIRE(loaded.get());
	CHECK(late.value(1) == 12.0);

	// Once the plugin goes on, the kept value reaches it too.
	std::string text;
	REQUIRE(late.remote->paramValueToText(8, 3.5, text));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	int saved = 0;
	while ((saved = late.saved(1)) != 12 && std::chrono::steady_clock::now() < deadline)
		late.block();
	CHECK(saved == 12);
	CHECK(late.value(1) == 12.0);
}

TEST_CASE("a flushed value around a state load stays in the mirror and reaches the plugin", "[integration]")
{
	LateParams late;
	const gnubase::test::TempDir dir;
	const std::filesystem::path gate = dir.path() / "hold";
	std::ofstream(gate).close();
	const std::filesystem::path entered = dir.path() / "hold.entered";
	std::vector<uint8_t> state(8, 0);
	state[0] = 5;
	const std::string name = gate.u8string();
	state.insert(state.end(), name.begin(), name.end());
	std::future<bool> loaded = std::async(std::launch::async, [&late, &state]
		{ return late.remote->loadState(state.data(), state.size(), gnubase::plugin::StateContext::Project); });
	LateParams::waitUntil(
		[&entered]
		{
			std::error_code error;
			return std::filesystem::exists(entered, error);
		});
	std::thread flush([&late] { late.flush(1, 12.0); });
	LateParams::waitUntil([&late] { return late.value(1) == 12.0; });
	std::filesystem::remove(gate);
	REQUIRE(loaded.get());
	flush.join();
	CHECK(late.value(1) == 12.0);
	late.block();
	CHECK(late.saved(1) == 12);
}

TEST_CASE("values flushed while an inactive plugin moves reach its new instance", "[integration]")
{
	std::map<uint32_t, double> values;
	for (uint32_t id = 1; id <= 1500; ++id)
		values[id] = id + 0.5;
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	plugins::HostManager hosts(options);
	const auto plugin = hosts.create({"test:manyparams", "", "GNUbase"});
	REQUIRE(plugin->init());
	std::atomic<bool> done{false};
	std::thread flush(
		[&]
		{
			gnubase::plugin::EventList in(1);
			gnubase::plugin::EventList out(1);
			for (const auto& [id, value] : values)
			{
				gnubase::plugin::Event event;
				event.type = gnubase::plugin::EventType::ParamValue;
				event.param = id;
				event.value = value;
				in.clear();
				in.push(event);
				plugin->flushParams(in, out);
			}
			done = true;
		});
	std::vector<std::string> errors;
	for (int move = 0; !done || move < 2; ++move)
	{
		const auto mode = move % 2 == 0 ? plugins::HostingMode::PerInstance : plugins::HostingMode::Shared;
		for (std::string& error : hosts.setMode(mode).get())
			errors.push_back(std::move(error));
	}
	flush.join();
	CHECK(errors.empty());
	CHECK(sameBytes(savedState(*plugin), manyParamsState(values)));
}

TEST_CASE("a move whose new instance loads its state too slowly fails without waiting for it",
	"[integration][slow][realtime]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.job = std::chrono::seconds(20); // far more than starting a host process takes
	plugins::HostManager hosts(options);
	auto created = hosts.create({"test:lateparams", "", "GNUbase"});
	REQUIRE(created->init());
	const gnubase::plugin::remote::RemotePlugin& remote = *created;
	const auto before = remote.host();
	plugins::PluginSlot slot(std::move(created));
	// The state names a file: from when it exists, a new instance loads the state until the test removes it.
	const gnubase::test::TempDir dir;
	const std::filesystem::path gate = dir.path() / "hold";
	const std::string name = gate.u8string();
	std::vector<uint8_t> state(8);
	state.insert(state.end(), name.begin(), name.end());
	REQUIRE(slot.loadState(state));
	REQUIRE(slot.activate(48000.0, 128));
	std::ofstream(gate).close();
	REQUIRE(std::filesystem::exists(gate));

	const auto start = std::chrono::steady_clock::now();
	const std::vector<std::string> errors = hosts.setMode(plugins::HostingMode::PerInstance).get();
	const auto took = std::chrono::steady_clock::now() - start;
	std::filesystem::remove(gate);
	CHECK(errors.size() == 1);
	CHECK(took >= options.deadlines.job);
	CHECK(took < 2 * options.deadlines.job); // as long as it takes with another call that waits for the new instance
	CHECK(remote.host() == before);
	CHECK(remote.failure() == gnubase::plugin::remote::Failure::None);
}

TEST_CASE("values that wait for a late plugin survive its move while it processes", "[integration]")
{
	const std::map<uint32_t, double> values = manyValues();
	std::map<uint32_t, double> all = values;
	all[0] = 10000.0;
	const std::vector<uint8_t> wanted = manyParamsState(all);
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.hang = std::chrono::minutes(1);
	plugins::HostManager hosts(options);
	auto created = hosts.create({"test:manyparams", "", "GNUbase"});
	REQUIRE(created->init());
	gnubase::plugin::remote::RemotePlugin& remote = *created;
	plugins::PluginSlot slot(std::move(created));
	REQUIRE(slot.activate(48000.0, 128));
	std::vector<float> left(128);
	std::vector<float> right(128);
	slot.setParameters({{0, 10000.0}});
	processBlock(slot, left, right); // holds the plugin's audio thread until the move has saved its state
	slot.setParameters(all);
	for (int block = 0; block < 12; ++block)
		processBlock(slot, left, right);

	// The values wait, in blocks the plugin hasn't processed or in the engine, while its state is saved. The audio
	// thread goes on during the move.
	std::atomic<bool> stop{false};
	std::thread audio(
		[&slot, &stop]
		{
			std::vector<float> threadLeft(128);
			std::vector<float> threadRight(128);
			while (!stop)
				processBlock(slot, threadLeft, threadRight);
		});
	const std::vector<std::string> errors = hosts.setMode(plugins::HostingMode::PerInstance).get();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	bool arrived = false;
	while (!arrived && remote.failure() == gnubase::plugin::remote::Failure::None &&
		std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		arrived = savedState(remote) == wanted;
	}
	stop = true;
	audio.join();
	CHECK(errors.empty());
	CHECK(arrived);
	CHECK(remote.failure() == gnubase::plugin::remote::Failure::None);
}

TEST_CASE("a state saved while a plugin is late, and a reload with it, lose none of the late values", "[integration]")
{
	std::map<uint32_t, double> all = manyValues();
	all[0] = 10000.0;
	const std::vector<uint8_t> wanted = manyParamsState(all);
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.hang = std::chrono::minutes(1);
	plugins::HostManager hosts(options);
	auto created = hosts.create({"test:manyparams", "", "GNUbase"});
	REQUIRE(created->init());
	gnubase::plugin::remote::RemotePlugin& remote = *created;
	const uint64_t instance = hosts.instanceOf(remote);
	plugins::PluginSlot slot(std::move(created));
	REQUIRE(slot.activate(48000.0, 128));
	std::vector<float> left(128);
	std::vector<float> right(128);
	slot.setParameters({{0, 10000.0}});
	processBlock(slot, left, right); // holds the plugin's audio thread until the state is saved
	slot.setParameters(all);
	for (int block = 0; block < 12; ++block)
		processBlock(slot, left, right);
	CHECK(!sameBytes(savedState(remote), wanted));
	killHost(hosts, remote);
	REQUIRE(reload(hosts, instance).empty());
	CHECK(sameBytes(savedState(remote), wanted));
}

TEST_CASE("a plugin that failed while its slot was off comes back active or stays off as the slot is", "[integration]")
{
	for (const bool active : {true, false})
	{
		INFO("active " << active);
		Engine engine;
		Client client(engine);
		const ObjectId channel = monitorSine(client, 500.0, -24.0);
		const Json slot = insertHosted(engine, client, channel, "test:gain");
		waitForPlugin(client, slot);
		run(client, "plugin.set", {{"slot", slot}, {"active", false}});
		waitForPlugin(client, slot, "inactive");
		REQUIRE(engine.pluginHosts().kill(engine.pluginHosts().hosts().at(0).process));
		const uint64_t instance = failedInstance(client, "test:gain");
		if (active)
		{
			run(client, "plugin.set", {{"slot", slot}, {"active", true}});
			waitForPlugin(client, slot, "failed");
		}
		CHECK(reload(client, instance) == "plugin.recovered");
		if (!active)
		{
			run(client, "audio.updatePlugins");
			engine.pluginHosts().run([] {}).get(); // what the update would have started
		}
		waitForPlugin(client, slot, active ? "active" : "inactive");
		CHECK(peakDb(client) > -30.0);
	}
}

TEST_CASE("a reload without a saved state brings back more parameter values than a block has room for", "[integration]")
{
	const std::vector<uint8_t> wanted = manyParamsState(manyValues());
	for (const auto& [active, saved] :
		{std::pair{true, false}, std::pair{true, true}, std::pair{false, false}, std::pair{false, true}})
	{
		INFO("active " << active << ", saved " << saved);
		Engine engine;
		Client client(engine);
		plugins::HostManager& hosts = engine.pluginHosts();
		hosts.setExecutable(GNUBASE_PLUGINHOST);
		TestHost host;
		auto created = hosts.create({"test:manyparams", "", "GNUbase"}, &host);
		REQUIRE(created->init());
		gnubase::plugin::remote::RemotePlugin& remote = *created;
		const uint64_t instance = hosts.instanceOf(remote);
		plugins::PluginSlot slot(std::move(created));
		slot.setProcessMode(gnubase::plugin::ProcessMode::Offline);
		REQUIRE(slot.activate(48000.0, 128));
		slot.setParameters(manyValues());
		std::vector<float> left(128);
		std::vector<float> right(128);
		for (int block = 0; block < 12; ++block)
			processBlock(slot, left, right);
		REQUIRE(!slot.failed());

		if (!active)
			slot.deactivate();
		REQUIRE(hosts.kill(remote.host()->processId()));
		CHECK(failedInstance(client, "test:manyparams") == instance);
		CHECK(reload(client, instance) == "plugin.recovered");
		CHECK(host.restarts == 0); // an active one goes on, without a gap, and an inactive one stays so
		if (saved)                 // a state saved before the first block has the values too
			CHECK(sameBytes(savedState(remote), wanted));
		CHECK(slot.activate(48000.0, 128));
		for (int block = 0; block < 3; ++block)
			processBlock(slot, left, right);
		CHECK(!slot.failed());
		CHECK(sameBytes(savedState(remote), wanted));
		double last = 0.0;
		CHECK(remote.paramValue(5000, last));
		CHECK(last == 5000.5); // the engine's own copy too
	}
}

TEST_CASE(
	"more parameter values than a block has room for wait while a plugin is late, and none is lost", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.hang = std::chrono::minutes(1);
	plugins::HostManager hosts(options);
	auto created = hosts.create({"test:manyparams", "", "GNUbase"});
	REQUIRE(created->init());
	gnubase::plugin::remote::RemotePlugin& remote = *created;
	plugins::PluginSlot slot(std::move(created));
	REQUIRE(slot.activate(48000.0, 128));
	std::vector<float> left(128);
	std::vector<float> right(128);
	// Two blocks fit between the processes: the values of those after them wait in the engine while the first is held,
	// until a state is saved.
	std::map<uint32_t, double> values = manyValues();
	values[0] = 10000.0;
	const std::vector<uint8_t> wanted = manyParamsState(values);
	slot.setParameters({{0, 10000.0}});
	processBlock(slot, left, right);
	slot.setParameters(values);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	bool arrived = false;
	while (!arrived && remote.failure() == gnubase::plugin::remote::Failure::None &&
		std::chrono::steady_clock::now() < deadline)
	{
		for (int block = 0; block < 12; ++block)
			processBlock(slot, left, right);
		arrived = savedState(remote) == wanted;
	}
	CHECK(arrived);
	CHECK(remote.failure() == gnubase::plugin::remote::Failure::None);
}

TEST_CASE("a state load that changes an unsorted parameter list keeps a waiting value with its own parameter",
	"[integration]")
{
	plugins::HostManager hosts(LateParams::heldOptions());
	TestHost host;
	auto created = hosts.create({"test:reorder", "", "GNUbase"}, &host);
	REQUIRE(created->init());
	gnubase::plugin::remote::RemotePlugin& remote = *created;
	plugins::PluginSlot slot(std::move(created));
	slot.setProcessMode(gnubase::plugin::ProcessMode::Offline);
	REQUIRE(slot.activate(48000.0, 128));
	// A block longer than the offline deadline leaves its value for parameter 50 waiting in the proxy.
	slot.setParameters({{50, 7.0}, {20, 1.0}});
	std::vector<float> left(128);
	std::vector<float> right(128);
	processBlock(slot, left, right);
	remote.deactivate();
	// The load changes the list to 50, then 10, and reports its own values for them.
	std::vector<uint8_t> state(2 * sizeof(double));
	const double reported50 = 1.0;
	const double reported10 = 2.0;
	std::memcpy(state.data(), &reported50, sizeof(double));
	std::memcpy(state.data() + sizeof(double), &reported10, sizeof(double));
	REQUIRE(remote.loadState(state.data(), state.size(), gnubase::plugin::StateContext::Project));
	double value = 0.0;
	REQUIRE(remote.paramValue(50, value));
	CHECK(value == 7.0);
	REQUIRE(remote.paramValue(10, value));
	CHECK(value == 2.0);
}
#endif
