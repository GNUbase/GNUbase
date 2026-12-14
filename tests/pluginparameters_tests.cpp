// SPDX-License-Identifier: GPL-3.0-or-later
// Parameters and automation bridge (#70): a plugin's own parameter changes and gestures reach the engine with their
// sample offsets and drive touch automation, and a plugin that isn't built in reports the parameters the document
// and its lanes know, in the engine and through a plugin host process.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginslot.h"
#include "platform/rt/mpmcqueue.h"
#include "plugin/remote/proxy.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase::engine;
using Catch::Matchers::WithinAbs;
using gnubase::test::waitForPlugin;

namespace
{
	// The EQ's third band, a bell at 500 Hz: a built-in parameter to touch.
	constexpr uint32_t g_bellGain = 16;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	Json insert(Client& client, ObjectId channel, const char* plugin)
	{
		return run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}}).at("slot").at("id");
	}

	// Waits until the condition holds, checking every few milliseconds.
	template <typename Condition>
	bool until(Condition condition, std::chrono::milliseconds timeout = std::chrono::seconds(30))
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (condition())
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return condition();
	}

	Json lanePoints(Client& client, ObjectId track, ObjectId lane)
	{
		const Json listed = run(client, "automationLane.list", {{"track", track}});
		INFO("lanes: " << listed.dump());
		for (const Json& each : listed.at("lanes"))
			if (each.at("id") == lane)
				return each.at("points");
		return Json::array();
	}

	Json parameterOf(Client& client, ObjectId channel, const std::string& name)
	{
		const Json listed = run(client, "parameter.list", {{"channel", channel}});
		if (!listed.is_object() || !listed.contains("parameters") || !listed.at("parameters").is_array())
			return {};
		for (const Json& each : listed.at("parameters"))
			if (each.is_object() && each.value("name", std::string()) == name)
				return each;
		return {};
	}

	// A plugin that changes a parameter itself, inside a gesture, the way an editor's knob does: begin, value and end
	// in one block, at sample offsets, and then never again. It records the parameter changes the engine sends it.
	class TouchPlugin final : public gnubase::plugin::Plugin, public gnubase::plugin::Params
	{
	public:
		TouchPlugin() { m_descriptor.id = "test:touch"; }

		// A parameter of its own, so the document learns it from the plugin (plugin.parameters).
		static constexpr uint32_t g_reported = 1000;

		struct Received
		{
			uint32_t param = 0;
			uint32_t offset = 0;
			double value = 0.0;
		};

		std::array<Received, 128> received{};
		std::atomic<size_t> receivedCount{0};

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& process) noexcept override
		{
			for (const gnubase::plugin::Event& event : process.eventsIn)
				if (event.type == gnubase::plugin::EventType::ParamValue)
				{
					const size_t count = receivedCount.load(std::memory_order_relaxed);
					if (count < received.size())
					{
						received[count] = {event.param, event.offset, event.value};
						receivedCount.store(count + 1, std::memory_order_release);
					}
				}
			// Once: the user turns the knob in the first block, then lets go.
			if (!m_emitted)
			{
				m_emitted = true;
				gnubase::plugin::Event event;
				event.param = g_bellGain;
				event.offset = 0;
				event.type = gnubase::plugin::EventType::ParamGestureBegin;
				process.eventsOut.push(event);
				event.offset = process.frames / 4;
				event.value = 6.0;
				event.type = gnubase::plugin::EventType::ParamValue;
				process.eventsOut.push(event);
				event.offset = process.frames / 2;
				event.type = gnubase::plugin::EventType::ParamGestureEnd;
				process.eventsOut.push(event);
			}
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params>(this, id);
		}

		uint32_t paramCount() const override { return 2; }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			info = gnubase::plugin::ParamInfo{};
			if (index == 0)
			{
				info.id = g_reported;
				info.name = "Reported";
				info.flags = gnubase::plugin::ParamInfo::Automatable;
				info.minimum = 0.0;
				info.maximum = 1.0;
				return true;
			}
			if (index == 1)
			{
				info.id = g_bellGain;
				info.name = "Bell";
				info.flags = gnubase::plugin::ParamInfo::Automatable;
				info.minimum = -24.0;
				info.maximum = 24.0;
				return true;
			}
			return false;
		}
		bool paramValue(uint32_t /*param*/, double& /*value*/) const override { return false; }
		bool paramValueToText(uint32_t /*param*/, double /*value*/, std::string& /*text*/) const override
		{
			return false;
		}
		bool paramTextToValue(uint32_t /*param*/, std::string_view /*text*/, double& /*value*/) const override
		{
			return false;
		}
		void flushParams(
			const gnubase::plugin::EventList& /*in*/, gnubase::plugin::EventList& /*out*/) noexcept override
		{
		}

	private:
		gnubase::plugin::Descriptor m_descriptor;
		bool m_emitted = false; // audio thread
	};
}

TEST_CASE("a plugin's gesture writes touch automation at the sample it processed the change", "[integration]")
{
	Engine engine;
	Client client(engine);
	auto made = std::make_shared<std::unique_ptr<gnubase::plugin::Plugin>>(std::make_unique<TouchPlugin>());
	auto* touch = static_cast<TouchPlugin*>(made->get());
	engine.setRenderPluginFactory([made](const std::string& /*plugin*/, uint32_t /*channels*/,
									  gnubase::plugin::Host& /*host*/) { return std::move(*made); });
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "builtin:eq");
	waitForPlugin(client, slot, "active");

	// The plugin's own gesture turns the EQ's third band's gain; the lane already exists and writes.
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", g_bellGain}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	// A curve before the gesture, so the value it writes is a change the playback sends at its sample.
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}, {"shape", "step"}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	REQUIRE(until([&] { return lanePoints(client, track, lane).size() > 1; }));
	const Json points = lanePoints(client, track, lane);
	REQUIRE(points.size() == 2);
	CHECK(points.at(1).at("position") == 25); // a quarter into the 100-frame block
	CHECK_THAT(points.at(1).at("value").get<double>(), WithinAbs(6.0, 1e-9));

	// Playback sends the written value at that sample.
	run(client, "transport.locate", {{"position", 0}});
	run(client, "audio.render", {{"frames", 100}});
	bool atSample = false;
	for (size_t i = 0; i < touch->receivedCount.load(); ++i)
		if (touch->received[i].param == g_bellGain && touch->received[i].offset == 25 &&
			std::abs(touch->received[i].value - 6.0) < 1e-9)
			atSample = true;
	CHECK(atSample);
}

TEST_CASE("a plugin's parameters reach the document, and its automation plays at their samples", "[integration]")
{
	Engine engine;
	Client client(engine);
	auto made = std::make_shared<std::unique_ptr<gnubase::plugin::Plugin>>(std::make_unique<TouchPlugin>());
	auto* touch = static_cast<TouchPlugin*>(made->get());
	engine.setRenderPluginFactory([made](const std::string& /*plugin*/, uint32_t /*channels*/,
									  gnubase::plugin::Host& /*host*/) { return std::move(*made); });
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "builtin:eq");
	waitForPlugin(client, slot, "active");

	// The plugin reports a parameter of its own: the document lists it and its lanes can automate it.
	REQUIRE(until([&] { return !parameterOf(client, channel, "Reported").is_null(); }));
	const Json reported = parameterOf(client, channel, "Reported");
	REQUIRE(reported.at("target").at("parameter").get<uint32_t>() == TouchPlugin::g_reported);
	CHECK(reported.at("minimum").get<double>() == 0.0);
	CHECK(reported.at("maximum").get<double>() == 1.0);
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", TouchPlugin::g_reported}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	Json points = Json::array();
	points.push_back({{"position", 0}, {"value", 0.0}, {"shape", "step"}});
	points.push_back({{"position", 50}, {"value", 0.75}, {"shape", "step"}});
	run(client, "automationPoint.add", {{"lane", lane}, {"points", std::move(points)}});

	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	bool atSample = false;
	for (size_t i = 0; i < touch->receivedCount.load(); ++i)
		if (touch->received[i].param == TouchPlugin::g_reported && touch->received[i].offset == 50 &&
			std::abs(touch->received[i].value - 0.75) < 1e-9)
			atSample = true;
	CHECK(atSample);
}

namespace
{
	// What a remote plugin asks of the engine: nothing here.
	class TestHost final : public gnubase::plugin::Host
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }
	};
}

TEST_CASE("a plugin's gestures through a host process reach the engine with their sample offsets", "[integration]")
{
	gnubase::engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	gnubase::engine::plugins::HostManager manager(options);
	TestHost host;
	std::unique_ptr<gnubase::plugin::remote::RemotePlugin> remote =
		manager.create({"test:paramstress", "", "GNUbase"}, &host);
	REQUIRE(remote->init());
	// Emit automation on, while the plugin isn't processing.
	{
		gnubase::plugin::EventList in(1, 0);
		gnubase::plugin::EventList out;
		gnubase::plugin::Event event;
		event.type = gnubase::plugin::EventType::ParamValue;
		event.param = 1;
		event.value = 1.0;
		REQUIRE(in.push(event));
		auto* params = gnubase::plugin::extension<gnubase::plugin::Params>(*remote);
		REQUIRE(params != nullptr);
		params->flushParams(in, out);
	}
	gnubase::rt::MpmcQueue<gnubase::engine::plugins::ParameterChange> changes{4096};
	gnubase::engine::plugins::PluginSlot slot(std::move(remote), 7, &changes);
	REQUIRE(slot.activate(48000.0, 100));

	// One block at project position 0, playing, so every change has the position of its frame.
	std::array<std::vector<float>, 2> audio{std::vector<float>(100), std::vector<float>(100)};
	std::array<float*, 2> buffers{audio[0].data(), audio[1].data()};
	const graph::EventBuffer eventsIn(4);
	graph::EventBuffer eventsOut(4);
	graph::TransportSegment segment;
	segment.offset = 0;
	segment.frames = 100;
	segment.position = 0;
	const graph::TransportBlock transport{true, 0, &segment, 1};
	slot.process({buffers.data(), 2, 100, eventsIn, eventsOut, transport});

	std::vector<gnubase::engine::plugins::ParameterChange> reported;
	gnubase::engine::plugins::ParameterChange change;
	while (changes.tryPop(change))
		reported.push_back(change);
	CHECK(reported.size() == 24); // eight knobs, each begin, value and end
	bool found = false;
	for (size_t i = 0; i + 2 < reported.size(); i += 3)
	{
		CHECK(reported[i].slot == 7);
		CHECK(reported[i].kind == gnubase::engine::plugins::ParameterChange::Kind::GestureBegin);
		CHECK(reported[i + 1].kind == gnubase::engine::plugins::ParameterChange::Kind::Value);
		CHECK(reported[i + 2].kind == gnubase::engine::plugins::ParameterChange::Kind::GestureEnd);
		CHECK(reported[i].gesture != 0);
		CHECK(reported[i].gesture == reported[i + 1].gesture);
		CHECK(reported[i].gesture == reported[i + 2].gesture);
		if (reported[i].parameter == 128)
		{
			found = true;
			CHECK(reported[i].position == 50);
			CHECK_THAT(reported[i + 1].value, WithinAbs(0.47213595499957939, 1e-6));
			CHECK(reported[i + 1].position == 50);
		}
	}
	CHECK(found);
	slot.destroy();
}
