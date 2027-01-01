// SPDX-License-Identifier: GPL-3.0-or-later
// Parameters and automation bridge (#70): a plugin's own parameter changes and gestures reach the engine with their
// sample offsets and drive touch automation, and a plugin that isn't built in reports the parameters the document
// and its lanes know, in the engine and through a plugin host process.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/pluginslot.h"
#include "platform/rt/mpmcqueue.h"
#include "plugin/remote/proxy.h"
#include "testutils/commandholds.h"
#include "testutils/heldcuethread.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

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
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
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
		uint32_t emitParam = g_bellGain; // the parameter its own gesture changes, and to which value
		double emitValue = 6.0;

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
				event.param = emitParam;
				event.offset = 0;
				event.type = gnubase::plugin::EventType::ParamGestureBegin;
				process.eventsOut.push(event);
				event.offset = process.frames / 4;
				event.value = emitValue;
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
		bool paramChangesInterpolated() const override { return false; }
		void flushParams(
			const gnubase::plugin::EventList& /*in*/, gnubase::plugin::EventList& /*out*/) noexcept override
		{
		}

	private:
		gnubase::plugin::Descriptor m_descriptor;
		bool m_emitted = false; // audio thread
	};

	// A plugin that reports parameters of its own and emits a scripted sequence of parameter events, block by block,
	// the way an editor's knobs do. It records the parameter changes the engine sends it.
	// NOLINTNEXTLINE(misc-multiple-inheritance): a plugin implements the API's extensions by inheriting them
	class ScriptedPlugin final : public gnubase::plugin::Plugin,
								 public gnubase::plugin::Params,
								 public gnubase::plugin::AudioPorts,
								 public gnubase::plugin::State
	{
	public:
		static constexpr uint32_t g_reported = 1000;
		static constexpr uint32_t g_meter = 1002;   // read only
		static constexpr uint32_t g_stepped = 1003; // four fractional steps
		static constexpr uint32_t g_hidden = 1004;  // hidden
		static constexpr uint32_t g_fixed = 1005;   // not automatable
		static constexpr uint32_t g_added = 1006;   // only once addParameter is called or a state loaded

		struct Emission
		{
			size_t block = 0;
			gnubase::plugin::EventType type = gnubase::plugin::EventType::ParamValue;
			uint32_t param = 0;
			uint32_t offset = 0;
			double value = 0.0;
		};

		struct Received
		{
			uint32_t param = 0;
			uint32_t offset = 0;
			double value = 0.0;
		};

		ScriptedPlugin() { m_descriptor.id = "test:scripted"; }
		void script(std::vector<Emission> emissions) { m_emissions = std::move(emissions); }
		void failProcess() { m_failProcess.store(true, std::memory_order_relaxed); }
		// Any thread: in the next block or flush the plugin starts a gesture on param and moves it to value, without
		// ending it.
		void emitGestureOnNextBlock(uint32_t param, double value)
		{
			m_triggerParam.store(param, std::memory_order_relaxed);
			m_triggerValue.store(value, std::memory_order_relaxed);
			m_trigger.store(true, std::memory_order_release);
		}
		bool gestureEmitted() const { return m_gestureEmitted.load(std::memory_order_acquire); }
		// Any thread: turns param up to 1 in a gesture over the next blocks, with a change in each, as an editor's knob
		// does.
		void turn(uint32_t param, uint32_t blocks)
		{
			m_turnParam.store(param, std::memory_order_relaxed);
			m_turnBlocks.store(blocks, std::memory_order_relaxed);
			m_turned.store(0, std::memory_order_release);
		}
		// Whether the last turn has ended and the slot has passed all its changes to the engine.
		bool turned() const { return m_turned.load(std::memory_order_acquire) == g_notTurning; }
		// The plugin has one parameter more from now on; the caller asks for the rescan.
		void addParameter() { m_added.store(true, std::memory_order_release); }

		gnubase::plugin::HostParams* hostParams = nullptr;
		std::array<Received, 256> received{};
		std::atomic<size_t> receivedCount{0};
		mutable std::atomic<int> textQueries{0};

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& process) noexcept override
		{
			receive(process.eventsIn);
			for (const Emission& emission : m_emissions)
				if (emission.block == m_block)
				{
					gnubase::plugin::Event event;
					event.param = emission.param;
					event.offset = emission.offset;
					event.value = emission.value;
					event.type = emission.type;
					process.eventsOut.push(event);
				}
			emitTriggered(process.eventsOut, process.frames / 2);
			emitTurn(process.eventsOut);
			++m_block;
			return m_failProcess.load(std::memory_order_relaxed) ? gnubase::plugin::ProcessStatus::Error
																 : gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params, gnubase::plugin::AudioPorts,
				gnubase::plugin::State>(this, id);
		}

		// It has no state worth saving; one that is loaded, whatever it is, adds the parameter.
		bool saveState(std::vector<uint8_t>& /*data*/, gnubase::plugin::StateContext /*context*/) override
		{
			return false;
		}
		bool loadState(const uint8_t* /*data*/, size_t /*size*/, gnubase::plugin::StateContext /*context*/) override
		{
			addParameter();
			return true;
		}

		uint32_t audioPortCount(bool /*input*/) const override { return 1; }
		bool audioPortInfo(bool /*input*/, uint32_t index, gnubase::plugin::AudioPortInfo& info) const override
		{
			if (index != 0)
				return false;
			info = gnubase::plugin::AudioPortInfo{};
			info.id = 1;
			info.name = "Audio";
			info.channelCount = 2;
			info.layout = gnubase::plugin::ChannelLayout::Stereo;
			info.flags = gnubase::plugin::AudioPortInfo::Main;
			return true;
		}

		uint32_t paramCount() const override { return m_added.load(std::memory_order_acquire) ? 7 : 6; }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			info = gnubase::plugin::ParamInfo{};
			if (index == 0)
			{
				info.name = "Reported";
				info.id = g_reported;
				info.module = "Oscillators/Osc 1";
				info.unit = "dB";
			}
			else if (index == 1)
			{
				info.name = "Bell";
				info.id = g_bellGain;
			}
			else if (index == 2)
			{
				info.name = "Meter";
				info.id = g_meter;
			}
			else if (index == 3)
			{
				info.name = "Stepped";
				info.id = g_stepped;
			}
			else if (index == 4)
			{
				info.name = "Hidden";
				info.id = g_hidden;
			}
			else if (index == 6)
			{
				info.name = "Added";
				info.id = g_added;
			}
			else
			{
				info.name = "Fixed";
				info.id = g_fixed;
			}
			info.flags = gnubase::plugin::ParamInfo::Automatable;
			if (index == 2)
				info.flags |= gnubase::plugin::ParamInfo::ReadOnly;
			if (index == 3)
			{
				info.flags |= gnubase::plugin::ParamInfo::Stepped;
				info.stepCount = 4;
			}
			if (index == 4)
				info.flags |= gnubase::plugin::ParamInfo::Hidden;
			if (index == 5)
				info.flags = 0;
			info.minimum = index == 1 ? -24.0 : 0.0;
			info.maximum = index == 1 ? 24.0 : 1.0;
			return true;
		}
		bool paramValue(uint32_t /*param*/, double& /*value*/) const override { return false; }
		bool paramValueToText(uint32_t param, double value, std::string& text) const override
		{
			textQueries.fetch_add(1, std::memory_order_relaxed);
			if (param != g_reported)
				return false;
			if (std::abs(value) < 1e-9)
				text = "Silent";
			else if (std::abs(value - 0.25) < 1e-9)
				text = "Quarter";
			else if (std::abs(value - 0.5) < 1e-9)
				text = "Half";
			else if (std::abs(value - 0.75) < 1e-9)
				text = "Three quarters";
			else
				text = "Other";
			return true;
		}
		bool paramTextToValue(uint32_t param, std::string_view text, double& value) const override
		{
			if (param != g_reported)
				return false;
			if (text == "Silent")
				value = 0.0;
			else if (text == "Quarter")
				value = 0.25;
			else if (text == "Half")
				value = 0.5;
			else if (text == "Three quarters")
				value = 0.75;
			else
				return false;
			return true;
		}
		bool paramChangesInterpolated() const override { return false; }
		void flushParams(const gnubase::plugin::EventList& in, gnubase::plugin::EventList& out) noexcept override
		{
			receive(in);
			emitTriggered(out, 0);
		}

	private:
		void receive(const gnubase::plugin::EventList& events) noexcept
		{
			for (const gnubase::plugin::Event& event : events)
				if (event.type == gnubase::plugin::EventType::ParamValue)
				{
					const size_t count = receivedCount.load(std::memory_order_relaxed);
					if (count < received.size())
					{
						received[count] = {event.param, event.offset, event.value};
						receivedCount.store(count + 1, std::memory_order_release);
					}
				}
		}

		void emitTriggered(gnubase::plugin::EventList& out, uint32_t valueOffset) noexcept
		{
			if (m_trigger.exchange(false, std::memory_order_acq_rel))
			{
				gnubase::plugin::Event event;
				event.param = m_triggerParam.load(std::memory_order_relaxed);
				event.offset = 0;
				event.type = gnubase::plugin::EventType::ParamGestureBegin;
				out.push(event);
				event.offset = valueOffset;
				event.value = m_triggerValue.load(std::memory_order_relaxed);
				event.type = gnubase::plugin::EventType::ParamValue;
				out.push(event);
				m_gestureEmitted.store(true, std::memory_order_release);
			}
		}

		void emitTurn(gnubase::plugin::EventList& out) noexcept
		{
			const uint32_t done = m_turned.load(std::memory_order_acquire);
			if (done == g_notTurning)
				return;
			const uint32_t blocks = m_turnBlocks.load(std::memory_order_relaxed);
			if (done == blocks)
			{
				// The slot passes a block's changes on after process(): only now are those of the last one in the
				// queue.
				m_turned.store(g_notTurning, std::memory_order_release);
				return;
			}
			gnubase::plugin::Event event;
			event.param = m_turnParam.load(std::memory_order_relaxed);
			if (done == 0)
			{
				event.type = gnubase::plugin::EventType::ParamGestureBegin;
				out.push(event);
			}
			event.type = gnubase::plugin::EventType::ParamValue;
			event.value = (done + 1.0) / blocks;
			out.push(event);
			if (done + 1 == blocks)
			{
				event.type = gnubase::plugin::EventType::ParamGestureEnd;
				out.push(event);
			}
			m_turned.store(done + 1, std::memory_order_release);
		}

		gnubase::plugin::Descriptor m_descriptor;
		std::vector<Emission> m_emissions;
		std::atomic<uint32_t> m_turnParam{0};
		std::atomic<uint32_t> m_turnBlocks{0};
		static constexpr uint32_t g_notTurning = std::numeric_limits<uint32_t>::max();
		std::atomic<uint32_t> m_turned{g_notTurning}; // the turn's blocks so far
		std::atomic<bool> m_added{false};
		std::atomic<bool> m_failProcess{false};
		std::atomic<uint32_t> m_triggerParam{0};
		std::atomic<double> m_triggerValue{0.0};
		std::atomic<bool> m_trigger{false};
		std::atomic<bool> m_gestureEmitted{false};
		size_t m_block = 0; // audio thread
	};

	// A plugin whose names, values and parameter list the test changes, asking the engine to re-read them through
	// HostParams::rescanParams on its main thread. It records the parameter changes the engine sends it.
	// NOLINTNEXTLINE(misc-multiple-inheritance): a plugin implements the API's extensions by inheriting them
	class RescanPlugin final : public gnubase::plugin::Plugin,
							   public gnubase::plugin::Params,
							   public gnubase::plugin::AudioPorts,
							   public gnubase::plugin::State
	{
	public:
		static constexpr uint32_t g_reported = 1000;
		static constexpr uint32_t g_static = 1001;
		static constexpr uint32_t g_added = 1002;

		struct Received
		{
			uint32_t param = 0;
			double value = 0.0;
		};

		struct Parameter
		{
			gnubase::plugin::ParamInfo info;
			double value = 0.0;
		};

		explicit RescanPlugin(gnubase::plugin::Host& host) : m_host(host)
		{
			m_descriptor.id = "test:rescan";
			gnubase::plugin::ParamInfo reported;
			reported.id = g_reported;
			reported.name = "Reported";
			reported.module = "Old";
			reported.unit = "Old unit";
			reported.flags = gnubase::plugin::ParamInfo::Automatable;
			gnubase::plugin::ParamInfo kept;
			kept.id = g_static;
			kept.name = "Static";
			kept.flags = gnubase::plugin::ParamInfo::Automatable;
			m_parameters = {{std::move(reported), 0.0}, {std::move(kept), 0.0}};
		}

		bool init() override
		{
			m_hostParams = gnubase::plugin::extension<gnubase::plugin::HostParams>(m_host);
			return true;
		}

		void renameAndRescan()
		{
			Parameter& parameter = find(g_reported);
			parameter.info.name = "Renamed";
			parameter.info.module = "New";
			parameter.info.unit = "New unit";
			m_hostParams->rescanParams(gnubase::plugin::HostParams::Info);
		}

		void changeTextAndRescan()
		{
			m_text = "changed text";
			m_hostParams->rescanParams(gnubase::plugin::HostParams::Text);
		}

		void changeValuesAndRescan(double reported, double kept)
		{
			find(g_reported).value = reported;
			find(g_static).value = kept;
			m_hostParams->rescanParams(gnubase::plugin::HostParams::Values);
		}

		void addParameterAndRescan()
		{
			gnubase::plugin::ParamInfo added;
			added.id = g_added;
			added.name = "Added";
			added.flags = gnubase::plugin::ParamInfo::Automatable;
			m_parameters.push_back({std::move(added), 0.0});
			m_hostParams->rescanParams(gnubase::plugin::HostParams::All);
		}

		std::array<Received, 256> received{};
		std::atomic<size_t> receivedCount{0};

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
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
						received[count] = {event.param, event.value};
						receivedCount.store(count + 1, std::memory_order_release);
					}
				}
			if (process.audioInputCount > 0 && process.audioOutputCount > 0)
			{
				const gnubase::plugin::AudioBuffer& input = process.audioInputs[0];
				gnubase::plugin::AudioBuffer& output = process.audioOutputs[0];
				output.constantMask = 0;
				for (uint32_t c = 0; c < output.channelCount; ++c)
				{
					float* out = output.channels[c];
					if (c < input.channelCount)
						std::copy(input.channels[c], input.channels[c] + process.frames, out);
					else
						std::fill(out, out + process.frames, 0.0f);
				}
			}
			return gnubase::plugin::ProcessStatus::Continue;
		}

		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params, gnubase::plugin::AudioPorts,
				gnubase::plugin::State>(this, id);
		}

		uint32_t audioPortCount(bool /*input*/) const override { return 1; }
		bool audioPortInfo(bool input, uint32_t index, gnubase::plugin::AudioPortInfo& info) const override
		{
			if (index != 0)
				return false;
			info = gnubase::plugin::AudioPortInfo{};
			info.id = input ? 1 : 2;
			info.name = input ? "In" : "Out";
			info.channelCount = 2;
			info.layout = gnubase::plugin::ChannelLayout::Stereo;
			info.flags = gnubase::plugin::AudioPortInfo::Main;
			return true;
		}

		uint32_t paramCount() const override { return static_cast<uint32_t>(m_parameters.size()); }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			if (index >= m_parameters.size())
				return false;
			info = m_parameters[index].info;
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			for (const Parameter& parameter : m_parameters)
				if (parameter.info.id == param)
				{
					value = parameter.value;
					return true;
				}
			return false;
		}
		bool paramValueToText(uint32_t param, double /*value*/, std::string& text) const override
		{
			if (param != g_reported)
				return false;
			text = m_text;
			return true;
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

		bool saveState(std::vector<uint8_t>& data, gnubase::plugin::StateContext /*context*/) override
		{
			data.clear();
			for (const Parameter& parameter : m_parameters)
			{
				const size_t at = data.size();
				data.resize(at + sizeof(double));
				std::memcpy(data.data() + at, &parameter.value, sizeof(double));
			}
			return true;
		}
		bool loadState(const uint8_t* data, size_t size, gnubase::plugin::StateContext /*context*/) override
		{
			if (size != m_parameters.size() * sizeof(double))
				return false;
			for (size_t i = 0; i < m_parameters.size(); ++i)
				std::memcpy(&m_parameters[i].value, data + (i * sizeof(double)), sizeof(double));
			return true;
		}

	private:
		Parameter& find(uint32_t id)
		{
			for (Parameter& parameter : m_parameters)
				if (parameter.info.id == id)
					return parameter;
			return m_parameters.front();
		}

		gnubase::plugin::Host& m_host;
		gnubase::plugin::HostParams* m_hostParams = nullptr;
		gnubase::plugin::Descriptor m_descriptor;
		std::vector<Parameter> m_parameters;
		std::string m_text = "first text";
	};

	// A plugin that changes its value when it loads a state, asks for a values rescan as plugins do, and can hold in
	// loadState until the test lets it go, so that the rescan's report can be seen before the load finishes.
	// NOLINTNEXTLINE(misc-multiple-inheritance): a plugin implements the API's extensions by inheriting them
	class LoadRescanPlugin final : public gnubase::plugin::Plugin,
								   public gnubase::plugin::Params,
								   public gnubase::plugin::AudioPorts,
								   public gnubase::plugin::State
	{
	public:
		static constexpr uint32_t g_gain = 0;

		explicit LoadRescanPlugin(gnubase::plugin::Host& host) : m_host(host) { m_descriptor.id = "test:loadrescan"; }

		bool init() override
		{
			m_hostParams = gnubase::plugin::extension<gnubase::plugin::HostParams>(m_host);
			return true;
		}

		void setValue(double value) { m_value.store(value, std::memory_order_relaxed); }

		void setValueAndRescan(double value)
		{
			setValue(value);
			if (m_hostParams != nullptr)
				m_hostParams->rescanParams(gnubase::plugin::HostParams::Values);
		}

		void failSave(bool fail) { m_failSave.store(fail, std::memory_order_relaxed); }

		void failLoadAt(size_t call)
		{
			const std::scoped_lock lock(m_mutex);
			m_failCall = call;
		}

		size_t completedLoads() const { return m_completedLoads.load(std::memory_order_acquire); }

		void holdLoad() { holdLoadAt(0); }

		// Holds the call-th loadState (1-based), or the next one for 0, until releaseLoad.
		void holdLoadAt(size_t call)
		{
			const std::scoped_lock lock(m_mutex);
			m_hold = true;
			m_holdCall = call;
			m_loadEntered = false;
			m_releaseLoad = false;
		}

		bool waitForLoad()
		{
			std::unique_lock lock(m_mutex);
			return m_changed.wait_for(lock, std::chrono::seconds(30), [this] { return m_loadEntered; });
		}

		void releaseLoad()
		{
			const std::scoped_lock lock(m_mutex);
			m_releaseLoad = true;
			m_changed.notify_all();
		}

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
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
			return gnubase::plugin::provide<gnubase::plugin::Params, gnubase::plugin::AudioPorts,
				gnubase::plugin::State>(this, id);
		}

		uint32_t audioPortCount(bool /*input*/) const override { return 1; }
		bool audioPortInfo(bool input, uint32_t index, gnubase::plugin::AudioPortInfo& info) const override
		{
			if (index != 0)
				return false;
			info = gnubase::plugin::AudioPortInfo{};
			info.id = input ? 1 : 2;
			info.name = input ? "In" : "Out";
			info.channelCount = 2;
			info.layout = gnubase::plugin::ChannelLayout::Stereo;
			info.flags = gnubase::plugin::AudioPortInfo::Main;
			return true;
		}

		uint32_t paramCount() const override { return 1; }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			if (index != 0)
				return false;
			info = gnubase::plugin::ParamInfo{};
			info.id = g_gain;
			info.name = "Gain";
			info.flags = gnubase::plugin::ParamInfo::Automatable;
			info.minimum = -24.0;
			info.maximum = 24.0;
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			if (param != g_gain)
				return false;
			value = m_value.load(std::memory_order_relaxed);
			return true;
		}
		bool paramValueToText(uint32_t /*param*/, double value, std::string& text) const override
		{
			text = std::to_string(value);
			return true;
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

		bool saveState(std::vector<uint8_t>& data, gnubase::plugin::StateContext /*context*/) override
		{
			if (m_failSave.load(std::memory_order_relaxed))
				return false;
			const double value = m_value.load(std::memory_order_relaxed);
			data.resize(sizeof(value));
			std::memcpy(data.data(), &value, sizeof(value));
			return true;
		}
		bool loadState(const uint8_t* data, size_t size, gnubase::plugin::StateContext /*context*/) override
		{
			if (size != sizeof(double))
				return false;
			double value = 0.0;
			std::memcpy(&value, data, sizeof(value));
			m_value.store(value, std::memory_order_relaxed);
			if (m_hostParams != nullptr)
				m_hostParams->rescanParams(gnubase::plugin::HostParams::Values);
			bool fail = false;
			{
				std::unique_lock lock(m_mutex);
				const size_t call = ++m_loadCalls;
				if (m_hold && (m_holdCall == 0 || m_holdCall == call))
				{
					m_loadEntered = true;
					m_changed.notify_all();
					m_changed.wait_for(lock, std::chrono::seconds(30), [this] { return m_releaseLoad; });
					m_hold = false;
				}
				fail = m_failCall != 0 && m_failCall == call;
			}
			m_completedLoads.fetch_add(1, std::memory_order_release);
			return !fail;
		}

	private:
		gnubase::plugin::Host& m_host;
		gnubase::plugin::HostParams* m_hostParams = nullptr;
		gnubase::plugin::Descriptor m_descriptor;
		std::atomic<double> m_value{0.0};
		std::atomic<bool> m_failSave{false};
		std::atomic<size_t> m_completedLoads{0};
		std::mutex m_mutex;
		std::condition_variable m_changed;
		bool m_hold = false;
		size_t m_holdCall = 0;
		size_t m_failCall = 0;
		size_t m_loadCalls = 0;
		bool m_loadEntered = false;
		bool m_releaseLoad = false;
	};
}

namespace
{
	struct ScriptedSetup
	{
		ObjectId track = 0;
		ObjectId channel = 0;
		Json slot;
		ScriptedPlugin* plugin = nullptr;
	};

	ScriptedSetup setUpScripted(Engine& engine, Client& client, const std::string& plugin = "builtin:eq",
		const std::filesystem::path& pluginFile = {})
	{
		auto first = std::make_shared<std::atomic<ScriptedPlugin*>>(nullptr);
		engine.setRenderPluginFactory(
			[first](const std::string& /*plugin*/, uint32_t /*channels*/, gnubase::plugin::Host& host)
			{
				auto plugin = std::make_unique<ScriptedPlugin>();
				plugin->hostParams = gnubase::plugin::extension<gnubase::plugin::HostParams>(host);
				ScriptedPlugin* expected = nullptr;
				first->compare_exchange_strong(expected, plugin.get());
				return std::unique_ptr<gnubase::plugin::Plugin>(plugin.release());
			});
		ScriptedSetup setup;
		if (!pluginFile.empty())
		{
			std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
			run(client, "plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
			const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
			REQUIRE(scanned.has_value());
		}
		run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
		const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
		setup.track = added.at("track").at("id").get<ObjectId>();
		setup.channel = added.at("channel").at("id").get<ObjectId>();
		setup.slot = insert(client, setup.channel, plugin.c_str());
		waitForPlugin(client, setup.slot, "active");
		setup.plugin = first->load();
		return setup;
	}

	size_t historySteps(Client& client)
	{
		return run(client, "history.get").at("steps").size();
	}

	const Json* pointAt(const Json& points, int64_t position)
	{
		for (const Json& point : points)
			if (point.at("position") == position)
				return &point;
		return nullptr;
	}

	bool received(const ScriptedPlugin& plugin, uint32_t param, int64_t offset, double value)
	{
		const size_t count = plugin.receivedCount.load();
		for (size_t i = 0; i < count; ++i)
			if (plugin.received[i].param == param && plugin.received[i].offset == offset &&
				std::abs(plugin.received[i].value - value) < 1e-9)
				return true;
		return false;
	}

	bool receivedAny(const ScriptedPlugin& plugin, uint32_t param)
	{
		const size_t count = plugin.receivedCount.load();
		for (size_t i = 0; i < count; ++i)
			if (plugin.received[i].param == param)
				return true;
		return false;
	}

	size_t receivedValue(const RescanPlugin& plugin, uint32_t param, double value)
	{
		const size_t count = plugin.receivedCount.load();
		size_t matches = 0;
		for (size_t i = 0; i < count; ++i)
			if (plugin.received[i].param == param && std::abs(plugin.received[i].value - value) < 1e-9)
				++matches;
		return matches;
	}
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

TEST_CASE("a plugin's gesture on an output bus insert writes touch automation of the bus", "[integration]")
{
	Engine engine;
	Client client(engine);
	auto made = std::make_shared<std::unique_ptr<gnubase::plugin::Plugin>>(std::make_unique<TouchPlugin>());
	auto* touch = static_cast<TouchPlugin*>(made->get());
	engine.setRenderPluginFactory([made](const std::string& /*plugin*/, uint32_t /*channels*/,
									  gnubase::plugin::Host& /*host*/) { return std::move(*made); });
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	ObjectId bus = 0;
	const Json project = run(client, "project.get");
	for (const Json& each : project.at("busses"))
		if (each.at("direction") == "output")
			bus = each.at("id").get<ObjectId>();
	REQUIRE(bus != 0);
	const Json slot = insert(client, bus, "builtin:eq");
	waitForPlugin(client, slot, "active");
	const ObjectId lane = run(client, "automationLane.add",
		{{"bus", bus}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", g_bellGain}}}, {"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}, {"shape", "step"}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	const auto pointsOf = [&client, bus, lane]()
	{
		const Json listed = run(client, "automationLane.list", {{"bus", bus}});
		for (const Json& each : listed.at("lanes"))
			if (each.at("id") == lane)
				return each.at("points");
		return Json::array();
	};
	REQUIRE(until([&] { return pointsOf().size() > 1; }));
	const Json points = pointsOf();
	REQUIRE(points.size() == 2);
	// A bus lane's points are musical ticks: a quarter into the 100-frame block.
	CHECK(points.at(1).at("position") == gnubase::test::ticks(25));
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

TEST_CASE("a plugin's own changes with no lane in write mode add no history step", "[integration]")
{
	Engine engine;
	Client client(engine);
	auto made = std::make_shared<std::unique_ptr<gnubase::plugin::Plugin>>(std::make_unique<TouchPlugin>());
	auto* touch = static_cast<TouchPlugin*>(made->get());
	touch->emitParam = TouchPlugin::g_reported;
	touch->emitValue = 0.5;
	engine.setRenderPluginFactory([made](const std::string& /*plugin*/, uint32_t /*channels*/,
									  gnubase::plugin::Host& /*host*/) { return std::move(*made); });
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "builtin:eq");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Reported").is_null(); }));

	// The plugin's gesture sets its reported parameter, which the document follows, but nothing writes automation.
	const size_t steps = historySteps(client);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	REQUIRE(until([&] { return parameterOf(client, channel, "Reported").at("value").get<double>() == 0.5; }));
	CHECK(historySteps(client) == steps);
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
	// The test sends one real-time block, whose output events are lost if the host answers after the block's deadline,
	// two block periods (about 4 ms): a loaded machine often doesn't run the host process that soon. Patient deadlines,
	// as for the other tests of what passes through a host (#950).
	options.deadlines.realtimeMinimum = options.deadlines.offline;
	options.deadlines.realtimeMaximum = options.deadlines.offline;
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
			CHECK(reported[i].stamp.position == 50);
			CHECK_THAT(reported[i + 1].value, WithinAbs(0.47213595499957939, 1e-6));
			CHECK(reported[i + 1].stamp.position == 50);
		}
	}
	CHECK(found);
	slot.destroy();
}

namespace
{
	using Kind = plugins::ParameterChange::Kind;

	// Plays blocks of 100 frames into a slot, from project position 0 on.
	class SlotPlayer
	{
	public:
		explicit SlotPlayer(plugins::PluginSlot& slot) : m_slot(slot) {}

		void play(const std::vector<std::pair<uint32_t, double>>& parameters = {})
		{
			graph::EventBuffer eventsIn(4);
			for (const auto& [id, value] : parameters)
			{
				graph::ProcessEvent event;
				event.type = graph::ProcessEvent::Type::Parameter;
				event.parameter = id;
				event.parameterValue = value;
				eventsIn.add(event);
			}
			graph::EventBuffer eventsOut(4);
			graph::TransportSegment segment;
			segment.frames = 100;
			segment.position = m_position;
			const graph::TransportBlock transport{true, m_position, &segment, 1};
			const std::array<float*, 2> buffers{m_audio[0].data(), m_audio[1].data()};
			m_slot.process({buffers.data(), 2, 100, eventsIn, eventsOut, transport});
			m_position += 100;
		}

	private:
		plugins::PluginSlot& m_slot;
		int64_t m_position = 0;
		std::array<std::vector<float>, 2> m_audio{std::vector<float>(100), std::vector<float>(100)};
	};

	std::vector<plugins::ParameterChange> take(gnubase::rt::MpmcQueue<plugins::ParameterChange>& queue)
	{
		std::vector<plugins::ParameterChange> changes;
		plugins::ParameterChange change;
		while (queue.tryPop(change))
			changes.push_back(change);
		return changes;
	}
}

TEST_CASE("a gesture ends when its plugin is deactivated or fails", "[unit]")
{
	gnubase::rt::MpmcQueue<plugins::ParameterChange> queue{64};
	auto made = std::make_unique<ScriptedPlugin>();
	ScriptedPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made), 7, &queue);
	REQUIRE(slot.activate(48000.0, 100));
	SlotPlayer player(slot);
	plugin.emitGestureOnNextBlock(g_bellGain, 6.0);
	player.play();
	player.play();
	const std::vector<plugins::ParameterChange> touched = take(queue);
	REQUIRE(touched.size() == 2);
	REQUIRE(touched[0].kind == Kind::GestureBegin);

	const bool fails = GENERATE(false, true);
	if (fails)
	{
		plugin.failProcess();
		player.play();
		player.play();
	}
	else
	{
		slot.deactivate();
	}
	const std::vector<plugins::ParameterChange> ended = take(queue);
	REQUIRE(ended.size() == 1);
	CHECK(ended[0].kind == Kind::GestureEnd);
	CHECK(ended[0].slot == 7);
	CHECK(ended[0].parameter == g_bellGain);
	CHECK(ended[0].gesture == touched[0].gesture);
	CHECK(ended[0].stamp.playing);
	CHECK(ended[0].stamp.position == 199); // the last frame the plugin processed
	slot.destroy();
	CHECK(take(queue).empty()); // once
}

TEST_CASE("a gesture's end waits while the engine's queue is full", "[unit]")
{
	using Type = gnubase::plugin::EventType;
	gnubase::rt::MpmcQueue<plugins::ParameterChange> queue{4};
	auto made = std::make_unique<ScriptedPlugin>();
	made->script({{0, Type::ParamGestureBegin, g_bellGain, 0, 0.0}, {0, Type::ParamValue, g_bellGain, 1, 1.0},
		{0, Type::ParamValue, g_bellGain, 2, 2.0}, {0, Type::ParamValue, g_bellGain, 3, 3.0},
		{0, Type::ParamValue, g_bellGain, 4, 4.0}, {0, Type::ParamGestureEnd, g_bellGain, 5, 0.0},
		{1, Type::ParamGestureBegin, g_bellGain, 0, 0.0}, {2, Type::ParamValue, g_bellGain, 0, 5.0}});
	plugins::PluginSlot slot(std::move(made), 7, &queue);
	REQUIRE(slot.activate(48000.0, 100));
	SlotPlayer player(slot);
	player.play();
	player.play(); // still full: the next gesture's begin is lost
	const std::vector<plugins::ParameterChange> first = take(queue);
	REQUIRE(first.size() == 4);
	CHECK(first[0].kind == Kind::GestureBegin);
	CHECK(first[3].kind == Kind::Value);

	player.play();
	const std::vector<plugins::ParameterChange> rest = take(queue);
	REQUIRE(rest.size() == 2);
	CHECK(rest[0].kind == Kind::GestureEnd);
	CHECK(rest[0].gesture == first[0].gesture);
	CHECK(rest[0].stamp.position == 5); // where it happened
	CHECK(rest[1].kind == Kind::Value);
	CHECK(rest[1].gesture == 0); // no gesture the engine knows of
	slot.destroy();
}

TEST_CASE("a gesture's second begin ends the first one", "[unit]")
{
	using Type = gnubase::plugin::EventType;
	gnubase::rt::MpmcQueue<plugins::ParameterChange> queue{64};
	auto made = std::make_unique<ScriptedPlugin>();
	made->script({{0, Type::ParamGestureBegin, g_bellGain, 0, 0.0}, {1, Type::ParamGestureBegin, g_bellGain, 5, 0.0},
		{1, Type::ParamValue, g_bellGain, 6, 1.0}, {1, Type::ParamGestureEnd, g_bellGain, 7, 0.0}});
	plugins::PluginSlot slot(std::move(made), 7, &queue);
	REQUIRE(slot.activate(48000.0, 100));
	SlotPlayer player(slot);
	player.play();
	player.play();
	const std::vector<plugins::ParameterChange> changes = take(queue);
	REQUIRE(changes.size() == 5);
	CHECK(changes[1].kind == Kind::GestureEnd);
	CHECK(changes[1].gesture == changes[0].gesture);
	CHECK(changes[1].stamp.position == 105); // where the second one begins
	CHECK(changes[2].kind == Kind::GestureBegin);
	CHECK(changes[2].gesture != changes[0].gesture);
	CHECK(changes[3].gesture == changes[2].gesture);
	CHECK(changes[4].kind == Kind::GestureEnd);
	CHECK(changes[4].gesture == changes[2].gesture);
	slot.destroy();
}

TEST_CASE("a gesture begun while its plugin is inactive ends when it can't go on", "[unit]")
{
	gnubase::rt::MpmcQueue<plugins::ParameterChange> queue{64};
	auto made = std::make_unique<ScriptedPlugin>();
	ScriptedPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made), 7, &queue);
	plugin.emitGestureOnNextBlock(g_bellGain, 6.0);
	slot.flushParameters();
	const std::vector<plugins::ParameterChange> begun = take(queue);
	REQUIRE(begun.size() == 2);
	REQUIRE(begun[0].kind == Kind::GestureBegin);

	SECTION("the slot is destroyed")
	{
		slot.destroy();
	}
	SECTION("a rescan brings another parameter list")
	{
		plugin.addParameter();
		REQUIRE(slot.refreshParameters(gnubase::plugin::HostParams::All));
	}
	SECTION("a state brings another parameter list")
	{
		REQUIRE(slot.loadState({1}));
	}
	const std::vector<plugins::ParameterChange> ended = take(queue);
	REQUIRE(ended.size() == 1);
	CHECK(ended[0].kind == Kind::GestureEnd);
	CHECK(ended[0].parameter == g_bellGain);
	CHECK(ended[0].gesture == begun[0].gesture);
	slot.destroy();
	CHECK(take(queue).empty()); // once
}

TEST_CASE("a gesture's end in a late block of a host process comes with the next block", "[integration]")
{
	plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	// The end's block takes 1.5 s, longer than its deadline; the other blocks have as long to be in time.
	options.deadlines.realtimeMinimum = std::chrono::seconds(1);
	options.deadlines.realtimeMaximum = std::chrono::seconds(1);
	options.deadlines.hang = std::chrono::seconds(60);
	plugins::HostManager manager(options);
	TestHost host;
	std::unique_ptr<gnubase::plugin::remote::RemotePlugin> remote =
		manager.create({"test:touch", "", "GNUbase"}, &host);
	REQUIRE(remote->init());
	const gnubase::plugin::remote::RemotePlugin& plugin = *remote;
	gnubase::rt::MpmcQueue<plugins::ParameterChange> queue{64};
	plugins::PluginSlot slot(std::move(remote), 7, &queue);
	REQUIRE(slot.activate(48000.0, 100));
	SlotPlayer player(slot);
	const auto playUntilTaken = [&](size_t count)
	{
		std::vector<plugins::ParameterChange> changes;
		CHECK(until(
			[&]
			{
				player.play();
				for (const plugins::ParameterChange& change : take(queue))
					changes.push_back(change);
				return changes.size() >= count;
			}));
		return changes;
	};

	player.play({{1, 1.0}}); // Touch on: the gesture begins
	const std::vector<plugins::ParameterChange> begun = playUntilTaken(2);
	REQUIRE(begun.size() == 2);
	CHECK(begun[0].kind == Kind::GestureBegin);
	CHECK(begun[1].kind == Kind::Value);

	SECTION("late")
	{
		player.play({{1, 0.0}, {3, 1500.0}});
		CHECK(take(queue).empty());
		CHECK(slot.failed());
		CHECK(plugin.failure() == gnubase::plugin::remote::Failure::None);
	}
	SECTION("lost with its host process")
	{
		REQUIRE(manager.hosts().size() == 1);
		REQUIRE(manager.kill(manager.hosts().front().process));
	}
	const std::vector<plugins::ParameterChange> ended = playUntilTaken(1);
	REQUIRE(ended.size() == 1);
	CHECK(ended[0].kind == Kind::GestureEnd);
	CHECK(ended[0].gesture == begun[0].gesture);
	slot.destroy();
}

TEST_CASE("switching a slot off ends the touch pass of its plugin's open gesture", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const gnubase::test::TempDir dir;
	const ScriptedSetup setup = setUpScripted(engine, client, "test:gain", dir.path() / "gain.test");
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track},
			{"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", ScriptedPlugin::g_reported}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", 4000}, {"value", 1.0}, {"shape", "step"}}}}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	setup.plugin->emitGestureOnNextBlock(ScriptedPlugin::g_reported, 0.5);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	REQUIRE(pointAt(lanePoints(client, setup.track, lane), 50) != nullptr);
	REQUIRE(pointAt(lanePoints(client, setup.track, lane), 4000) == nullptr); // the pass replaces the curve

	run(client, "plugin.set", {{"slot", setup.slot}, {"active", false}});
	waitForPlugin(client, setup.slot, "inactive");
	run(client, "audio.render", {{"frames", 100}});
	CHECK(pointAt(lanePoints(client, setup.track, lane), 4000) != nullptr); // the pass ended before it
}

TEST_CASE("a plugin in a slot that is off gets the values set and reports its own changes", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const gnubase::test::TempDir dir;
	const ScriptedSetup setup = setUpScripted(engine, client, "test:gain", dir.path() / "gain.test");
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	const auto set = [&](double value)
	{
		run(client, "parameter.set",
			{{"channel", setup.channel},
				{"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", ScriptedPlugin::g_reported}}},
				{"value", value}});
	};
	set(0.25); // no block runs before the slot goes off
	run(client, "plugin.set", {{"slot", setup.slot}, {"active", false}});
	waitForPlugin(client, setup.slot, "inactive");
	CHECK(until([&] { return received(*setup.plugin, ScriptedPlugin::g_reported, 0, 0.25); }));
	set(0.75);
	CHECK(until([&] { return received(*setup.plugin, ScriptedPlugin::g_reported, 0, 0.75); }));

	// A knob turned in the plugin's editor: it asks its host for a flush, and the document follows. A flush has no
	// position, so a locate before it doesn't make it a change from before the locate.
	run(client, "transport.locate", {{"position", 30000}});
	run(client, "audio.render", {{"frames", 100}});
	REQUIRE(run(client, "transport.get").at("locates").get<uint64_t>() == 1);
	REQUIRE(setup.plugin->hostParams != nullptr);
	setup.plugin->emitGestureOnNextBlock(g_bellGain, 6.0);
	setup.plugin->hostParams->requestParamFlush();
	REQUIRE(until([&] { return setup.plugin->gestureEmitted(); }));
	CHECK(until(
		[&]
		{
			run(client, "audio.render", {{"frames", 100}}); // no cue thread drains the changes offline
			return parameterOf(client, setup.channel, "Bell").at("value").get<double>() == 6.0;
		}));
	const Json touched = run(client, "automation.touched").at("touched");
	REQUIRE(!touched.empty());
	CHECK(touched.at(0).at("target").at("parameter") == g_bellGain); // the last touched parameter, for QC Learn
}

TEST_CASE("a plugin gesture in touch mode punches out at the sample its end played", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	using Type = gnubase::plugin::EventType;
	setup.plugin->script({{0, Type::ParamGestureBegin, g_bellGain, 0, 0.0}, {0, Type::ParamValue, g_bellGain, 25, 6.0},
		{0, Type::ParamGestureEnd, g_bellGain, 50, 0.0}});
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", 40000}, {"value", 5.0}, {"shape", "step"}}}}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	run(client, "transport.play");
	// A single render far past the gesture: the changes are drained after it, but the punch out is at the end's sample.
	run(client, "audio.render", {{"frames", 48000}});
	const Json points = lanePoints(client, setup.track, lane);
	const Json* written = pointAt(points, 25);
	REQUIRE(written != nullptr);
	CHECK_THAT(written->at("value").get<double>(), WithinAbs(6.0, 1e-9));
	// The original curve after the gesture's end comes back: the punch out was where the gesture ended, not at 48000.
	REQUIRE(pointAt(points, 40000) != nullptr);
	CHECK_THAT(pointAt(points, 40000)->at("value").get<double>(), WithinAbs(5.0, 1e-9));
}

TEST_CASE("a plugin gesture that crosses a cycle lap punches out at the right locator", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	using Type = gnubase::plugin::EventType;
	// The gesture writes in the first lap and ends in the next: touch punches out where the lap jumped, not where the
	// end's command ran after the render.
	setup.plugin->script({{0, Type::ParamGestureBegin, g_bellGain, 0, 0.0}, {0, Type::ParamValue, g_bellGain, 50, 3.0},
		{12, Type::ParamGestureEnd, g_bellGain, 10, 0.0}});
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "transport.set", {{"left", 0}, {"right", 1000}, {"cycle", true}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 2500}});
	// All the changes are drained after the render, when the transport is two laps on; their own laps still say the
	// pass jumped at the right locator before the gesture's end.
	const Json points = lanePoints(client, setup.track, lane);
	INFO(points.dump());
	const Json* punched = pointAt(points, 1000);
	REQUIRE(punched != nullptr);
	// Touch returns to the value from before the gesture, which the lane has from the project's start (#2990).
	CHECK_THAT(punched->at("value").get<double>(), WithinAbs(0.0, 1e-9));
	REQUIRE(pointAt(points, 0) != nullptr);
	CHECK_THAT(pointAt(points, 0)->at("value").get<double>(), WithinAbs(0.0, 1e-9));
	const Json* written = pointAt(points, 50);
	REQUIRE(written != nullptr);
	CHECK_THAT(written->at("value").get<double>(), WithinAbs(3.0, 1e-9));
}

TEST_CASE(
	"a cycle lap doesn't end a write pass before the plugin changes stamped with that lap (#2461)", "[integration]")
{
	gnubase::test::CommandHolds holds; // declared before the engine: its command thread waits in hold()
	Engine engine;
	Client client(engine);
	const gnubase::test::ReleaseHolds releaseHolds{holds};
	engine.registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
		[&holds](CommandContext&) { return holds.hold(); });
	const ScriptedSetup setup = setUpScripted(engine, client);
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	run(client, "transport.locate", {{"position", 0}});
	gnubase::test::HeldCueThread held(engine);
	run(client, "audio.start");
	REQUIRE(held.waitUntilHeld());
	run(client, "transport.play");
	setup.plugin->emitGestureOnNextBlock(g_bellGain, 3.0);
	const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
	while (!setup.plugin->gestureEmitted() && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	REQUIRE(setup.plugin->gestureEmitted());
	// The gesture played into the audio queue, stamped with the lap it happened in. Wait until the cycle has jumped
	// past that lap, so the lap signal posted after the changes ends the pass the changes wrote.
	const uint64_t lap = run(client, "transport.get").at("laps").get<uint64_t>();
	while (
		run(client, "transport.get").at("laps").get<uint64_t>() <= lap && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	REQUIRE(std::chrono::steady_clock::now() < deadline);
	// Hold the command thread so the cue thread queues both the lap signal and the plugin changes before either runs.
	Client holder(engine, "holder");
	Client probe(engine, "probe");
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	const RequestId base = probe.send("transport.get");
	REQUIRE(held.release());
	size_t probes = 0;
	while (std::chrono::steady_clock::now() < deadline)
	{
		const RequestId id = probe.send("transport.get");
		++probes;
		if (id >= base + probes + 3) // transport.update, automation.takePluginChanges and automation.syncLaps queued
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	REQUIRE(std::chrono::steady_clock::now() < deadline);
	holds.release(1);
	run(client, "transport.get"); // drains the queue behind the hold
	const Json points = lanePoints(client, setup.track, lane);
	INFO(points.dump());
	// The gesture's value wrote in its lap and the lap punched the pass out at the right locator.
	const Json* punched = pointAt(points, 24000);
	REQUIRE(punched != nullptr);
	CHECK_THAT(punched->at("value").get<double>(), WithinAbs(3.0, 1e-9));
	CHECK(points.size() == 3); // the first one is the value from before the gesture (#2990)
	CHECK(run(client, "automation.get").at("writingLanes") == Json::array());
	run(client, "transport.stop");
	run(client, "audio.stop");
}

TEST_CASE("a queued plugin change judged by its own stamp is written after a stop, and ends its pass", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	// A point past the change: an open pass that ran on would replace it.
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 20000}, {"value", 5.0}, {"shape", "linear"}}}}});
	// The transport stands; the change says it played at sample 50, as a change queued before a stop does.
	const Json result = run(client, "automation.pluginChanges",
		{{"slot", setup.slot}, {"parameter", g_bellGain},
			{"changes",
				{{{"kind", "value"}, {"value", 2.0}, {"position", 50}, {"playing", true}, {"lap", 0},
					{"arrangerJumps", 0}, {"lapFrom", -1}, {"arrangerJumpFrom", -1}}}}});
	CHECK(result.value("skipped", false) == false);
	const Json points = lanePoints(client, setup.track, lane);
	const Json* written = pointAt(points, 50);
	REQUIRE(written != nullptr);
	CHECK_THAT(written->at("value").get<double>(), WithinAbs(2.0, 1e-9));
	// The change ended its pass where it played: the point after it survives, where an open pass would have replaced
	// everything from its punch in on (the next playback's write would have continued it, #70).
	REQUIRE(pointAt(points, 20000) != nullptr);
	CHECK_THAT(pointAt(points, 20000)->at("value").get<double>(), WithinAbs(5.0, 1e-9));
}

TEST_CASE("a queued plugin change from before a locate doesn't erase points at its old position", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	// A point past the stale change: an open pass started at the old position would erase it.
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 20000}, {"value", 5.0}, {"shape", "linear"}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	run(client, "transport.locate", {{"position", 30000}});
	REQUIRE(run(client, "transport.get").at("locates").get<uint64_t>() == 1);
	// A change queued before the locate, delivered after it: it must not open a pass at sample 50.
	run(client, "automation.pluginChanges",
		{{"slot", setup.slot}, {"parameter", g_bellGain},
			{"changes",
				{{{"kind", "value"}, {"value", 2.0}, {"position", 50}, {"playing", true}, {"lap", 0},
					{"arrangerJumps", 0}, {"locates", 0}, {"lapFrom", -1}, {"arrangerJumpFrom", -1}}}}});
	const Json points = lanePoints(client, setup.track, lane);
	CHECK(pointAt(points, 50) == nullptr);
	REQUIRE(pointAt(points, 20000) != nullptr);
	CHECK_THAT(pointAt(points, 20000)->at("value").get<double>(), WithinAbs(5.0, 1e-9));
}

TEST_CASE("a plugin gesture released before a locate still releases the lane after it", "[integration]")
{
	const bool continues = GENERATE(false, true);
	CAPTURE(continues);
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", 40000}, {"value", 5.0}, {"shape", "step"}}}}});
	run(client, "automation.set", {{"writeMode", "touch"}, {"continueOnTransportJump", continues}});
	const auto change = [](const char* kind, double value, int64_t position, uint64_t locates, uint64_t gesture)
	{
		return Json{{"kind", kind}, {"value", value}, {"position", position}, {"playing", true}, {"lap", 0},
			{"arrangerJumps", 0}, {"locates", locates}, {"lapFrom", -1}, {"arrangerJumpFrom", -1},
			{"gesture", gesture}};
	};
	const auto send = [&](Json changes)
	{
		run(client, "automation.pluginChanges",
			{{"slot", setup.slot}, {"parameter", g_bellGain}, {"changes", std::move(changes)}});
	};
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	// The gesture began and wrote before the locate.
	send(Json::array({change("begin", 0.0, 10, 0, 1), change("value", 6.0, 25, 0, 1)}));
	run(client, "transport.locate", {{"position", 30000}});
	REQUIRE(run(client, "transport.get").at("locates").get<uint64_t>() == 1);
	if (continues)
	{
		// Writing goes on at the new position: a value there starts a held pass. The stale end must release it as of
		// now, not at its old position, so the curve past the locate comes back.
		run(client, "audio.render", {{"frames", 100}});
		send(Json::array({change("value", 4.0, 30050, 1, 1)}));
	}
	// The release was queued before the locate and arrives after it, carrying the old locate count.
	send(Json::array({change("end", 0.0, 50, 0, 1)}));
	if (continues)
	{
		const Json points = lanePoints(client, setup.track, lane);
		INFO(points.dump());
		CHECK(pointAt(points, 50) == nullptr);
		REQUIRE(pointAt(points, 40000) != nullptr);
		CHECK_THAT(pointAt(points, 40000)->at("value").get<double>(), WithinAbs(5.0, 1e-9));
	}
	else
	{
		// The release ended the blocked gesture, so the next knob move records.
		send(Json::array({change("begin", 0.0, 30010, 1, 2), change("value", 3.0, 30020, 1, 2)}));
		const Json points = lanePoints(client, setup.track, lane);
		INFO(points.dump());
		CHECK(pointAt(points, 50) == nullptr);
		const Json* moved = pointAt(points, 30020);
		REQUIRE(moved != nullptr);
		CHECK_THAT(moved->at("value").get<double>(), WithinAbs(3.0, 1e-9));
	}
}

TEST_CASE("the engine doesn't send a plugin back the value the plugin reported", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	// The document knows the plugin's parameters before playback starts.
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	using Type = gnubase::plugin::EventType;
	setup.plugin->script({{0, Type::ParamGestureBegin, ScriptedPlugin::g_reported, 0, 0.0},
		{0, Type::ParamValue, ScriptedPlugin::g_reported, 25, 0.8},
		{0, Type::ParamGestureEnd, ScriptedPlugin::g_reported, 50, 0.0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	run(client, "audio.render", {{"frames", 100}});
	CHECK(!receivedAny(*setup.plugin, ScriptedPlugin::g_reported));
}

TEST_CASE("a direct plugin change updates a reported parameter", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	const Json result = run(client, "automation.pluginChanges",
		{{"slot", setup.slot}, {"parameter", ScriptedPlugin::g_reported},
			{"changes",
				{{{"kind", "value"}, {"value", 0.5}, {"position", 50}, {"playing", true}, {"lap", 0},
					{"arrangerJumps", 0}, {"lapFrom", -1}, {"arrangerJumpFrom", -1}}}}});
	INFO(result.dump());
	CHECK_THAT(parameterOf(client, setup.channel, "Reported").at("value").get<double>(), WithinAbs(0.5, 1e-9));
}

TEST_CASE("a host value set on a reported plugin parameter reaches the plugin", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	// A value the host sets isn't the plugin's own report: the automation sends it.
	run(client, "parameter.set",
		{{"channel", setup.channel},
			{"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", ScriptedPlugin::g_reported}}},
			{"value", 0.7}});
	run(client, "audio.render", {{"frames", 100}});
	CHECK(received(*setup.plugin, ScriptedPlugin::g_reported, 0, 0.7));
}

TEST_CASE("a re-posted parameter list keeps the value the plugin reported", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	using Type = gnubase::plugin::EventType;
	setup.plugin->script({{0, Type::ParamGestureBegin, ScriptedPlugin::g_reported, 0, 0.0},
		{0, Type::ParamValue, ScriptedPlugin::g_reported, 25, 0.5},
		{0, Type::ParamGestureEnd, ScriptedPlugin::g_reported, 50, 0.0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	REQUIRE(until(
		[&]
		{
			const Json reported = parameterOf(client, setup.channel, "Reported");
			return !reported.is_null() && std::abs(reported.at("value").get<double>() - 0.5) < 1e-9;
		}));
	// A list with the value the plugin had when it was made, as audio.updatePlugins posts it, must not set it back.
	run(client, "plugin.parameters",
		{{"slots",
			{{{"slot", setup.slot},
				{"parameters",
					{{{"id", ScriptedPlugin::g_reported}, {"name", "Reported"}, {"module", ""}, {"unit", ""},
						{"minimum", 0.0}, {"maximum", 1.0}, {"default", 0.0}, {"stepCount", 0}, {"stepped", false},
						{"automatable", true}, {"hidden", false}, {"readOnly", false}, {"value", 0.0}}}}}}}});
	const Json kept = parameterOf(client, setup.channel, "Reported");
	REQUIRE(!kept.is_null());
	CHECK_THAT(kept.at("value").get<double>(), WithinAbs(0.5, 1e-9));
	run(client, "audio.updatePlugins");
	CHECK_THAT(parameterOf(client, setup.channel, "Reported").at("value").get<double>(), WithinAbs(0.5, 1e-9));
}

TEST_CASE("a change to a read-only or unlisted plugin parameter is skipped, not failed", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	const auto change = [&](uint32_t parameter)
	{
		return run(client, "automation.pluginChanges",
			{{"slot", setup.slot}, {"parameter", parameter},
				{"changes",
					{{{"kind", "value"}, {"value", 0.5}, {"position", 50}, {"playing", true}, {"lap", 0},
						{"arrangerJumps", 0}, {"lapFrom", -1}, {"arrangerJumpFrom", -1}}}}});
	};
	CHECK(change(ScriptedPlugin::g_meter).value("skipped", false));
	CHECK(change(9999).value("skipped", false));
	CHECK(run(client, "automationLane.list", {{"track", setup.track}}).at("lanes").empty());
}

TEST_CASE("a plugin.parameters batch skips a removed slot and keeps the others", "[integration]")
{
	Engine engine;
	Client client(engine);
	setUpScripted(engine, client);
	// Second slot on a channel of its own: the reported parameters of both are in the document.
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId otherChannel = added.at("channel").at("id").get<ObjectId>();
	const Json otherSlot = insert(client, otherChannel, "builtin:eq");
	waitForPlugin(client, otherSlot, "active");
	REQUIRE(until([&] { return !parameterOf(client, otherChannel, "Reported").is_null(); }));
	// A slot that went before the posted list ran: the batch must skip it and still apply the other slot's list.
	constexpr ObjectId goneSlot = 999999;
	run(client, "plugin.parameters",
		{{"slots",
			{{{"slot", goneSlot},
				 {"parameters",
					 {{{"id", ScriptedPlugin::g_reported}, {"name", "Gone"}, {"module", ""}, {"unit", ""},
						 {"minimum", 0.0}, {"maximum", 1.0}, {"default", 0.0}, {"stepCount", 0}, {"stepped", false},
						 {"automatable", true}, {"hidden", false}, {"readOnly", false}, {"value", 0.0}}}}},
				{{"slot", otherSlot},
					{"parameters",
						{{{"id", ScriptedPlugin::g_reported}, {"name", "Reported"}, {"module", ""}, {"unit", ""},
							{"minimum", 0.0}, {"maximum", 2.0}, {"default", 0.0}, {"stepCount", 0}, {"stepped", false},
							{"automatable", true}, {"hidden", false}, {"readOnly", false}, {"value", 0.0}}}}}}}});
	const Json updated = parameterOf(client, otherChannel, "Reported");
	REQUIRE(!updated.is_null());
	CHECK_THAT(updated.at("maximum").get<double>(), WithinAbs(2.0, 1e-9));
}

TEST_CASE("a reported plugin parameter outside its range is rejected", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	const auto listed = [&](double minimum, double maximum)
	{
		return Json{{"slots",
			{{{"slot", setup.slot},
				{"parameters",
					{{{"id", ScriptedPlugin::g_reported}, {"name", "Reported"}, {"module", ""}, {"unit", ""},
						{"minimum", minimum}, {"maximum", maximum}, {"default", 0.0}, {"stepCount", 0},
						{"stepped", false}, {"automatable", true}, {"hidden", false}, {"readOnly", false},
						{"value", 0.0}}}}}}}};
	};
	const Result bad = client.call("plugin.parameters", listed(1.0, 0.0));
	CHECK(!bad.ok());
	CHECK(bad.error.find("minimum") != std::string::npos);
}

TEST_CASE("a drain applies a plugin's changes in the order they happened", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	using Type = gnubase::plugin::EventType;
	// A gesture to 0.8, then, after its end, a plain change to 0.3: in touch mode the end punches out, so written out
	// of order the plain change would be gone.
	setup.plugin->script({{0, Type::ParamGestureBegin, g_bellGain, 0, 0.0}, {0, Type::ParamValue, g_bellGain, 25, 0.8},
		{0, Type::ParamGestureEnd, g_bellGain, 50, 0.0}, {0, Type::ParamValue, g_bellGain, 75, 0.3}});
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automation.set", {{"writeMode", "touch"}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	const Json points = lanePoints(client, setup.track, lane);
	const Json* last = pointAt(points, 75);
	REQUIRE(last != nullptr);
	CHECK_THAT(last->at("value").get<double>(), WithinAbs(0.3, 1e-9));
}

TEST_CASE("concurrent plugin gestures join one undo step", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	constexpr uint32_t band3Gain = 22;
	using Type = gnubase::plugin::EventType;
	setup.plugin->script(
		{{0, Type::ParamGestureBegin, g_bellGain, 10, 0.0}, {0, Type::ParamGestureBegin, band3Gain, 20, 0.0},
			{0, Type::ParamValue, g_bellGain, 30, 1.0}, {0, Type::ParamValue, band3Gain, 40, 2.0},
			{1, Type::ParamValue, g_bellGain, 10, 1.5}, {1, Type::ParamValue, band3Gain, 20, 2.5},
			{2, Type::ParamGestureEnd, g_bellGain, 10, 0.0}, {2, Type::ParamGestureEnd, band3Gain, 20, 0.0}});
	run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}});
	run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", band3Gain}}},
			{"write", true}});
	run(client, "transport.play");
	const size_t before = historySteps(client);
	run(client, "audio.render", {{"frames", 100}});
	run(client, "audio.render", {{"frames", 100}});
	run(client, "audio.render", {{"frames", 100}});
	CHECK(historySteps(client) == before + 1);
}

TEST_CASE("a plugin gesture whose parameter the slot doesn't know or loses joins no later gestures", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const gnubase::test::TempDir dir;
	const ScriptedSetup setup = setUpScripted(engine, client, "test:gain", dir.path() / "gain.test");
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Bell").is_null(); }));
	run(client, "automationLane.add",
		{{"track", setup.track}, {"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", g_bellGain}}},
			{"write", true}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	using Type = gnubase::plugin::EventType;
	std::vector<ScriptedPlugin::Emission> gestures{{1, Type::ParamGestureBegin, g_bellGain, 10, 0.0},
		{1, Type::ParamValue, g_bellGain, 20, 1.0}, {1, Type::ParamGestureEnd, g_bellGain, 30, 0.0},
		{2, Type::ParamGestureBegin, g_bellGain, 10, 0.0}, {2, Type::ParamValue, g_bellGain, 20, 2.0},
		{2, Type::ParamGestureEnd, g_bellGain, 30, 0.0}};

	SECTION("a parameter the slot doesn't know")
	{
		gestures.push_back({0, Type::ParamGestureBegin, 999, 10, 0.0});
		gestures.push_back({0, Type::ParamValue, 999, 20, 1.0});
		gestures.push_back({0, Type::ParamGestureEnd, 999, 30, 0.0});
	}
	SECTION("a list rescan while the slot is off")
	{
		run(client, "plugin.set", {{"slot", setup.slot}, {"active", false}});
		waitForPlugin(client, setup.slot, "inactive");
		REQUIRE(setup.plugin->hostParams != nullptr);
		setup.plugin->emitGestureOnNextBlock(g_bellGain, 6.0);
		setup.plugin->hostParams->requestParamFlush();
		// The flush still uses the slot's parameter list after the plugin emitted the gesture, and jobs run in order.
		engine.pluginHosts().run([] {}).get();
		REQUIRE(setup.plugin->gestureEmitted());
		setup.plugin->addParameter();
		setup.plugin->hostParams->rescanParams(gnubase::plugin::HostParams::All);
		REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Added").is_null(); }));
		run(client, "plugin.set", {{"slot", setup.slot}, {"active", true}});
		waitForPlugin(client, setup.slot, "active");
	}
	setup.plugin->script(gestures);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	const size_t before = historySteps(client);
	run(client, "audio.render", {{"frames", 100}});
	CHECK(historySteps(client) == before + 1);
	run(client, "audio.render", {{"frames", 100}});
	CHECK(historySteps(client) == before + 2);
}

namespace
{
	// An engine whose command thread a test holds while the plugin in a slot turns its knobs, and the commands that
	// ran since, up to the stop.
	struct BusyEngine
	{
		gnubase::test::CommandHolds holds; // declared before the engine: its command thread waits in hold()
		std::mutex mutex;
		std::map<std::string, size_t> ran; // by name; under mutex
		bool stopped = false;              // transport.stop ran, and what runs later doesn't count; under mutex
		Engine engine;
		Client client{engine};
		Client holder{engine, "holder"};
		const gnubase::test::ReleaseHolds releaseHolds{holds};
		ScriptedSetup setup;

		BusyEngine()
		{
			engine.registerCommand(
				{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
				[this](CommandContext&) { return holds.hold(); });
			setup = setUpScripted(engine, client);
			REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
			engine.setCommandRanHook(
				[this](const std::string& command)
				{
					const std::scoped_lock lock(mutex);
					if (stopped)
						return;
					++ran[command];
					stopped = command == "transport.stop";
				});
		}

		// Starts the playback and waits until the audio thread plays, so that every later block is a playing one.
		void play()
		{
			run(client, "transport.play");
			REQUIRE(until([&] { return run(client, "transport.get").at("position").get<int64_t>() > 0; }));
		}

		void hold()
		{
			holder.send("test.hold");
			REQUIRE(holds.waitEntered(1));
			const std::scoped_lock lock(mutex);
			ran.clear();
			stopped = false;
		}

		void turn(uint32_t param, uint32_t blocks) const
		{
			setup.plugin->turn(param, blocks);
			REQUIRE(until([&] { return setup.plugin->turned(); }));
		}

		// Lets the command thread go on, stops the playback and returns what ran until then, the stop included.
		std::map<std::string, size_t> stop()
		{
			const RequestId sent = client.send("transport.stop");
			holds.release(1);
			run(client, "transport.get");
			INFO("transport.stop was request " << sent);
			const std::scoped_lock lock(mutex);
			return ran;
		}
	};
}

TEST_CASE("a stop waits for a few commands only, however much a plugin changed while the engine was busy (#3172)",
	"[integration]")
{
	BusyEngine busy;
	run(busy.client, "transport.set", {{"left", 0}, {"right", 4800}, {"cycle", true}});
	run(busy.client, "audio.start");
	busy.play();
	busy.hold();
	// 240 changes in twelve gestures, over several laps of the cycle. A note moved then waits as the stop does (#3171).
	for (int gesture = 0; gesture < 12; ++gesture)
		busy.turn(ScriptedPlugin::g_reported, 20);
	const std::map<std::string, size_t> ran = busy.stop();
	INFO(Json(ran).dump());
	for (const auto& [command, count] : ran)
	{
		CAPTURE(command);
		// The gestures, in eight commands at most, and one that waited when the hold began.
		CHECK(count <= (command == "automation.pluginChanges" ? 9 : 2));
	}
	CHECK(parameterOf(busy.client, busy.setup.channel, "Reported").at("value") == 1.0); // the last one's
	run(busy.client, "audio.stop");
}

TEST_CASE("the gestures that waited for a busy engine are written with an undo step each (#3172)", "[integration]")
{
	BusyEngine busy;
	const ObjectId lane = run(busy.client, "automationLane.add",
		{{"track", busy.setup.track},
			{"target", {{"type", "plugin"}, {"slot", busy.setup.slot}, {"parameter", ScriptedPlugin::g_reported}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(busy.client, "automation.set", {{"writeMode", "touch"}});
	run(busy.client, "audio.start");
	busy.play();
	const size_t steps = historySteps(busy.client);
	busy.hold();
	busy.turn(ScriptedPlugin::g_reported, 10);
	busy.turn(ScriptedPlugin::g_reported, 10);
	busy.stop();
	CHECK(historySteps(busy.client) == steps + 2);
	const Json points = lanePoints(busy.client, busy.setup.track, lane);
	INFO(points.dump());
	// Each ramp is there from a tenth at its first block to its end nine blocks later, which releases the lane.
	size_t ramps = 0;
	for (const Json& point : points)
		if (std::abs(point.at("value").get<double>() - 0.1) < 1e-9 &&
			pointAt(points, point.at("position").get<int64_t>() + 900) != nullptr)
			++ramps;
	CHECK(ramps == 2);
	run(busy.client, "audio.stop");
}

TEST_CASE("a stepped plugin parameter with fractional steps keeps its steps", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Stepped").is_null(); }));
	// parameter.set rounds to the nearest of the four steps, 0.25, not to 1.
	const Json set = run(client, "parameter.set",
		{{"channel", setup.channel},
			{"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", ScriptedPlugin::g_stepped}}},
			{"value", 0.6}});
	CHECK_THAT(set.at("parameter").at("value").get<double>(), WithinAbs(0.5, 1e-9));
	// Text input rounds to the same step, through the generic parser when the plugin doesn't parse texts.
	const Json byText = run(client, "parameter.set",
		{{"channel", setup.channel},
			{"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", ScriptedPlugin::g_stepped}}},
			{"text", "0.6"}});
	CHECK_THAT(byText.at("parameter").at("value").get<double>(), WithinAbs(0.5, 1e-9));
	CHECK(byText.at("parameter").at("text") == "0.50");
	// A gesture's write rounds the same way.
	const ObjectId lane = run(client, "automationLane.add",
		{{"track", setup.track},
			{"target", {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", ScriptedPlugin::g_stepped}}},
			{"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	using Type = gnubase::plugin::EventType;
	setup.plugin->script({{0, Type::ParamGestureBegin, ScriptedPlugin::g_stepped, 0, 0.0},
		{0, Type::ParamValue, ScriptedPlugin::g_stepped, 25, 0.3},
		{0, Type::ParamGestureEnd, ScriptedPlugin::g_stepped, 50, 0.0}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	const Json points = lanePoints(client, setup.track, lane);
	const Json* written = pointAt(points, 25);
	REQUIRE(written != nullptr);
	CHECK_THAT(written->at("value").get<double>(), WithinAbs(0.25, 1e-9));
}

TEST_CASE("a plugin's reported parameters use its own texts and module group", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const gnubase::test::TempDir dir;
	const ScriptedSetup setup = setUpScripted(engine, client, "test:gain", dir.path() / "gain.test");
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	const Json target = {{"type", "plugin"}, {"slot", setup.slot}, {"parameter", ScriptedPlugin::g_reported}};

	// The plugin's own value text names the value, and its module path is the parameter's group.
	const Json reported = parameterOf(client, setup.channel, "Reported");
	CHECK(reported.at("text") == "Silent");
	CHECK(reported.at("module") == "Oscillators/Osc 1");
	CHECK(reported.at("unit") == "dB");
	// A parameter the plugin doesn't convert keeps the generic number text; its module and unit stay empty.
	const Json bell = parameterOf(client, setup.channel, "Bell");
	REQUIRE(!bell.is_null());
	CHECK(bell.at("text") == "0.00");
	CHECK(bell.at("module") == "");
	CHECK(bell.at("unit") == "");

	// Text the plugin parses sets its value, and the result is the plugin's own text again.
	const Json half = run(client, "parameter.set", {{"channel", setup.channel}, {"target", target}, {"text", "Half"}})
						  .at("parameter");
	CHECK_THAT(half.at("value").get<double>(), WithinAbs(0.5, 1e-9));
	CHECK(half.at("text") == "Half");
	const Json got = run(client, "parameter.get", {{"channel", setup.channel}, {"target", target}}).at("parameter");
	CHECK_THAT(got.at("value").get<double>(), WithinAbs(0.5, 1e-9));
	CHECK(got.at("text") == "Half");
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	CHECK(received(*setup.plugin, ScriptedPlugin::g_reported, 0, 0.5));

	// A value the plugin doesn't name still gets the plugin's text for it.
	const Json quarter =
		run(client, "parameter.set", {{"channel", setup.channel}, {"target", target}, {"value", 0.25}}).at("parameter");
	CHECK(quarter.at("text") == "Quarter");

	// Text the plugin refuses falls back to the generic number parser and display.
	const Json other =
		run(client, "parameter.set", {{"channel", setup.channel}, {"target", target}, {"text", "0.3"}}).at("parameter");
	CHECK_THAT(other.at("value").get<double>(), WithinAbs(0.3, 1e-9));
	CHECK(other.at("text") == "Other");
	const Result bad = client.call("parameter.set", {{"channel", setup.channel}, {"target", target}, {"text", "Loud"}});
	CHECK(!bad.ok());
	CHECK_THAT(bad.error, ContainsSubstring("Loud"));

	// Quick controls describe the parameter with the same plugin text and module.
	run(client, "quickControl.assign", {{"track", setup.track}, {"slot", 0}, {"target", target}});
	const Json quick = run(client, "quickControl.list", {{"track", setup.track}}).at("quickControls").at(0);
	CHECK(quick.at("text") == "Other");
	CHECK(quick.at("module") == "Oscillators/Osc 1");
	CHECK(quick.at("unit") == "dB");
}

TEST_CASE("quickControl.loadDefaults assigns a hosted effect plug-in's first automatable parameters in its order",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const gnubase::test::TempDir dir;
	const ScriptedSetup setup = setUpScripted(engine, client, "test:gain", dir.path() / "gain.test");
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	run(client, "quickControl.assign", {{"track", setup.track}, {"slot", 7}, {"target", {{"type", "volume"}}}});
	CHECK(run(client, "quickControl.list", {{"track", setup.track}}).at("quickControls").at(7).at("target") ==
		Json{{"type", "volume"}});

	// The read-only, hidden and non-automatable parameters are skipped, in the order the plug-in reported them, and
	// the slots past the last parameter stay empty.
	const Json loaded = run(client, "quickControl.loadDefaults", {{"track", setup.track}}).at("quickControls");
	REQUIRE(loaded.size() == 8);
	const auto target = [&setup](uint32_t parameter)
	{ return Json{{"type", "plugin"}, {"slot", setup.slot}, {"parameter", parameter}}; };
	CHECK(loaded.at(0).at("target") == target(ScriptedPlugin::g_reported));
	CHECK(loaded.at(0).at("name") == "Reported");
	CHECK(loaded.at(1).at("target") == target(g_bellGain));
	CHECK(loaded.at(1).at("name") == "Bell");
	CHECK(loaded.at(2).at("target") == target(ScriptedPlugin::g_stepped));
	CHECK(loaded.at(2).at("name") == "Stepped");
	for (size_t slot = 3; slot < g_maxQuickControls; ++slot)
		CHECK(loaded.at(slot).at("target").is_null());
	for (const Json& each : loaded)
	{
		const std::string name = each.value("name", std::string());
		CHECK(name != "Meter");
		CHECK(name != "Hidden");
		CHECK(name != "Fixed");
	}

	// Replacing the assignments is one undo step.
	run(client, "history.undo");
	const Json undone = run(client, "quickControl.list", {{"track", setup.track}}).at("quickControls");
	CHECK(undone.at(0).at("target").is_null());
	CHECK(undone.at(7).at("target") == Json{{"type", "volume"}});
	run(client, "history.redo");
	const Json redone = run(client, "quickControl.list", {{"track", setup.track}}).at("quickControls");
	CHECK(redone.at(0).at("target") == target(ScriptedPlugin::g_reported));
	CHECK(redone.at(2).at("target") == target(ScriptedPlugin::g_stepped));
}

TEST_CASE("a failed slot's parameter texts fall back to generic texts without asking its plugin", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ScriptedSetup setup = setUpScripted(engine, client);
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	CHECK(parameterOf(client, setup.channel, "Reported").at("text") == "Silent");
	setup.plugin->failProcess();
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	const int queries = setup.plugin->textQueries.load();
	const Json listed = run(client, "parameter.list", {{"channel", setup.channel}});
	CHECK(setup.plugin->textQueries.load() == queries);
	bool found = false;
	for (const Json& each : listed.at("parameters"))
		if (each.at("name") == "Reported")
		{
			found = true;
			CHECK(each.at("text") == "0.00");
			CHECK(each.at("unit") == "dB");
			// The unit describes the plugin's plain values, not GNUbase's 0 to 1: typed text with it is refused.
			const Result typed = client.call(
				"parameter.set", {{"channel", setup.channel}, {"target", each.at("target")}, {"text", "-6 dB"}});
			CHECK(!typed.ok());
		}
	CHECK(found);
}

TEST_CASE("a plugin's texts reach the engine through a host process", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& hosts = engine.pluginHosts();
	hosts.setExecutable(GNUBASE_PLUGINHOST);
	gnubase::plugin::remote::Deadlines deadlines;
	deadlines.realtimeMinimum = deadlines.offline;
	deadlines.realtimeMaximum = deadlines.offline;
	deadlines.query = std::chrono::seconds(10);
	hosts.setDeadlines(deadlines);
	engine.setRenderPluginFactory(
		[&engine](const std::string& plugin, uint32_t /*channels*/,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin != "test:gain")
				return nullptr;
			return engine.pluginHosts().loadHere(plugins::PluginRef{plugin, "", "GNUbase"}, &host);
		});
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gain.test";
	std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
	run(client, "plugins.scan", {{"paths", Json::array({file.u8string()})}, {"timeout", 30000}});
	const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:gain");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Gain").is_null(); }));
	const Json gain = parameterOf(client, channel, "Gain");
	const Json& target = gain.at("target");
	CHECK(gain.at("module") == "");
	CHECK(gain.at("unit") == "dB");
	CHECK(gain.at("text") == "0.000 dB");

	// The value reaches the plugin and its own text comes back through the host process.
	const Json set =
		run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"text", "-6 dB"}}).at("parameter");
	CHECK_THAT(set.at("value").get<double>(), WithinAbs(-6.0, 1e-9));
	CHECK(set.at("text") == "-6.000 dB");
	const Json got = run(client, "parameter.get", {{"channel", channel}, {"target", target}}).at("parameter");
	CHECK_THAT(got.at("value").get<double>(), WithinAbs(-6.0, 1e-9));
	CHECK(got.at("text") == "-6.000 dB");

	// With no module, the automation targets group the parameter under the plugin's name.
	const Json targets = run(client, "automationLane.targets", {{"track", track}}).at("targets");
	bool found = false;
	for (const Json& each : targets)
		if (each.at("target") == target)
		{
			found = true;
			CHECK(each.at("group") == "GNUbase Test Gain");
		}
	CHECK(found);
}

TEST_CASE("a hung plugin host doesn't stall value texts for each parameter", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& hosts = engine.pluginHosts();
	hosts.setExecutable(GNUBASE_PLUGINHOST);
	constexpr std::chrono::milliseconds queryDeadline{300};
	gnubase::plugin::remote::Deadlines deadlines;
	deadlines.realtimeMinimum = deadlines.offline;
	deadlines.realtimeMaximum = deadlines.offline;
	deadlines.query = queryDeadline;
	hosts.setDeadlines(deadlines);
	engine.setRenderPluginFactory(
		[&engine](const std::string& plugin, uint32_t /*channels*/,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin != "test:textstall")
				return nullptr;
			return engine.pluginHosts().loadHere(plugins::PluginRef{plugin, "", "GNUbase"}, &host);
		});
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "textstall.test";
	std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
	run(client, "plugins.scan", {{"paths", Json::array({file.u8string()})}, {"timeout", 30000}});
	const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:textstall");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Parameter 1").is_null(); }));
	const std::vector<plugins::HostManager::HostStatus> running = hosts.hosts();
	REQUIRE(running.size() == 1);
	const uint32_t process = running.front().process;
	const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", 2}};
	CHECK(parameterOf(client, channel, "Parameter 1").at("text") == "0.000"); // the plugin's own text
	run(client, "quickControl.assign", {{"track", track}, {"slot", 0}, {"target", target}});
	// Hang texts On reaches the plugin with a block; its main thread then holds the first value-text query.
	run(client, "parameter.set",
		{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 1}}}, {"value", 1.0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});

	const auto timed = [&](const char* command, Json parameters)
	{
		const auto start = std::chrono::steady_clock::now();
		Json result = run(client, command, std::move(parameters));
		const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - start;
		INFO(command << " took " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms");
		// One unanswered query, not one per parameter (3.9 s before); the margin is for slow runners.
		CHECK(elapsed < 5 * queryDeadline);
		return result;
	};
	int described = 0;
	const Json listed = timed("parameter.list", {{"channel", channel}});
	for (const Json& each : listed.at("parameters"))
	{
		if (each.at("target").at("type") != "plugin" || each.at("target").at("slot") != slot)
			continue;
		if (each.at("name") == "Hang texts")
			continue;
		CHECK(each.at("text") == "0.00");
		++described;
	}
	CHECK(described == 12);
	const Json targets = timed("automationLane.targets", {{"track", track}});
	bool targetListed = false;
	for (const Json& each : targets.at("targets"))
		if (each.at("target") == target)
		{
			targetListed = true;
			CHECK(each.at("text") == "0.00");
		}
	CHECK(targetListed);
	const Json quick = timed("quickControl.list", {{"track", track}});
	CHECK(quick.at("quickControls").at(0).at("text") == "0.00");
	CHECK(hosts.kill(process));
}

TEST_CASE("a plugin's reported parameters are grouped by module in automation targets", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const gnubase::test::TempDir dir;
	const ScriptedSetup setup = setUpScripted(engine, client, "test:gain", dir.path() / "gain.test");
	REQUIRE(until([&] { return !parameterOf(client, setup.channel, "Reported").is_null(); }));
	const Json targets = run(client, "automationLane.targets", {{"track", setup.track}}).at("targets");
	const auto targetNamed = [&targets](uint32_t parameter) -> const Json*
	{
		for (const Json& target : targets)
			if (target.at("target").at("type") == "plugin" && target.at("target").at("parameter") == parameter)
				return &target;
		return nullptr;
	};
	const Json* reported = targetNamed(ScriptedPlugin::g_reported);
	REQUIRE(reported != nullptr);
	CHECK(reported->at("group") == "Oscillators/Osc 1");
	CHECK(reported->at("module") == "Oscillators/Osc 1");
	const Json* stepped = targetNamed(ScriptedPlugin::g_stepped);
	REQUIRE(stepped != nullptr);
	CHECK(stepped->at("group") == "GNUbase Test Gain");
	CHECK(stepped->at("module") == "");
}

#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	// test:touch's parameters.
	constexpr uint32_t g_touch = 1;
	constexpr uint32_t g_touchValue = 2;
	constexpr uint32_t g_touchHold = 4;
	constexpr uint32_t g_touchTurn = 5;

	// A hosted test:touch in a slot that plays. A block that sets its Hold is late until release() lets it go, however
	// fast or slow the machine is.
	struct LateTouch
	{
		static gnubase::plugin::remote::Deadlines deadlines()
		{
			gnubase::plugin::remote::Deadlines deadlines;
			deadlines.realtimeMinimum = std::chrono::milliseconds(200);
			deadlines.realtimeMaximum = std::chrono::milliseconds(200);
			deadlines.hang = std::chrono::minutes(5);
			deadlines.query = std::chrono::seconds(30);
			return deadlines;
		}

		static plugins::HostManager::Options options()
		{
			plugins::HostManager::Options options;
			options.executable = GNUBASE_PLUGINHOST;
			options.deadlines = deadlines();
			return options;
		}

		LateTouch() : manager(options())
		{
			auto created = manager.create({"test:touch", "", "GNUbase"});
			REQUIRE(created->init());
			remote = created.get();
			slot = std::make_unique<plugins::PluginSlot>(std::move(created), 7, &queue);
			REQUIRE(slot->activate(48000.0, 100));
			player = std::make_unique<SlotPlayer>(*slot);
			REQUIRE(playInTime().empty()); // its start isn't late then
		}

		void release(double hold) const
		{
			std::string text;
			REQUIRE(remote->paramValueToText(g_touchHold, hold + 0.5, text));
		}

		double value() const
		{
			double value = -1.0;
			remote->paramValue(g_touchValue, value);
			return value;
		}

		// Plays until a block is answered in time, and returns the changes that came until then.
		std::vector<plugins::ParameterChange> playInTime()
		{
			CHECK(until(
				[this]
				{
					player->play();
					return !slot->failed();
				}));
			return take(queue);
		}

		plugins::HostManager manager;
		gnubase::rt::MpmcQueue<plugins::ParameterChange> queue{64};
		std::unique_ptr<plugins::PluginSlot> slot;
		std::unique_ptr<SlotPlayer> player;
		gnubase::plugin::remote::RemotePlugin* remote = nullptr;
	};
}

TEST_CASE("a late block's own value doesn't replace the newer one the next block set", "[integration]")
{
	LateTouch late;
	late.player->play({{g_touch, 1.0}, {g_touchHold, 1.0}}); // begins a gesture and moves Value to 0.5
	REQUIRE(late.slot->failed());
	late.player->play({{g_touchValue, 0.75}}); // goes out while the plugin still has the first block
	REQUIRE(late.slot->failed());
	late.release(1.0);
	const std::vector<plugins::ParameterChange> changes = late.playInTime();
	REQUIRE(changes.size() == 1);
	CHECK(changes[0].kind == Kind::GestureBegin);
	CHECK(late.value() == 0.75);
}

TEST_CASE("all values a plugin sets in late blocks arrive in their order", "[integration]")
{
	LateTouch late;
	std::vector<double> wanted;
	SECTION("two in one block")
	{
		wanted = {0.4, 0.8};
		late.player->play({{g_touchTurn, 0.8}, {g_touchHold, 1.0}});
	}
	SECTION("in two late blocks in a row")
	{
		wanted = {0.1, 0.2, 0.4, 0.8};
		late.player->play({{g_touchTurn, 0.2}, {g_touchHold, 1.0}});
		REQUIRE(late.slot->failed());
		late.player->play({{g_touchTurn, 0.8}});
	}
	REQUIRE(late.slot->failed());
	late.release(1.0);
	std::vector<double> values;
	for (const plugins::ParameterChange& change : late.playInTime())
	{
		CHECK(change.kind == Kind::Value);
		CHECK(change.parameter == g_touchValue);
		values.push_back(change.value);
	}
	CHECK(values == wanted);
	CHECK(late.value() == 0.8);
}

TEST_CASE("the document gets the last value a plugin sets in late blocks", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& hosts = engine.pluginHosts();
	hosts.setExecutable(GNUBASE_PLUGINHOST);
	hosts.setDeadlines(LateTouch::deadlines());
	std::atomic<gnubase::plugin::remote::RemotePlugin*> remote{nullptr};
	engine.setRenderPluginFactory(
		[&hosts, &remote](const std::string& plugin, uint32_t /*channels*/,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin != "test:touch")
				return nullptr;
			auto made = hosts.loadHere(plugins::PluginRef{plugin, "", "GNUbase"}, &host);
			remote = made.get();
			return made;
		});
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "touch.test";
	std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
	run(client, "plugins.scan", {{"paths", Json::array({file.u8string()})}, {"timeout", 30000}});
	const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const ObjectId channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:touch");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Value").is_null(); }));
	REQUIRE(remote != nullptr);
	const auto block = [&](const std::vector<std::pair<uint32_t, double>>& values)
	{
		for (const auto& [parameter, value] : values)
			run(client, "parameter.set",
				{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}}},
					{"value", value}});
		run(client, "audio.render", {{"frames", 100}});
		return parameterOf(client, channel, "Value").at("value").get<double>();
	};
	CHECK(block({{g_touchTurn, 0.2}, {g_touchHold, 1.0}}) == 0.0);
	CHECK(block({{g_touchTurn, 0.8}}) == 0.0);
	std::string text;
	REQUIRE(remote.load()->paramValueToText(g_touchHold, 1.5, text));
	CHECK(until([&] { return block({}) == 0.8; }));
}

TEST_CASE("a reload keeps only the late changes of the crashed plugin that the new one has too", "[integration]")
{
	LateTouch late;
	const bool saved = GENERATE(false, true);
	INFO("saved " << saved);
	std::vector<uint8_t> state;
	if (saved)
		REQUIRE(late.remote->saveState(state, gnubase::plugin::StateContext::Project));
	late.player->play({{g_touch, 1.0}, {g_touchHold, 1.0}}); // begins a gesture and moves Value to 0.5
	REQUIRE(late.slot->failed());
	late.player->play({{g_touchHold, 2.0}});
	late.release(1.0);
	// The first block's answer comes while the second one is late, so what it carries waits for a block in time.
	REQUIRE(until(
		[&late]
		{
			if (late.value() != 0.5)
				late.player->play();
			return late.value() == 0.5;
		}));
	REQUIRE(late.slot->failed());
	REQUIRE(take(late.queue).empty());

	const uint64_t instance = late.manager.instanceOf(*late.remote);
	REQUIRE(late.manager.kill(late.remote->host()->processId()));
	REQUIRE(until([&late] { return late.remote->failure() != gnubase::plugin::remote::Failure::None; }));
	REQUIRE(late.manager.reloadInstance(instance).empty());
	late.manager.run([] {}).get();
	REQUIRE(late.remote->failure() == gnubase::plugin::remote::Failure::None);

	// The new instance has no gesture open. It has the value, unless it came back with the state from before it, whose
	// Touch at 0 makes it end a gesture.
	std::vector<double> values;
	for (const plugins::ParameterChange& change : late.playInTime())
	{
		CHECK(change.kind != Kind::GestureBegin);
		CHECK(change.gesture == 0);
		if (change.kind == Kind::Value)
			values.push_back(change.value);
	}
	CHECK(values == (saved ? std::vector<double>{} : std::vector<double>{0.5}));
	CHECK(late.value() == (saved ? 0.0 : 0.5));
}

TEST_CASE("a hosted instrument's parameters are listed, set, undone and saved", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.setRenderPluginFactory(
		[](const std::string& plugin, uint32_t /*channels*/,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin != "test:synth")
				return nullptr;
			return gnubase::testformat::createTestPlugin(plugin, host);
		});
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:synth";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.synth";
	descriptor.name = "GNUbase Test synth";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"instrument"};
	engine.pluginManager().noteLoaded({"test:synth", "", "GNUbase"}, descriptor);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 100}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json track = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	const auto instrumentParameter = [&](const std::string& name)
	{
		const Json listed = run(client, "parameter.list", {{"channel", channel}}).at("parameters");
		for (const Json& each : listed)
			if (each.at("name") == name && each.at("target").at("type") == "instrument")
				return each;
		return Json();
	};
	REQUIRE(until([&] { return !instrumentParameter("Volume").is_null(); }));

	const Json volume = instrumentParameter("Volume");
	const Json& target = volume.at("target");
	CHECK(target == Json{{"type", "instrument"}, {"parameter", 1}});
	CHECK(volume.at("minimum").get<double>() == -60.0);
	CHECK(volume.at("maximum").get<double>() == 0.0);
	CHECK(volume.at("default").get<double>() == -12.0);
	CHECK(volume.at("value").get<double>() == -12.0);
	CHECK(volume.at("text") == "-12.000 dB");

	const Json set =
		run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", -24.0}}).at("parameter");
	CHECK(set.at("value").get<double>() == -24.0);
	CHECK(set.at("text") == "-24.000 dB");
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", target}})
			  .at("parameter")
			  .at("value")
			  .get<double>() == -24.0);

	run(client, "history.undo");
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", target}})
			  .at("parameter")
			  .at("value")
			  .get<double>() == -12.0);
	run(client, "history.redo");
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", target}})
			  .at("parameter")
			  .at("value")
			  .get<double>() == -24.0);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "instrument-parameters.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	REQUIRE(until([&] { return !instrumentParameter("Volume").is_null(); }));
	const Json loaded = instrumentParameter("Volume");
	CHECK(loaded.at("target") == target);
	CHECK(loaded.at("value").get<double>() == -24.0);
	const Json project = run(client, "project.get");
	bool kept = false;
	for (const Json& each : project.at("channels"))
		if (each.at("id") == channel)
			kept = each.at("instrumentParameters") == Json::array({{{"parameter", 1}, {"value", -24.0}}});
	CHECK(kept);

	// Named as a plugin's parameter in the slot with the channel's id, it writes its instrument lane: a plugin lane's
	// slot would be none the loader finds (#2954).
	run(client, "track.set", {{"track", track.at("track").at("id")}, {"writeAutomation", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});
	run(client, "parameter.set",
		{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", channel}, {"parameter", 1}}},
			{"value", -30.0}});
	run(client, "transport.stop");
	const Json written = run(client, "project.get");
	REQUIRE(written.at("automation").size() == 1);
	CHECK(written.at("automation").at(0).at("target") == target);
	CHECK(written.at("automation").at(0).at("points").at(0).at("value") == -24.0); // before the write
	CHECK(written.at("automation").at(0).at("points").back().at("value") == -30.0);
	run(client, "project.save", {{"path", file}});

	// automation.release takes the same name for it.
	const auto writing = [&] { return !run(client, "automation.get").at("writingLanes").empty(); };
	run(client, "automation.set", {{"writeMode", "touch"}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});
	const Json control = {{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", channel}, {"parameter", 1}}}};
	Json change = control;
	change["value"] = -36.0;
	run(client, "parameter.set", change);
	CHECK(writing());
	run(client, "automation.release", {{"controls", {control}}});
	CHECK(!writing());
	run(client, "transport.stop");

	CHECK(run(client, "project.load", {{"path", file}}).at("warnings").empty());
	CHECK(run(client, "project.get").at("automation") == written.at("automation"));
}
#endif

TEST_CASE("a hosted instrument's parameter rescan takes the plugin's fresh values", "[integration]")
{
	Engine engine;
	Client client(engine);
	auto made = std::make_shared<std::atomic<RescanPlugin*>>(nullptr);
	engine.setRenderPluginFactory(
		[made](const std::string& plugin, uint32_t /*channels*/,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin != "test:rescan")
				return nullptr;
			auto rescan = std::make_unique<RescanPlugin>(host);
			made->store(rescan.get());
			return std::unique_ptr<gnubase::plugin::Plugin>(rescan.release());
		});
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:rescan";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.rescan";
	descriptor.name = "GNUbase Test rescan";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"instrument"};
	engine.pluginManager().noteLoaded({"test:rescan", "", "GNUbase"}, descriptor);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 100}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json track = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"instrument", "test:rescan"}});
	run(client, "audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Reported").is_null(); }));
	RescanPlugin* plugin = made->load();
	REQUIRE(plugin != nullptr);
	const Json reported = parameterOf(client, channel, "Reported");
	CHECK(reported.at("target") == Json{{"type", "instrument"}, {"parameter", RescanPlugin::g_reported}});
	CHECK(reported.at("value").get<double>() == 0.0);

	const size_t steps = historySteps(client);
	plugin->changeValuesAndRescan(0.25, 0.2);
	REQUIRE(until(
		[&]
		{
			const Json fresh = parameterOf(client, channel, "Reported");
			const Json kept = parameterOf(client, channel, "Static");
			return !fresh.is_null() && !kept.is_null() && std::abs(fresh.at("value").get<double>() - 0.25) < 1e-9 &&
				std::abs(kept.at("value").get<double>() - 0.2) < 1e-9;
		}));
	CHECK(historySteps(client) == steps);
}

TEST_CASE("a plugin's parameter rescans update the document in process", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	auto made = std::make_shared<std::atomic<RescanPlugin*>>(nullptr);
	engine.setRenderPluginFactory(
		[made](const std::string& /*plugin*/, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{
			auto plugin = std::make_unique<RescanPlugin>(host);
			made->store(plugin.get());
			return std::unique_ptr<gnubase::plugin::Plugin>(plugin.release());
		});
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "rescan.test";
	std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
	run(client, "plugins.scan", {{"paths", Json::array({file.u8string()})}, {"timeout", 30000}});
	const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:rescan");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Reported").is_null(); }));
	RescanPlugin* plugin = made->load();
	REQUIRE(plugin != nullptr);
	CHECK(parameterOf(client, channel, "Reported").at("module") == "Old");
	CHECK(parameterOf(client, channel, "Reported").at("unit") == "Old unit");

	// An Info rescan renames the parameter and its module group and unit, transiently.
	const size_t steps = historySteps(client);
	plugin->renameAndRescan();
	REQUIRE(until(
		[&]
		{
			return !parameterOf(client, channel, "Renamed").is_null() &&
				parameterOf(client, channel, "Reported").is_null();
		}));
	CHECK(parameterOf(client, channel, "Renamed").at("module") == "New");
	CHECK(parameterOf(client, channel, "Renamed").at("unit") == "New unit");
	CHECK(historySteps(client) == steps);

	// A Text rescan leaves the parameters as they are; the new text is read from the plugin.
	plugin->changeTextAndRescan();
	REQUIRE(until(
		[&]
		{
			const Json renamed = parameterOf(client, channel, "Renamed");
			return !renamed.is_null() && renamed.value("text", std::string()) == "changed text";
		}));
	CHECK(historySteps(client) == steps);

	// A Values rescan takes the plugin's value for every parameter, including one the host set, and sends nothing
	// back.
	const Json staticTarget = {{"type", "plugin"}, {"slot", slot}, {"parameter", RescanPlugin::g_static}};
	run(client, "parameter.set", {{"channel", channel}, {"target", staticTarget}, {"value", 0.5}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	REQUIRE(until([&] { return receivedValue(*plugin, RescanPlugin::g_static, 0.5) > 0; }));
	const size_t staticReceived = receivedValue(*plugin, RescanPlugin::g_static, 0.5);
	const size_t stepsBeforeValues = historySteps(client);
	plugin->changeValuesAndRescan(0.25, 0.2);
	REQUIRE(until(
		[&]
		{
			const Json reported = parameterOf(client, channel, "Renamed");
			const Json changed = parameterOf(client, channel, "Static");
			return !reported.is_null() && !changed.is_null() &&
				std::abs(reported.at("value").get<double>() - 0.25) < 1e-9 &&
				std::abs(changed.at("value").get<double>() - 0.2) < 1e-9;
		}));
	CHECK(historySteps(client) == stepsBeforeValues);
	run(client, "audio.updatePlugins");
	run(client, "audio.render", {{"frames", 100}});
	run(client, "audio.render", {{"frames", 100}});
	CHECK(receivedValue(*plugin, RescanPlugin::g_static, 0.5) == staticReceived);
	CHECK(receivedValue(*plugin, RescanPlugin::g_reported, 0.25) == 0);

	// A parameter list change while the plugin is inactive adds the parameter.
	run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	waitForPlugin(client, slot, "inactive");
	const size_t stepsBeforeAdd = historySteps(client);
	plugin->addParameterAndRescan();
	REQUIRE(until([&] { return !parameterOf(client, channel, "Added").is_null(); }));
	CHECK(parameterOf(client, channel, "Added").at("module") == "");
	CHECK(historySteps(client) == stepsBeforeAdd);
}

TEST_CASE("a stale parameter rescan from a plugin instance undo replaced is skipped", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	auto made = std::make_shared<std::atomic<RescanPlugin*>>(nullptr);
	engine.setRenderPluginFactory(
		[made](const std::string& /*plugin*/, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{
			auto plugin = std::make_unique<RescanPlugin>(host);
			made->store(plugin.get());
			return std::unique_ptr<gnubase::plugin::Plugin>(plugin.release());
		});
	const std::filesystem::path file = dir.path() / "rescan.test";
	std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
	run(client, "plugins.scan", {{"paths", Json::array({file.u8string()})}, {"timeout", 30000}});
	const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:rescan");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Reported").is_null(); }));
	RescanPlugin* plugin = made->load();
	REQUIRE(plugin != nullptr);

	// The live plugin holds 0.6, saved as a user preset; then it goes back to 0.0.
	plugin->changeValuesAndRescan(0.6, 0.0);
	REQUIRE(until([&] { return parameterOf(client, channel, "Reported").at("value").get<double>() == 0.6; }));
	const Json saved = run(client, "plugin.savePreset", {{"slot", slot}, {"name", "Warm"}});
	REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
	plugin->changeValuesAndRescan(0.0, 0.0);
	REQUIRE(until([&] { return parameterOf(client, channel, "Reported").at("value").get<double>() == 0.0; }));

	// Loading the preset sets the plugin and the document to 0.6 and records the undo step.
	const Json loading = run(client, "plugin.loadPreset", {{"slot", slot}, {"name", "Warm"}, {"source", "user"}});
	REQUIRE(gnubase::test::waitForJob(client, loading.at("job").at("id").get<uint64_t>()).at("state") == "done");
	REQUIRE(until([&] { return parameterOf(client, channel, "Reported").at("value").get<double>() == 0.6; }));
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Load plugin preset");

	// Hold the command thread after a marker command, so the rescan the old plugin asks for is queued before the
	// undo, while the parameter list it posts lands after it.
	std::mutex mutex;
	std::condition_variable changed;
	bool entered = false;
	bool release = false;
	engine.setCommandRanHook(
		[&](const std::string& command)
		{
			std::unique_lock lock(mutex);
			if (command != "history.get" || entered)
				return;
			entered = true;
			changed.notify_all();
			changed.wait(lock, [&] { return release; });
		});
	const RequestId marker = client.send("history.get");
	{
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return entered; }));
	}
	plugin->changeValuesAndRescan(0.9, 0.0);
	const RequestId undone = client.send("history.undo");
	{
		const std::scoped_lock lock(mutex);
		release = true;
	}
	changed.notify_all();
	Result undoneResult;
	bool finished = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (std::chrono::steady_clock::now() < deadline)
	{
		const std::optional<Message> message = client.wait(std::chrono::milliseconds(100));
		if (!message)
			continue;
		if (const auto* result = std::get_if<Result>(&*message); result != nullptr && result->request == undone)
		{
			undoneResult = *result;
			finished = true;
			break;
		}
	}
	engine.setCommandRanHook({});
	REQUIRE(finished);
	REQUIRE(undoneResult.ok());
	CHECK(marker < undone);
	// Undo restored the state before the preset load, with a new plugin instance; the old instance's rescan for 0.9
	// must not overwrite it.
	CHECK(parameterOf(client, channel, "Reported").at("value").get<double>() == 0.0);
}

TEST_CASE("a plugin's parameter rescans update the document through a host process", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& hosts = engine.pluginHosts();
	hosts.setExecutable(GNUBASE_PLUGINHOST);
	gnubase::plugin::remote::Deadlines deadlines;
	deadlines.realtimeMinimum = deadlines.offline;
	deadlines.realtimeMaximum = deadlines.offline;
	deadlines.query = std::chrono::seconds(10);
	hosts.setDeadlines(deadlines);
	engine.setRenderPluginFactory(
		[&engine](const std::string& plugin, uint32_t /*channels*/,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (plugin != "test:rescan")
				return nullptr;
			return engine.pluginHosts().loadHere(plugins::PluginRef{plugin, "", "GNUbase"}, &host);
		});
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "rescan.test";
	std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
	run(client, "plugins.scan", {{"paths", Json::array({file.u8string()})}, {"timeout", 30000}});
	const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:rescan");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Before").is_null(); }));
	CHECK(parameterOf(client, channel, "Before").at("module") == "Old");
	CHECK(parameterOf(client, channel, "Before").at("unit") == "Old unit");
	const Json command = {{"type", "plugin"}, {"slot", slot}, {"parameter", 1}};

	// Command 1 renames the target parameter and asks for an Info rescan.
	run(client, "parameter.set", {{"channel", channel}, {"target", command}, {"value", 1.0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	const size_t stepsAfterRename = historySteps(client);
	REQUIRE(until(
		[&]
		{
			return !parameterOf(client, channel, "After").is_null() && parameterOf(client, channel, "Before").is_null();
		}));
	CHECK(parameterOf(client, channel, "After").at("module") == "New");
	CHECK(parameterOf(client, channel, "After").at("unit") == "New unit");
	CHECK(historySteps(client) == stepsAfterRename);

	// Command 2 changes the target's value and asks for a Values rescan.
	run(client, "parameter.set", {{"channel", channel}, {"target", command}, {"value", 2.0}});
	run(client, "audio.render", {{"frames", 100}});
	const size_t stepsAfterValues = historySteps(client);
	REQUIRE(until(
		[&]
		{
			const Json after = parameterOf(client, channel, "After");
			return !after.is_null() && std::abs(after.at("value").get<double>() - 0.75) < 1e-9;
		}));
	CHECK(historySteps(client) == stepsAfterValues);
}

TEST_CASE("a rescan a preset load asks for doesn't enter the undo step before the load", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	auto made = std::make_shared<std::atomic<LoadRescanPlugin*>>(nullptr);
	engine.setRenderPluginFactory(
		[made](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{
			if (plugin != "test:loadrescan")
				return std::unique_ptr<gnubase::plugin::Plugin>();
			auto instance = std::make_unique<LoadRescanPlugin>(host);
			made->store(instance.get());
			return std::unique_ptr<gnubase::plugin::Plugin>(instance.release());
		});
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:loadrescan";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.loadrescan";
	descriptor.name = "GNUbase Test Load Rescan";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"audio-effect"};
	engine.pluginManager().noteLoaded({"test:loadrescan", "", "GNUbase"}, descriptor);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:loadrescan");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Gain").is_null(); }));
	const auto value = [&client, channel] { return parameterOf(client, channel, "Gain").at("value").get<double>(); };
	CHECK(value() == 0.0);
	LoadRescanPlugin* plugin = made->load();
	REQUIRE(plugin != nullptr);

	// Save a user preset whose state holds 0.75, while the document keeps the live plugin's 0.0.
	plugin->setValue(0.75);
	const Json saving = run(client, "plugin.savePreset", {{"slot", slot}, {"name", "Warm"}});
	REQUIRE(gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>()).at("state") == "done");
	plugin->setValue(0.0);
	CHECK(value() == 0.0);

	// Hold the load after it asked for its values rescan, and let the commands the rescan posted run while the load
	// has not finished yet: two commands after the posted update make sure a report it posted has landed.
	const size_t steps = historySteps(client);
	plugin->holdLoad();
	const Json loading = run(client, "plugin.loadPreset", {{"slot", slot}, {"name", "Warm"}, {"source", "user"}});
	REQUIRE(plugin->waitForLoad());
	run(client, "history.get");
	run(client, "history.get");
	plugin->releaseLoad();
	const Json loadedJob = gnubase::test::waitForJob(client, loading.at("job").at("id").get<uint64_t>());
	REQUIRE(loadedJob.at("state") == "done");
	CHECK(value() == 0.75);
	CHECK(historySteps(client) == steps + 1);
	run(client, "history.undo");
	CHECK(value() == 0.0);
}

TEST_CASE("two overlapping preset loads release their rescan hold when the second fails", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	auto made = std::make_shared<std::atomic<LoadRescanPlugin*>>(nullptr);
	engine.setRenderPluginFactory(
		[made](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{
			if (plugin != "test:loadrescan")
				return std::unique_ptr<gnubase::plugin::Plugin>();
			auto instance = std::make_unique<LoadRescanPlugin>(host);
			made->store(instance.get());
			return std::unique_ptr<gnubase::plugin::Plugin>(instance.release());
		});
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:loadrescan";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.loadrescan";
	descriptor.name = "GNUbase Test Load Rescan";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"audio-effect"};
	engine.pluginManager().noteLoaded({"test:loadrescan", "", "GNUbase"}, descriptor);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:loadrescan");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Gain").is_null(); }));
	LoadRescanPlugin* plugin = made->load();
	REQUIRE(plugin != nullptr);

	// Save a user preset whose state holds 0.75.
	plugin->setValue(0.75);
	const Json saving = run(client, "plugin.savePreset", {{"slot", slot}, {"name", "Warm"}});
	REQUIRE(gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>()).at("state") == "done");
	plugin->setValue(0.0);

	// Hold the second load and make it fail. Queue both loads while the command thread is held, so both are pending
	// before the first one's finish command runs.
	plugin->holdLoadAt(2);
	plugin->failLoadAt(2);
	std::mutex mutex;
	std::condition_variable changed;
	bool entered = false;
	bool release = false;
	engine.setCommandRanHook(
		[&](const std::string& command)
		{
			std::unique_lock lock(mutex);
			if (command != "history.get" || entered)
				return;
			entered = true;
			changed.notify_all();
			changed.wait(lock, [&] { return release; });
		});
	static_cast<void>(client.send("history.get"));
	{
		std::unique_lock lock(mutex);
		REQUIRE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return entered; }));
	}
	const RequestId first = client.send("plugin.loadPreset", {{"slot", slot}, {"name", "Warm"}, {"source", "user"}});
	const RequestId second = client.send("plugin.loadPreset", {{"slot", slot}, {"name", "Warm"}, {"source", "user"}});
	{
		const std::scoped_lock lock(mutex);
		release = true;
	}
	changed.notify_all();
	Result firstResult;
	Result secondResult;
	bool gotFirst = false;
	bool gotSecond = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while ((!gotFirst || !gotSecond) && std::chrono::steady_clock::now() < deadline)
	{
		const std::optional<Message> message = client.wait(std::chrono::milliseconds(100));
		if (!message)
			continue;
		const auto* result = std::get_if<Result>(&*message);
		if (result == nullptr)
			continue;
		if (result->request == first)
		{
			firstResult = *result;
			gotFirst = true;
		}
		else if (result->request == second)
		{
			secondResult = *result;
			gotSecond = true;
		}
	}
	engine.setCommandRanHook({});
	REQUIRE(gotFirst);
	REQUIRE(gotSecond);
	REQUIRE(firstResult.ok());
	REQUIRE(secondResult.ok());
	const uint64_t firstJob = firstResult.value.at("job").at("id").get<uint64_t>();
	const uint64_t secondJob = secondResult.value.at("job").at("id").get<uint64_t>();
	REQUIRE(plugin->waitForLoad());
	REQUIRE(until([&] { return run(client, "job.get", {{"job", firstJob}}).at("job").at("state") == "done"; }));
	plugin->releaseLoad();
	REQUIRE(until([&] { return run(client, "job.get", {{"job", secondJob}}).at("job").at("state") == "failed"; }));

	// The failed load released its hold, so a later rescan reaches the document.
	plugin->setValueAndRescan(0.5);
	REQUIRE(until(
		[&]
		{
			const Json gain = parameterOf(client, channel, "Gain");
			return !gain.is_null() && std::abs(gain.at("value").get<double>() - 0.5) < 1e-9;
		}));
}

TEST_CASE("an A/B switch whose save fails releases the preset load's rescan hold", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	auto made = std::make_shared<std::atomic<LoadRescanPlugin*>>(nullptr);
	engine.setRenderPluginFactory(
		[made](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{
			if (plugin != "test:loadrescan")
				return std::unique_ptr<gnubase::plugin::Plugin>();
			auto instance = std::make_unique<LoadRescanPlugin>(host);
			made->store(instance.get());
			return std::unique_ptr<gnubase::plugin::Plugin>(instance.release());
		});
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:loadrescan";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.loadrescan";
	descriptor.name = "GNUbase Test Load Rescan";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"audio-effect"};
	engine.pluginManager().noteLoaded({"test:loadrescan", "", "GNUbase"}, descriptor);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = insert(client, channel, "test:loadrescan");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Gain").is_null(); }));
	LoadRescanPlugin* plugin = made->load();
	REQUIRE(plugin != nullptr);

	// The first switch fills both A/B banks; the next one also loads the other bank's state.
	const Json setup = run(client, "plugin.compare", {{"slot", slot}});
	REQUIRE(gnubase::test::waitForJob(client, setup.at("job").at("id").get<uint64_t>()).at("state") == "done");
	plugin->failSave(true);
	const Json failing = run(client, "plugin.compare", {{"slot", slot}});
	const uint64_t failingJob = failing.at("job").at("id").get<uint64_t>();
	REQUIRE(until([&] { return run(client, "job.get", {{"job", failingJob}}).at("job").at("state") == "failed"; }));
	REQUIRE(until([&] { return plugin->completedLoads() >= 1; }));

	// The failed switch released the load's hold, so a later rescan reaches the document.
	plugin->setValueAndRescan(0.5);
	REQUIRE(until(
		[&]
		{
			const Json gain = parameterOf(client, channel, "Gain");
			return !gain.is_null() && std::abs(gain.at("value").get<double>() - 0.5) < 1e-9;
		}));
}

namespace
{
	// A plugin with two parameters whose values, as a preset or a state would leave them, aren't their defaults, and
	// that turns one itself when a test asks for it, as a knob in its editor does, in a gesture. A test reads what it
	// plays.
	// NOLINTNEXTLINE(misc-multiple-inheritance): a plugin implements the API's extensions by inheriting them
	class KnobPlugin final : public gnubase::plugin::Plugin,
							 public gnubase::plugin::Params,
							 public gnubase::plugin::AudioPorts
	{
	public:
		static constexpr uint32_t g_first = 1;
		static constexpr uint32_t g_second = 2;
		static constexpr double g_firstValue = 6.0;
		static constexpr double g_secondValue = 0.5;

		explicit KnobPlugin(gnubase::plugin::Host& host) : m_host(host) { m_descriptor.id = "test:knob"; }

		std::atomic<double> defaultValue{0.0}; // of both; the caller asks for the rescan
		double value(uint32_t param) const { return m_values.at(param - 1).load(); }
		// With the next block or flush.
		void turn(uint32_t param, double value)
		{
			m_turnedValue.store(value);
			m_turned.store(param);
			if (auto* params = gnubase::plugin::extension<gnubase::plugin::HostParams>(m_host))
				params->requestParamFlush();
		}

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& process) noexcept override
		{
			change(process.eventsIn, process.eventsOut, process.frames / 4);
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params, gnubase::plugin::AudioPorts>(this, id);
		}

		uint32_t audioPortCount(bool input) const override { return input ? 0 : 1; }
		bool audioPortInfo(bool /*input*/, uint32_t index, gnubase::plugin::AudioPortInfo& info) const override
		{
			info = gnubase::plugin::AudioPortInfo{};
			info.name = "Out";
			info.channelCount = 2;
			info.layout = gnubase::plugin::ChannelLayout::Stereo;
			info.flags = gnubase::plugin::AudioPortInfo::Main;
			return index == 0;
		}

		uint32_t paramCount() const override { return count.load(); }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			info = gnubase::plugin::ParamInfo{};
			info.id = index + 1;
			info.name = index == 0 ? "First" : "Second";
			info.flags = gnubase::plugin::ParamInfo::Automatable;
			info.minimum = -24.0;
			info.maximum = 24.0;
			info.defaultValue = defaultValue.load();
			return index < 2;
		}
		bool paramValue(uint32_t param, double& result) const override
		{
			result = value(param);
			if (afterRead)
				afterRead();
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
		void flushParams(const gnubase::plugin::EventList& in, gnubase::plugin::EventList& out) noexcept override
		{
			change(in, out, 0);
		}

		std::atomic<uint32_t> count{2};  // the parameters it lists
		std::function<void()> afterRead; // runs once a value was read, before the slot takes it

	private:
		void change(const gnubase::plugin::EventList& in, gnubase::plugin::EventList& out, uint32_t offset) noexcept
		{
			for (const gnubase::plugin::Event& event : in)
				if (event.type == gnubase::plugin::EventType::ParamValue && event.param >= 1 && event.param <= 2)
					m_values[event.param - 1].store(event.value);
			const uint32_t turned = m_turned.exchange(0);
			if (turned == 0)
				return;
			m_values[turned - 1].store(m_turnedValue.load());
			using Type = gnubase::plugin::EventType;
			for (const Type type : {Type::ParamGestureBegin, Type::ParamValue, Type::ParamGestureEnd})
			{
				gnubase::plugin::Event event;
				event.type = type;
				event.param = turned;
				event.offset = type == Type::ParamGestureEnd ? 2 * offset : offset;
				event.value = m_values[turned - 1].load();
				out.push(event);
			}
		}

		gnubase::plugin::Host& m_host;
		gnubase::plugin::Descriptor m_descriptor;
		std::array<std::atomic<double>, 2> m_values{g_firstValue, g_secondValue};
		std::atomic<uint32_t> m_turned{0};
		std::atomic<double> m_turnedValue{0.0};
	};

	// An audio track with the plugin as an effect, or an instrument track that hosts it.
	struct KnobSession
	{
		gnubase::test::TempDir dir;
		Engine engine{gnubase::audio::makeBackends(), dir.path() / "settings"};
		Client client{engine};
		std::shared_ptr<std::atomic<KnobPlugin*>> made = std::make_shared<std::atomic<KnobPlugin*>>(nullptr);
		bool instrument;
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId slot = 0; // a hosted instrument's is its channel's id

		explicit KnobSession(bool asInstrument) : instrument(asInstrument)
		{
			engine.setRenderPluginFactory(
				[made = made](const std::string& /*plugin*/, uint32_t /*channels*/, gnubase::plugin::Host& host)
				{
					auto plugin = std::make_unique<KnobPlugin>(host);
					made->store(plugin.get());
					return std::unique_ptr<gnubase::plugin::Plugin>(plugin.release());
				});
			gnubase::plugin::Descriptor descriptor;
			descriptor.id = "test:knob";
			descriptor.format = "test";
			descriptor.formatId = "org.gnubase.test.knob";
			descriptor.name = "GNUbase Test Knob";
			descriptor.vendor = "GNUbase";
			descriptor.features = {instrument ? "instrument" : "audio-effect"};
			engine.pluginManager().noteLoaded({"test:knob", "", "GNUbase"}, descriptor);
			run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
			const Json added =
				run(client, "track.add", {{"type", instrument ? "instrument" : "audio"}, {"timeBase", "linear"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			if (instrument)
				run(client, "channel.set", {{"channel", channel}, {"instrument", "test:knob"}});
			slot = instrument ? channel : insert(client, channel, "test:knob").get<ObjectId>();
			settle();
			REQUIRE(until([&] { return !parameterOf(client, channel, "First").is_null(); }));
		}

		// Until the plugin is made, activated or deactivated, and has what the commands set.
		void settle()
		{
			for (int i = 0; i < 2; ++i)
			{
				run(client, "audio.updatePlugins");
				engine.pluginHosts().run([] {}).get();
			}
			run(client, "audio.updatePlugins");
			run(client, "audio.render", {{"frames", 100}});
		}

		Json target(uint32_t parameter) const
		{
			if (instrument)
				return {{"type", "instrument"}, {"parameter", parameter}};
			return {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}};
		}

		void set(uint32_t parameter, double value)
		{
			run(client, "parameter.set", {{"channel", channel}, {"target", target(parameter)}, {"value", value}});
			settle();
		}

		void turn(uint32_t parameter, double value)
		{
			made->load()->turn(parameter, value);
			REQUIRE(until(
				[&]
				{
					settle();
					return document(parameter) == value;
				}));
		}

		void history(const char* command)
		{
			run(client, command);
			settle();
		}

		double document(uint32_t parameter)
		{
			return run(client, "parameter.get", {{"channel", channel}, {"target", target(parameter)}})
				.at("parameter")
				.at("value")
				.get<double>();
		}

		// Checks what parameter.get says and what the running plugin has.
		void plays(double first, double second)
		{
			CHECK(document(KnobPlugin::g_first) == first);
			CHECK(made->load()->value(KnobPlugin::g_first) == first);
			CHECK(document(KnobPlugin::g_second) == second);
			CHECK(made->load()->value(KnobPlugin::g_second) == second);
		}
	};
}

TEST_CASE("undoing and redoing parameter.set gives a hosted plugin the value from before", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	const bool active = GENERATE(true, false);
	if (instrument && !active)
		return; // an instrument has no switch
	CAPTURE(instrument, active);
	KnobSession session(instrument);
	constexpr uint32_t first = KnobPlugin::g_first;
	constexpr uint32_t second = KnobPlugin::g_second;
	constexpr double own = KnobPlugin::g_firstValue; // the plugin's own value, not its default
	if (!active)
	{
		run(session.client, "plugin.set", {{"slot", session.slot}, {"active", false}});
		// Values set while it is still being switched off reach the plugin only once it is.
		REQUIRE(until(
			[&]
			{
				session.settle();
				return run(session.client, "plugin.get", {{"slot", session.slot}}).at("slot").at("status") ==
					"inactive";
			}));
	}

	session.set(first, 3.0);
	session.plays(3.0, KnobPlugin::g_secondValue);
	session.history("history.undo");
	session.plays(own, KnobPlugin::g_secondValue);
	session.history("history.redo");
	session.plays(3.0, KnobPlugin::g_secondValue);

	// Another parameter that the plugin changed itself meanwhile stays, whether a value was set for it or not.
	session.set(second, 1.0);
	session.turn(first, 12.0);
	session.history("history.undo");
	session.plays(12.0, KnobPlugin::g_secondValue);
	session.history("history.redo");
	session.plays(12.0, 1.0);

	// The value before is the one the plugin turned to, not the one set before that, also if it is set again.
	session.set(first, 3.0);
	session.plays(3.0, 1.0);
	session.history("history.undo");
	session.plays(12.0, 1.0);
	session.set(first, 5.0);
	session.plays(5.0, 1.0);
	session.history("history.undo");
	session.plays(12.0, 1.0);
	run(session.client, "history.undo", {{"steps", 2}});
	session.settle();
	session.plays(own, KnobPlugin::g_secondValue);
}

TEST_CASE("a gesture in a hosted instrument's editor writes its track's automation", "[integration]")
{
	KnobSession session(true);
	Client& client = session.client;
	const Json target = session.target(KnobPlugin::g_first);
	const ObjectId lane =
		run(client, "automationLane.add", {{"track", session.track}, {"target", target}, {"write", true}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(client, "automation.set", {{"writeMode", "touch"}});
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}, {"shape", "step"}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 100}});
	session.made->load()->turn(KnobPlugin::g_first, 9.0);
	run(client, "audio.render", {{"frames", 100}});
	REQUIRE(until(
		[&]
		{
			run(client, "transport.get"); // which runs after the changes that were posted
			const Json points = lanePoints(client, session.track, lane);
			const Json* const point = pointAt(points, 125); // a quarter into the second block
			return point != nullptr && point->at("value") == 9.0;
		}));
	CHECK(pointAt(lanePoints(client, session.track, lane), 150) != nullptr); // where the gesture ended
	const Json touched = run(client, "automation.touched").at("touched");
	REQUIRE(!touched.empty());
	CHECK(touched.at(0).at("target") == target);
	CHECK(touched.at(0).at("channel") == session.channel);

	// Without a lane that writes, the document only follows the plugin.
	run(client, "transport.stop");
	run(client, "automationLane.set", {{"lane", lane}, {"write", false}});
	const size_t steps = historySteps(client);
	session.turn(KnobPlugin::g_second, 2.0);
	CHECK(historySteps(client) == steps);
}

TEST_CASE("a linked channel's hosted plugin gets a parameter passed on to it, and what undo and redo give it",
	"[integration]")
{
	const bool quickLink = GENERATE(false, true);
	CAPTURE(quickLink);
	KnobSession session(false);
	Client& client = session.client;
	KnobPlugin* const plugin = session.made->load();
	const auto other =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("channel").at("id").get<ObjectId>();
	const auto otherSlot = insert(client, other, "test:knob").get<ObjectId>();
	session.settle();
	REQUIRE(until([&] { return !parameterOf(client, other, "First").is_null(); }));
	KnobPlugin* const linked = session.made->load();
	REQUIRE(linked != plugin);
	if (!quickLink)
		run(client, "linkGroup.add", {{"channels", {session.channel, other}}, {"inserts", true}});

	const auto document = [&]
	{
		const Json target = {{"type", "plugin"}, {"slot", otherSlot}, {"parameter", KnobPlugin::g_first}};
		return run(client, "parameter.get", {{"channel", other}, {"target", target}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto turnLinked = [&](double value)
	{
		linked->turn(KnobPlugin::g_first, value);
		REQUIRE(until(
			[&]
			{
				session.settle();
				return document() == value;
			}));
	};
	const auto set = [&](double value)
	{
		Json parameters = {
			{"channel", session.channel}, {"target", session.target(KnobPlugin::g_first)}, {"value", value}};
		if (quickLink)
			parameters["quickLink"] = Json::array({other});
		run(client, "parameter.set", parameters);
		session.settle();
	};
	const auto plays = [&](double own, double linkedValue)
	{
		CHECK(session.document(KnobPlugin::g_first) == own);
		CHECK(plugin->value(KnobPlugin::g_first) == own);
		CHECK(document() == linkedValue);
		CHECK(linked->value(KnobPlugin::g_first) == linkedValue);
	};

	// The value moves by as much, from the one that the linked plugin turned to itself.
	turnLinked(10.0);
	plays(KnobPlugin::g_firstValue, 10.0);
	set(3.0);
	plays(3.0, 7.0);
	session.history("history.undo");
	plays(KnobPlugin::g_firstValue, 10.0);
	session.history("history.redo");
	plays(3.0, 7.0);

	// The same once a value was set for it.
	turnLinked(12.0);
	set(1.0);
	plays(1.0, 10.0);
	session.history("history.undo");
	plays(3.0, 12.0);
}

TEST_CASE("a rescan that changes a parameter's default leaves an inactive plugin the value it has", "[unit]")
{
	TestHost host;
	auto made = std::make_unique<KnobPlugin>(host);
	KnobPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made));
	plugin.defaultValue.store(1.0);
	REQUIRE(slot.refreshParameters(gnubase::plugin::HostParams::All));
	slot.flushParameters();
	CHECK(plugin.value(KnobPlugin::g_first) == KnobPlugin::g_firstValue);
	const std::vector<plugins::PluginParameter> parameters = slot.parameters();
	REQUIRE(parameters.size() == 2);
	CHECK(parameters[0].info.defaultValue == 1.0);
	CHECK(parameters[0].value == KnobPlugin::g_firstValue);
	slot.destroy();
}

TEST_CASE("a rescan tells the value that was set before it read the plugin's", "[unit]")
{
	TestHost host;
	auto made = std::make_unique<KnobPlugin>(host);
	KnobPlugin& plugin = *made;
	plugins::PluginSlot slot(std::move(made));
	const bool sameList = GENERATE(true, false);
	CAPTURE(sameList);
	const auto rescan = [&]
	{
		if (!sameList)
			plugin.count = 3 - plugin.count;
		REQUIRE(slot.refreshParameters(gnubase::plugin::HostParams::All));
		const std::vector<plugins::PluginParameter> parameters = slot.parameters();
		REQUIRE(!parameters.empty());
		CHECK(parameters[0].known);
		return std::pair(parameters[0].set, parameters[0].value);
	};
	CHECK(rescan() == std::pair(std::optional<double>(), KnobPlugin::g_firstValue));
	slot.setParameters({{KnobPlugin::g_first, 3.0}});
	slot.flushParameters();
	CHECK(rescan() == std::pair(std::optional(3.0), 3.0));

	// One set while the values are read, which the plugin has already or gets later.
	const bool delivered = GENERATE(true, false);
	CAPTURE(delivered);
	plugin.afterRead = [&]
	{
		slot.setParameters({{KnobPlugin::g_first, 5.0}});
		if (delivered)
			slot.flushParameters();
	};
	const auto [set, value] = rescan();
	plugin.afterRead = nullptr;
	CHECK(set == 3.0);
	CHECK(value == (delivered ? 3.0 : 5.0));
	slot.destroy();
}

TEST_CASE("a hosted plugin's values rescan follows its own change of a modulated parameter", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	engine.pluginHosts().setLaunchTimeout(std::chrono::seconds(60));
	// A block that a busy host misses would leave its parameter change to the next block, and none may follow here.
	gnubase::plugin::remote::Deadlines deadlines;
	deadlines.realtimeMinimum = deadlines.offline;
	deadlines.realtimeMaximum = deadlines.offline;
	deadlines.query = std::chrono::seconds(10);
	engine.pluginHosts().setDeadlines(deadlines);
	Client client(engine);
	REQUIRE(engine.pluginHosts().load({"test:rescan", "", "GNUbase"}).get() != nullptr);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 128}, {"captureSeconds", 2},
			{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
	const Json slot = insert(client, channel, "test:rescan");
	waitForPlugin(client, slot, "active");
	REQUIRE(until([&] { return !parameterOf(client, channel, "Before").is_null(); }));
	const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", 2}};
	const Json command = {{"type", "plugin"}, {"slot", slot}, {"parameter", 1}};
	const auto choose = [&](double value)
	{
		run(client, "parameter.set", {{"channel", channel}, {"target", command}, {"value", value}});
		run(client, "audio.render", {{"frames", 128}});
	};
	run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.2}});
	const ObjectId modulator =
		run(client, "modulator.add", {{"track", track}, {"type", "macro"}, {"parameters", {{"value", 1.0}}}})
			.at("modulator")
			.at("id")
			.get<ObjectId>();
	run(client, "modulator.connect", {{"modulator", modulator}, {"target", target}, {"depth", 0.5}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 1024}});
	CHECK(std::abs(parameterOf(client, channel, "Before").at("value").get<double>() - 0.2) < 1e-9);

	// A rescan that only reads the moved value leaves the document's own value alone.
	choose(1.0);
	REQUIRE(until([&] { return !parameterOf(client, channel, "After").is_null(); }));
	CHECK(std::abs(parameterOf(client, channel, "After").at("value").get<double>() - 0.2) < 1e-9);

	// The plugin changes the parameter itself and asks for a values rescan: its value becomes the own one.
	choose(2.0);
	REQUIRE(until(
		[&]
		{
			const Json reported = parameterOf(client, channel, "After");
			return !reported.is_null() && std::abs(reported.at("value").get<double>() - 0.75) < 1e-9;
		}));
	CHECK(std::abs(parameterOf(client, channel, "After").at("value").get<double>() - 0.75) < 1e-9);
}

namespace
{
	// An audio effect with two parameters whose values follow the events it gets, whose main-thread read can wait for
	// an audio block, whose block can wait before it takes its events, and that asks for a values rescan when a test
	// wants one.
	// NOLINTNEXTLINE(misc-multiple-inheritance): a plugin implements the API's extensions by inheriting them
	class ModulatedRescanPlugin final : public gnubase::plugin::Plugin,
										public gnubase::plugin::Params,
										public gnubase::plugin::AudioPorts
	{
	public:
		static constexpr uint32_t g_target = 1;
		static constexpr uint32_t g_other = 2;

		explicit ModulatedRescanPlugin(gnubase::plugin::Host& host) : m_host(host)
		{
			m_descriptor.id = "test:modrescan";
			m_descriptor.format = "test";
			m_descriptor.formatId = "org.gnubase.test.modrescan";
			m_descriptor.name = "GNUbase Test Modulated Rescan";
			m_descriptor.vendor = "GNUbase";
			m_descriptor.version = "1";
			m_descriptor.features = {"audio-effect"};
		}

		const gnubase::plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override
		{
			m_hostParams = gnubase::plugin::extension<gnubase::plugin::HostParams>(m_host);
			return true;
		}
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& process) noexcept override
		{
			// The slot has noted the events' values as given, but the plugin hasn't got them yet.
			if (m_hold.load(std::memory_order_acquire) &&
				std::any_of(process.eventsIn.begin(), process.eventsIn.end(),
					[this](const gnubase::plugin::Event& event)
					{
						return event.type == gnubase::plugin::EventType::ParamValue && event.param == g_target &&
							event.value != value();
					}))
			{
				m_held.store(true, std::memory_order_release);
				while (m_hold.load(std::memory_order_acquire))
					std::this_thread::yield();
				m_held.store(false, std::memory_order_release);
			}
			apply(process.eventsIn);
			if (process.audioInputCount > 0 && process.audioOutputCount > 0)
			{
				const gnubase::plugin::AudioBuffer& input = process.audioInputs[0];
				gnubase::plugin::AudioBuffer& output = process.audioOutputs[0];
				output.constantMask = 0;
				for (uint32_t c = 0; c < output.channelCount; ++c)
				{
					float* out = output.channels[c];
					if (c < input.channelCount)
						std::copy(input.channels[c], input.channels[c] + process.frames, out);
					else
						std::fill(out, out + process.frames, 0.0f);
				}
			}
			const bool given = std::any_of(process.eventsIn.begin(), process.eventsIn.end(),
				[](const gnubase::plugin::Event& event) { return event.param == g_target; });
			m_quietBlocks.store(
				given ? 0 : m_quietBlocks.load(std::memory_order_relaxed) + 1, std::memory_order_release);
			m_blocks.fetch_add(1, std::memory_order_release);
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params, gnubase::plugin::AudioPorts>(this, id);
		}
		uint32_t audioPortCount(bool /*input*/) const override { return 1; }
		bool audioPortInfo(bool input, uint32_t index, gnubase::plugin::AudioPortInfo& info) const override
		{
			if (index != 0)
				return false;
			info = {};
			info.id = input ? 1 : 2;
			info.name = input ? "In" : "Out";
			info.channelCount = 2;
			info.layout = gnubase::plugin::ChannelLayout::Stereo;
			info.flags = gnubase::plugin::AudioPortInfo::Main;
			return true;
		}
		uint32_t paramCount() const override { return 2; }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			if (index >= 2)
				return false;
			info = {};
			info.id = index == 0 ? g_target : g_other;
			info.name = index == 0 ? "Target" : "Other";
			info.flags = gnubase::plugin::ParamInfo::Automatable;
			info.minimum = 0.0;
			info.maximum = 1.0;
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			if (param == g_target)
			{
				value = m_values[0].load(std::memory_order_relaxed);
				if (m_waitInRead.exchange(false, std::memory_order_acq_rel))
				{
					// Lets a block run between the read value and the rescan's comparison with what it was given.
					const uint32_t blocks = m_blocks.load(std::memory_order_acquire);
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
					while (m_blocks.load(std::memory_order_acquire) == blocks &&
						std::chrono::steady_clock::now() < deadline)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				return true;
			}
			if (param == g_other)
			{
				value = m_values[1].load(std::memory_order_relaxed);
				return true;
			}
			return false;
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
		void flushParams(const gnubase::plugin::EventList& in, gnubase::plugin::EventList& /*out*/) noexcept override
		{
			apply(in);
		}

		double value() const { return m_values[0].load(std::memory_order_relaxed); }
		uint32_t blocks() const { return m_blocks.load(std::memory_order_acquire); } // processed so far
		// The blocks since the last one that brought the target a value.
		uint32_t quietBlocks() const { return m_quietBlocks.load(std::memory_order_acquire); }
		void turn(double value) { m_values[0].store(value, std::memory_order_relaxed); } // the plugin's own change
		void armWaitInRead() { m_waitInRead.store(true, std::memory_order_release); }
		// Holds the next block that brings the target another value, until releaseBlock.
		void holdBlock() { m_hold.store(true, std::memory_order_release); }
		bool holdsBlock() const { return m_held.load(std::memory_order_acquire); }
		void releaseBlock() { m_hold.store(false, std::memory_order_release); }
		void rescanValues()
		{
			m_values[1].store(0.5, std::memory_order_relaxed);
			m_hostParams->rescanParams(gnubase::plugin::HostParams::Values);
		}

	private:
		void apply(const gnubase::plugin::EventList& events) noexcept
		{
			for (const gnubase::plugin::Event& event : events)
				if (event.type == gnubase::plugin::EventType::ParamValue)
				{
					if (event.param == g_target)
						m_values[0].store(event.value, std::memory_order_relaxed);
					else if (event.param == g_other)
						m_values[1].store(event.value, std::memory_order_relaxed);
				}
		}

		gnubase::plugin::Host& m_host;
		gnubase::plugin::HostParams* m_hostParams = nullptr;
		gnubase::plugin::Descriptor m_descriptor;
		std::array<std::atomic<double>, 2> m_values{0.0, 0.0};
		std::atomic<uint32_t> m_blocks{0};
		std::atomic<uint32_t> m_quietBlocks{0};
		mutable std::atomic<bool> m_waitInRead{false};
		std::atomic<bool> m_hold{false};
		std::atomic<bool> m_held{false};
	};

	// An engine that plays the plugin on an audio track, its Target set to 0.2.
	struct RescanSession
	{
		RescanSession();
		~RescanSession()
		{
			if (plugin != nullptr)
				plugin->releaseBlock(); // for a test that failed while it held one
		}
		RescanSession(const RescanSession&) = delete;
		RescanSession& operator=(const RescanSession&) = delete;

		void modulate(const std::string& type, const Json& parameters = Json::object())
		{
			const Json modulator =
				run(client, "modulator.add", {{"track", track}, {"type", type}, {"parameters", parameters}})
					.at("modulator")
					.at("id");
			run(client, "modulator.connect", {{"modulator", modulator}, {"target", target}, {"depth", 0.5}});
		}

		// The plugin asks for a rescan, and the document takes it.
		void rescan()
		{
			plugin->rescanValues();
			run(client, "transport.get"); // which runs after the rescan that was posted
		}

		double document(const char* parameter)
		{
			return parameterOf(client, channel, parameter).at("value").get<double>();
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		Json target;
		ModulatedRescanPlugin* plugin = nullptr;
	};

	RescanSession::RescanSession()
	{
		auto made = std::make_shared<std::atomic<ModulatedRescanPlugin*>>(nullptr);
		engine.setRenderPluginFactory(
			[made](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
			{
				if (plugin != "test:modrescan")
					return std::unique_ptr<gnubase::plugin::Plugin>();
				auto instance = std::make_unique<ModulatedRescanPlugin>(host);
				made->store(instance.get());
				return std::unique_ptr<gnubase::plugin::Plugin>(instance.release());
			});
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = "test:modrescan";
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test.modrescan";
		descriptor.name = "GNUbase Test Modulated Rescan";
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {"audio-effect"};
		engine.pluginManager().noteLoaded({"test:modrescan", "", "GNUbase"}, descriptor);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 4},
				{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
		const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
		track = added.at("track").at("id").get<ObjectId>();
		channel = added.at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
		const Json slot = insert(client, channel, "test:modrescan");
		waitForPlugin(client, slot, "active");
		REQUIRE(until([&] { return !parameterOf(client, channel, "Target").is_null(); }));
		plugin = made->load();
		REQUIRE(plugin != nullptr);
		target = {{"type", "plugin"}, {"slot", slot}, {"parameter", ModulatedRescanPlugin::g_target}};
		run(client, "audio.start");
		run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.2}});
		REQUIRE(until([&] { return std::abs(plugin->value() - 0.2) < 1e-9; }));
	}
}

TEST_CASE("a values rescan while an LFO moves a parameter keeps the document's own value", "[integration]")
{
	RescanSession session;
	ModulatedRescanPlugin& plugin = *session.plugin;
	session.modulate("lfo");
	run(session.client, "transport.play");
	REQUIRE(until([&] { return std::abs(plugin.value() - 0.2) > 1e-6; }));

	// Several rescans, each with a block running while the plugin's value is read: the moved values are not the
	// plugin's own change.
	for (int i = 0; i < 6; ++i)
	{
		plugin.armWaitInRead();
		session.rescan();
	}
	CHECK(std::abs(session.document("Target") - 0.2) < 1e-9);
	// The rescans reached the document: the unmodulated parameter took the value the plugin reported.
	CHECK(std::abs(session.document("Other") - 0.5) < 1e-9);

	// Each with a block that noted the LFO's next value but hasn't given it to the plugin yet (#3189).
	for (int i = 0; i < 3; ++i)
	{
		plugin.holdBlock();
		REQUIRE(until([&] { return plugin.holdsBlock(); }));
		plugin.rescanValues();
		plugin.releaseBlock();
		run(session.client, "transport.get");
		CHECK(std::abs(session.document("Target") - 0.2) < 1e-9);
	}
}

TEST_CASE("a values rescan takes the plugin's own change of a moved parameter while blocks run", "[integration]")
{
	RescanSession session;
	ModulatedRescanPlugin& plugin = *session.plugin;
	session.modulate("macro", {{"value", 1.0}});
	run(session.client, "transport.play");
	// The signal stands still, so no block takes the plugin's change back.
	REQUIRE(until([&] { return std::abs(plugin.value() - 0.7) < 1e-6 && plugin.quietBlocks() > 20; }));

	plugin.turn(0.4);
	plugin.armWaitInRead(); // a block runs while the values are read
	session.rescan();
	CHECK(std::abs(session.document("Target") - 0.4) < 1e-9);
}

TEST_CASE("a values rescan while automation plays a parameter keeps the document's own value", "[integration]")
{
	RescanSession session;
	Client& client = session.client;
	ModulatedRescanPlugin& plugin = *session.plugin;
	const Json lane =
		run(client, "automationLane.add", {{"track", session.track}, {"target", session.target}}).at("lane").at("id");
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.9}, {"shape", "step"}}}}});
	run(client, "transport.play");
	REQUIRE(until([&] { return std::abs(plugin.value() - 0.9) < 1e-6; }));
	session.rescan();
	CHECK(std::abs(session.document("Target") - 0.2) < 1e-9);
	CHECK(std::abs(session.document("Other") - 0.5) < 1e-9);
}

TEST_CASE("a values rescan takes the plugin's own change of a parameter whose lane doesn't play", "[integration]")
{
	const Json off = GENERATE(Json{{"read", false}}, Json{{"suspendRead", true}});
	CAPTURE(off.dump());
	RescanSession session;
	Client& client = session.client;
	Json parameters = {{"track", session.track}, {"target", session.target}};
	parameters.update(off);
	const Json lane = run(client, "automationLane.add", parameters).at("lane").at("id");
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.9}, {"shape", "step"}}}}});
	ModulatedRescanPlugin& plugin = *session.plugin;
	// Whole blocks after the commands so far, which may send the value set again.
	const auto playBlocks = [&]
	{
		run(client, "transport.get");
		const uint32_t blocks = plugin.blocks();
		return until([&] { return plugin.blocks() > blocks + 2; });
	};
	REQUIRE(playBlocks());
	// Twice, as the graph made for the first rescan may send the value set once more before its automation comes. The
	// blocks after the second forget what the slot gave the plugin.
	for (const double value : {0.3, 0.4})
	{
		plugin.turn(value);
		session.rescan();
		REQUIRE(std::abs(session.document("Target") - value) < 1e-9);
		REQUIRE(playBlocks());
	}

	// Its knob is turned, and then a preset of its own takes it back to the value that the slot read last: the rescan
	// doesn't mark that as changed.
	run(client, "automation.pluginChanges",
		{{"slot", session.target.at("slot")}, {"parameter", ModulatedRescanPlugin::g_target},
			{"changes", {{{"kind", "value"}, {"value", 0.7}, {"position", 0}, {"record", false}}}}});
	REQUIRE(std::abs(session.document("Target") - 0.7) < 1e-9);
	session.rescan();
	CHECK(std::abs(session.document("Target") - 0.4) < 1e-9);
}
