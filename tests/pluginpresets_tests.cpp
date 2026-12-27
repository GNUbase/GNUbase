// SPDX-License-Identifier: GPL-3.0-or-later
// Plugin presets (#72): plugin.presets, plugin.savePreset, plugin.loadPreset and plugin.removePreset keep GNUbase
// user presets as the format's own state files in the settings folder, and loading one applies its state to the slot.
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "plugin/events.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/hostconnection.h"
#include "plugin/remote/protocol.h"
#include "plugin/remote/proxy.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	Json slotOf(const Json& project, ObjectId slot)
	{
		for (const Json& each : project.at("slots"))
			if (each.at("id") == slot)
				return each;
		return {};
	}

	Json scanAndWait(Client& client, const std::string& path)
	{
		const Json started = run(client, "plugins.scan", {{"paths", Json::array({path})}, {"timeout", 30000}});
		CHECK(started.at("started") == true);
		const std::optional<Json> scanned = gnubase::test::waitForEvent(client, "plugins.scanned");
		INFO("plugins.scanned did not arrive");
		REQUIRE(scanned.has_value());
		return scanned.value_or(Json::object());
	}

	void writeFile(const std::filesystem::path& path, const std::string& content)
	{
		std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
	}

	Json pluginTarget(ObjectId slot, uint32_t parameter)
	{
		return {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}};
	}

	struct PresetControl
	{
		std::atomic<int> presetsCalls{0};
		std::atomic<bool> ownChange{false};
		std::atomic<double> ownValue{0.0};
		std::atomic<bool> blockPresets{false};
		std::atomic<bool> blockLoad{false};
		std::atomic<bool> blockSave{false};
		std::atomic<double> liveValue{0.0};
		std::atomic<double> savedValue{0.0};
		std::mutex mutex;
		std::condition_variable changed;
		bool presetsEntered = false;
		bool releasePresets = false;
		bool loadEntered = false;
		bool releaseLoad = false;
		bool saveEntered = false;
		bool releaseSave = false;
	};

	bool waitFor(const std::shared_ptr<PresetControl>& control, bool PresetControl::* flag,
		std::chrono::milliseconds timeout = std::chrono::seconds(30))
	{
		std::unique_lock lock(control->mutex);
		return control->changed.wait_for(lock, timeout, [&] { return (*control).*flag; });
	}

	// A minimal plugin with one Gain parameter, state and three presets, so that tests can count and hold preset
	// discovery and state loading.
	class PresetPlugin final : public gnubase::plugin::Plugin,
							   public gnubase::plugin::Params,
							   public gnubase::plugin::State,
							   public gnubase::plugin::Presets
	{
	public:
		explicit PresetPlugin(std::shared_ptr<PresetControl> control, std::string id = "builtin:eq")
			: m_control(std::move(control))
		{
			m_descriptor.id = std::move(id);
			const size_t colon = m_descriptor.id.find(':');
			m_descriptor.format = colon == std::string::npos ? "builtin" : m_descriptor.id.substr(0, colon);
			m_descriptor.name = "Preset Test";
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
			double value = m_value.load(std::memory_order_relaxed);
			for (const gnubase::plugin::Event& event : process.eventsIn)
				if (event.type == gnubase::plugin::EventType::ParamValue && event.param == 0)
					value = event.value;
			if (m_control->ownChange.exchange(false, std::memory_order_acq_rel))
			{
				// The plugin's own editor changed the value and reports it, as a knob does.
				value = m_control->ownValue.load(std::memory_order_relaxed);
				gnubase::plugin::Event event;
				event.type = gnubase::plugin::EventType::ParamValue;
				event.param = 0;
				event.offset = 0;
				event.value = value;
				static_cast<void>(process.eventsOut.push(event));
			}
			m_value.store(value, std::memory_order_relaxed);
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params, gnubase::plugin::State, gnubase::plugin::Presets>(
				this, id);
		}

		// Params
		uint32_t paramCount() const override { return 1; }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			if (index != 0)
				return false;
			info = {};
			info.id = 0;
			info.name = "Gain";
			info.flags = gnubase::plugin::ParamInfo::Automatable;
			info.minimum = -24.0;
			info.maximum = 24.0;
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			if (param != 0)
				return false;
			value = m_value.load(std::memory_order_relaxed);
			return true;
		}
		bool paramValueToText(uint32_t param, double value, std::string& text) const override
		{
			if (param != 0)
				return false;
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

		// State
		bool saveState(std::vector<uint8_t>& data, gnubase::plugin::StateContext /*context*/) override
		{
			const double value = m_value.load(std::memory_order_relaxed);
			data.resize(sizeof(value));
			std::memcpy(data.data(), &value, sizeof(value));
			return true;
		}
		bool loadState(const uint8_t* data, size_t size, gnubase::plugin::StateContext /*context*/) override
		{
			if (size != sizeof(double))
				return false;
			if (m_control->blockLoad.load(std::memory_order_relaxed))
			{
				std::unique_lock lock(m_control->mutex);
				m_control->loadEntered = true;
				m_control->changed.notify_all();
				m_control->changed.wait(lock, [&] { return m_control->releaseLoad; });
			}
			double value = 0.0;
			std::memcpy(&value, data, sizeof(value));
			m_value.store(value, std::memory_order_relaxed);
			return true;
		}

		// Presets
		std::vector<gnubase::plugin::PresetInfo> presets() override
		{
			m_control->presetsCalls.fetch_add(1, std::memory_order_relaxed);
			if (m_control->blockPresets.load(std::memory_order_relaxed))
			{
				std::unique_lock lock(m_control->mutex);
				m_control->presetsEntered = true;
				m_control->changed.notify_all();
				m_control->changed.wait(lock, [&] { return m_control->releasePresets; });
			}
			std::vector<gnubase::plugin::PresetInfo> list;
			for (const auto& [name, key, category] : {std::tuple{"Bright", "bright", "Test"},
					 std::tuple{"Loud", "loud", "Test"}, std::tuple{"Quiet", "quiet", "Test"}})
			{
				gnubase::plugin::PresetInfo info;
				info.name = name;
				info.key = key;
				info.category = category;
				info.flags = gnubase::plugin::PresetInfo::Factory;
				list.push_back(std::move(info));
			}
			return list;
		}
		bool loadPreset(const gnubase::plugin::PresetInfo& preset) override
		{
			if (preset.key == "bright")
				m_value.store(6.0, std::memory_order_relaxed);
			else if (preset.key == "loud")
				m_value.store(12.0, std::memory_order_relaxed);
			else if (preset.key == "quiet")
				m_value.store(-12.0, std::memory_order_relaxed);
			else
				return false;
			return true;
		}

	private:
		gnubase::plugin::Descriptor m_descriptor;
		std::shared_ptr<PresetControl> m_control;
		std::atomic<double> m_value{0.0};
	};

	// A live audio effect with one Gain parameter that records what it saves and can hold saveState while tests let
	// blocks and automation run.
	// NOLINTNEXTLINE(misc-multiple-inheritance): a plugin implements the API's extensions by inheriting them
	class LivePlugin final : public gnubase::plugin::Plugin,
							 public gnubase::plugin::Params,
							 public gnubase::plugin::AudioPorts,
							 public gnubase::plugin::State
	{
	public:
		static constexpr uint32_t g_gain = 1;

		explicit LivePlugin(std::shared_ptr<PresetControl> control) : m_control(std::move(control))
		{
			m_descriptor.id = "test:live";
			m_descriptor.format = "test";
			m_descriptor.formatId = "org.gnubase.test.live";
			m_descriptor.name = "GNUbase Test Live";
			m_descriptor.vendor = "GNUbase";
			m_descriptor.version = "1";
			m_descriptor.features = {"audio-effect"};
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
			double value = m_value.load(std::memory_order_relaxed);
			for (const gnubase::plugin::Event& event : process.eventsIn)
				if (event.type == gnubase::plugin::EventType::ParamValue && event.param == g_gain)
					value = event.value;
			store(value);
			for (uint32_t port = 0; port < process.audioOutputCount; ++port)
			{
				gnubase::plugin::AudioBuffer& output = process.audioOutputs[port];
				output.constantMask = 0;
				const gnubase::plugin::AudioBuffer* input =
					port < process.audioInputCount ? &process.audioInputs[port] : nullptr;
				for (uint32_t c = 0; c < output.channelCount; ++c)
				{
					float* samples = output.channels[c];
					if (input != nullptr && c < input->channelCount)
						std::copy(input->channels[c], input->channels[c] + process.frames, samples);
					else
						std::fill(samples, samples + process.frames, 0.0f);
				}
			}
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return gnubase::plugin::provide<gnubase::plugin::Params, gnubase::plugin::AudioPorts,
				gnubase::plugin::State>(this, id);
		}

		// Params
		uint32_t paramCount() const override { return 1; }
		bool paramInfo(uint32_t index, gnubase::plugin::ParamInfo& info) const override
		{
			if (index != 0)
				return false;
			info = {};
			info.id = g_gain;
			info.name = "Gain";
			info.flags = gnubase::plugin::ParamInfo::Automatable;
			info.minimum = -60.0;
			info.maximum = 12.0;
			info.unit = "dB";
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			if (param != g_gain)
				return false;
			value = m_value.load(std::memory_order_relaxed);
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
		void flushParams(const gnubase::plugin::EventList& in, gnubase::plugin::EventList& /*out*/) noexcept override
		{
			double value = m_value.load(std::memory_order_relaxed);
			for (const gnubase::plugin::Event& event : in)
				if (event.type == gnubase::plugin::EventType::ParamValue && event.param == g_gain)
					value = event.value;
			store(value);
		}

		// AudioPorts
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

		// State
		bool saveState(std::vector<uint8_t>& data, gnubase::plugin::StateContext /*context*/) override
		{
			const double value = m_value.load(std::memory_order_relaxed);
			m_control->savedValue.store(value, std::memory_order_relaxed);
			if (m_control->blockSave.load(std::memory_order_relaxed))
			{
				std::unique_lock lock(m_control->mutex);
				m_control->saveEntered = true;
				m_control->changed.notify_all();
				m_control->changed.wait(lock, [this] { return m_control->releaseSave; });
			}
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
			store(value);
			return true;
		}

	private:
		void store(double value)
		{
			m_value.store(value, std::memory_order_relaxed);
			m_control->liveValue.store(value, std::memory_order_relaxed);
		}

		gnubase::plugin::Descriptor m_descriptor;
		std::shared_ptr<PresetControl> m_control;
		std::atomic<double> m_value{0.0};
	};

	Json presetsReady(Client& client, ObjectId slot, const std::string& plugin)
	{
		for (;;)
		{
			Json listed = run(client, "plugin.presets", {{"slot", slot}});
			if (!listed.at("pending").get<bool>())
				return listed;
			const auto changed = gnubase::test::waitForEvent(client, "plugin.presetsChanged",
				[&plugin](const Json& data) { return data.value("plugin", std::string()) == plugin; });
			INFO("no plugin.presetsChanged for " << plugin);
			REQUIRE(changed.has_value());
		}
	}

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
}

TEST_CASE("plugin presets are saved as state files in the settings folder and loaded back", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}}).at("slot");
	const ObjectId slotId = slot.at("id").get<ObjectId>();
	gnubase::test::waitForPlugin(client, slotId);

	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}, {"value", -6.0}});
	run(client, "audio.render", {{"frames", 64}});
	const Json saved = run(client, "plugin.savePreset", {{"slot", slotId}, {"name", "Warm"}});
	const auto savedChanged = gnubase::test::waitForEvent(client, "plugin.presetsChanged", [slotId](const Json& data)
		{ return data.contains("slot") && data.at("slot") == slotId && data.value("name", std::string()) == "Warm"; });
	CHECK(savedChanged.has_value());
	const Json savedJob = gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>());
	REQUIRE(savedJob.at("state") == "done");
	const std::string file = savedJob.at("result").at("file").get<std::string>();
	CHECK((std::filesystem::path(file).extension() == ".state"));
	CHECK(std::filesystem::is_regular_file(file));

	const Json listed = presetsReady(client, slotId, "builtin:eq").at("presets");
	const auto warm =
		std::find_if(listed.begin(), listed.end(), [](const Json& each) { return each.at("name") == "Warm"; });
	REQUIRE(warm != listed.end());
	CHECK(warm->at("source") == "user");
	CHECK(warm->at("user") == true);
	CHECK(warm->at("location") == file);

	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}, {"value", 3.0}});
	run(client, "audio.render", {{"frames", 64}});
	const Json loaded = run(client, "plugin.loadPreset", {{"slot", slotId}, {"name", "Warm"}, {"source", "user"}});
	const Json loadedJob = gnubase::test::waitForJob(client, loaded.at("job").at("id").get<uint64_t>());
	REQUIRE(loadedJob.at("state") == "done");
	CHECK(loadedJob.at("result").at("slot").at("id") == slotId);
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}})
			  .at("parameter")
			  .at("value") == -6.0);

	run(client, "history.undo");
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}})
			  .at("parameter")
			  .at("value") == 3.0);
	run(client, "history.redo");
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}})
			  .at("parameter")
			  .at("value") == -6.0);

	const Result missing =
		client.call("plugin.loadPreset", {{"slot", slotId}, {"name", "Missing"}, {"source", "user"}});
	REQUIRE(missing.ok());
	const Json failedJob = gnubase::test::waitForJob(client, missing.value.at("job").at("id").get<uint64_t>());
	CHECK(failedJob.at("state") == "failed");
	CHECK_THAT(failedJob.at("error").get<std::string>(), ContainsSubstring("no plugin preset"));

	run(client, "plugin.removePreset", {{"slot", slotId}, {"name", "Warm"}});
	CHECK(!std::filesystem::exists(file));
	const Json after = presetsReady(client, slotId, "builtin:eq").at("presets");
	CHECK(std::none_of(after.begin(), after.end(), [](const Json& each) { return each.at("name") == "Warm"; }));

	const Result badName = client.call("plugin.savePreset", {{"slot", slotId}, {"name", "bad/name"}});
	CHECK(!badName.ok());
	const Result noPreset = client.call("plugin.removePreset", {{"slot", slotId}, {"name", "Warm"}});
	CHECK(!noPreset.ok());
}

TEST_CASE("plugin user presets keep the attributes they were saved with", "[integration]")
{
	const gnubase::test::TempDir dir;
	const Json attributes = {
		{"category", "Channel Strip"}, {"style", "Clean"}, {"author", "Me & <you>"}, {"comment", "Bright"}};
	const auto savePreset = [](Client& client, ObjectId slot, const std::string& name, const Json& attributes)
	{
		Json parameters = {{"slot", slot}, {"name", name}};
		if (!attributes.is_null())
			parameters["attributes"] = attributes;
		const Json started = run(client, "plugin.savePreset", parameters);
		const auto changed = gnubase::test::waitForEvent(client, "plugin.presetsChanged",
			[slot, &name](const Json& data)
			{ return data.contains("slot") && data.at("slot") == slot && data.value("name", std::string()) == name; });
		CHECK(changed.has_value());
		const Json finished = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		REQUIRE(finished.at("state") == "done");
	};
	const auto attributesOf = [](Client& client, ObjectId slot, const std::string& name)
	{
		Json found;
		const Json listed = run(client, "plugin.presets", {{"slot", slot}});
		for (const Json& preset : listed.at("presets"))
			if (preset.at("source") == "user" && preset.at("name") == name)
				found = preset.at("attributes");
		return found;
	};
	ObjectId slotId = 0;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
		Client client(engine);
		run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
		const Json added = run(client, "track.add", {{"type", "audio"}});
		const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
		slotId = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}})
					 .at("slot")
					 .at("id")
					 .get<ObjectId>();
		gnubase::test::waitForPlugin(client, slotId);
		savePreset(client, slotId, "Warm", attributes);
		CHECK(attributesOf(client, slotId, "Warm") == attributes);
		savePreset(client, slotId, "Plain", Json());
		CHECK(attributesOf(client, slotId, "Plain") == Json::object());
		// Empty values are left out; an attribute the presets don't have, or a value that isn't text, is refused.
		savePreset(client, slotId, "Plain", {{"category", "Pad"}, {"style", ""}});
		CHECK(attributesOf(client, slotId, "Plain") == Json{{"category", "Pad"}});
		const Result colour = client.call(
			"plugin.savePreset", {{"slot", slotId}, {"name", "Plain"}, {"attributes", {{"colour", "Red"}}}});
		CHECK(!colour.ok());
		const Result rating =
			client.call("plugin.savePreset", {{"slot", slotId}, {"name", "Plain"}, {"attributes", {{"rating", 3}}}});
		CHECK(!rating.ok());
		CHECK(attributesOf(client, slotId, "Plain") == Json{{"category", "Pad"}});
		// Saving again replaces the attributes.
		savePreset(client, slotId, "Plain", Json());
		CHECK(attributesOf(client, slotId, "Plain") == Json::object());
	}
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
		Client client(engine);
		run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
		const Json added = run(client, "track.add", {{"type", "audio"}});
		const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
		slotId = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}})
					 .at("slot")
					 .at("id")
					 .get<ObjectId>();
		gnubase::test::waitForPlugin(client, slotId);
		CHECK(attributesOf(client, slotId, "Warm") == attributes);
		// Removing a preset drops its attributes, so saving another one of that name starts without them.
		run(client, "plugin.removePreset", {{"slot", slotId}, {"name", "Warm"}});
		savePreset(client, slotId, "Warm", Json());
		CHECK(attributesOf(client, slotId, "Warm") == Json::object());
	}
}

TEST_CASE("plugin preset discovery is cached by the plugin file's modification time and size", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "one");
	const std::string path = file.string();

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	scanAndWait(client, path);
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}});
	const std::string project = (dir.path() / "presets.dawproject").u8string();
	run(client, "project.save", {{"path", project}});
	std::map<std::string, std::string> entries = gnubase::test::readZip(project);
	Json saved = Json::parse(entries.at("gnubase.json"));
	Json& slots = saved.at("project").at("slots");
	REQUIRE(slots.size() == 1);
	slots[0]["plugin"] = "test:gain";
	slots[0].erase("parameters");
	entries["gnubase.json"] = saved.dump();
	gnubase::test::writeZip(project, entries);
	run(client, "project.new");
	run(client, "project.load", {{"path", project}});
	const ObjectId slotId = run(client, "project.get").at("slots").at(0).at("id").get<ObjectId>();

	REQUIRE(presetsReady(client, slotId, "test:gain").at("pending") == false);
	CHECK(control->presetsCalls.load() == 1);

	// The same modification time and size are unchanged, so even other contents reuse the cached list.
	const std::filesystem::file_time_type written = std::filesystem::last_write_time(file);
	writeFile(file, "two");
	std::filesystem::last_write_time(file, written);
	scanAndWait(client, path);
	const Json unchanged = run(client, "plugin.presets", {{"slot", slotId}});
	CHECK(unchanged.at("pending") == false);
	CHECK(control->presetsCalls.load() == 1);

	// Another size invalidates the cache, so discovery runs again.
	writeFile(file, "three");
	scanAndWait(client, path);
	REQUIRE(presetsReady(client, slotId, "test:gain").at("pending") == false);
	CHECK(control->presetsCalls.load() == 2);

	// Another modification time with the same size invalidates it too.
	std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(2));
	scanAndWait(client, path);
	REQUIRE(presetsReady(client, slotId, "test:gain").at("pending") == false);
	CHECK(control->presetsCalls.load() == 3);
}

TEST_CASE("plugin preset discovery runs once per plugin for many instances, in the background", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& /*plugin*/, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	std::vector<ObjectId> slots;
	ObjectId channel = 0;
	for (int track = 0; track < 2; ++track)
	{
		const Json added = run(client, "track.add", {{"type", "audio"}});
		const ObjectId trackChannel = added.at("channel").at("id").get<ObjectId>();
		if (track == 0)
			channel = trackChannel;
		for (int i = 0; i < 10; ++i)
			slots.push_back(run(client, "plugin.insert", {{"channel", trackChannel}, {"plugin", "builtin:eq"}})
					.at("slot")
					.at("id")
					.get<ObjectId>());
	}
	const ObjectId firstSlot = slots.front();
	const ObjectId lastSlot = slots.back();
	gnubase::test::waitForPlugin(client, lastSlot);
	CHECK(control->presetsCalls.load() == 0);

	// Loading and saving a user preset does not discover the plugin's presets either.
	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(firstSlot, 0)}, {"value", -3.0}});
	run(client, "audio.render", {{"frames", 64}});
	const Json saved = run(client, "plugin.savePreset", {{"slot", firstSlot}, {"name", "Before"}});
	REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const Json loaded = run(client, "plugin.loadPreset", {{"slot", firstSlot}, {"name", "Before"}, {"source", "user"}});
	REQUIRE(gnubase::test::waitForJob(client, loaded.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(control->presetsCalls.load() == 0);

	control->blockPresets.store(true);
	const Json pending = run(client, "plugin.presets", {{"slot", firstSlot}});
	CHECK(pending.at("pending") == true);
	REQUIRE(pending.at("presets").size() == 1);
	CHECK(pending.at("presets").at(0).at("source") == "user");
	REQUIRE(waitFor(control, &PresetControl::presetsEntered));
	const Json alsoPending = run(client, "plugin.presets", {{"slot", lastSlot}});
	CHECK(alsoPending.at("pending") == true);
	{
		const std::scoped_lock lock(control->mutex);
		control->releasePresets = true;
	}
	control->changed.notify_all();
	const auto changed = gnubase::test::waitForEvent(client, "plugin.presetsChanged",
		[](const Json& data) { return data.value("plugin", std::string()) == "builtin:eq"; });
	const Json discoveryEvent = changed.value_or(Json());
	REQUIRE(discoveryEvent.is_object());
	CHECK(discoveryEvent.at("plugin") == "builtin:eq");
	const Json ready = run(client, "plugin.presets", {{"slot", firstSlot}});
	CHECK(ready.at("pending") == false);
	REQUIRE(ready.at("presets").size() == 4);
	CHECK(ready.at("presets").at(0).at("name") == "Bright");
	CHECK(ready.at("presets").at(0).at("key") == "bright");
	CHECK(ready.at("presets").at(0).at("category") == "Test");
	CHECK(ready.at("presets").at(0).at("source") == "plugin");
	CHECK(ready.at("presets").at(0).at("factory") == true);
	CHECK(control->presetsCalls.load() == 1);
}

TEST_CASE("a preset load is dropped when the slot's plugin instance changed meanwhile", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& /*plugin*/, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const ObjectId slotId = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}})
								.at("slot")
								.at("id")
								.get<ObjectId>();
	gnubase::test::waitForPlugin(client, slotId);

	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}, {"value", -6.0}});
	run(client, "audio.render", {{"frames", 64}});
	const Json saved = run(client, "plugin.savePreset", {{"slot", slotId}, {"name", "Warm"}});
	REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}, {"value", 3.0}});
	run(client, "audio.render", {{"frames", 64}});

	control->blockLoad.store(true);
	const Json loading = run(client, "plugin.loadPreset", {{"slot", slotId}, {"name", "Warm"}, {"source", "user"}});
	const uint64_t job = loading.at("job").at("id").get<uint64_t>();
	REQUIRE(waitFor(control, &PresetControl::loadEntered));
	run(client, "plugin.remove", {{"slot", slotId}});
	run(client, "history.undo");
	{
		const std::scoped_lock lock(control->mutex);
		control->releaseLoad = true;
	}
	control->changed.notify_all();
	const Json finished = gnubase::test::waitForJob(client, job);
	CHECK(finished.at("state") == "failed");
	gnubase::test::waitForPlugin(client, slotId);
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}})
			  .at("parameter")
			  .at("value") == 3.0);
}

TEST_CASE(
	"plugin.stepPreset loads the next and previous preset in the order plugin.presets lists and wraps", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "plugin");
	scanAndWait(client, file.string());
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const ObjectId slotId = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:gain"}})
								.at("slot")
								.at("id")
								.get<ObjectId>();
	gnubase::test::waitForPlugin(client, slotId);

	const Json factory = presetsReady(client, slotId, "test:gain").at("presets");
	REQUIRE(factory.size() == 3);
	CHECK(factory.at(0).at("name") == "Bright");
	CHECK(factory.at(1).at("name") == "Loud");
	CHECK(factory.at(2).at("name") == "Quiet");
	const auto value = [&client, channel, slotId]
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto step = [&client, slotId](int64_t direction)
	{
		const Json started = run(client, "plugin.stepPreset", {{"slot", slotId}, {"direction", direction}});
		const Json finished = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("slot").at("id") == slotId);
	};

	const auto current = [&client, slotId]
	{
		std::vector<std::string> names;
		const Json listed = run(client, "plugin.presets", {{"slot", slotId}});
		for (const Json& preset : listed.at("presets"))
			if (preset.at("current") == true)
				names.push_back(preset.at("name").get<std::string>());
		return names;
	};
	CHECK(current().empty());

	const int position = run(client, "history.get").at("position").get<int>();
	step(1);
	CHECK(value() == 6.0);
	CHECK(current() == std::vector<std::string>{"Bright"});
	step(1);
	CHECK(value() == 12.0);
	step(1);
	CHECK(value() == -12.0);
	step(1);
	CHECK(value() == 6.0); // wraps to the first
	const Json bright = slotOf(run(client, "project.get"), slotId);
	step(-1);
	CHECK(value() == -12.0); // wraps to the last
	CHECK(run(client, "history.get").at("position").get<int>() == position + 5);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Load plugin preset");
	run(client, "history.undo");
	CHECK(run(client, "history.get").at("position").get<int>() == position + 4);
	CHECK(slotOf(run(client, "project.get"), slotId).at("state") == bright.at("state"));
	run(client, "history.redo");
	CHECK(run(client, "history.get").at("position").get<int>() == position + 5);
	CHECK(value() == -12.0);

	// Loading a preset by name makes it the current one, so a step goes on from there.
	const Json loaded = run(client, "plugin.loadPreset", {{"slot", slotId}, {"name", "Loud"}, {"source", "plugin"}});
	REQUIRE(gnubase::test::waitForJob(client, loaded.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(value() == 12.0);
	step(1);
	CHECK(value() == -12.0);

	// What identifies a preset is its source, location and key: another name or no category changes nothing.
	const auto loadByKey = [&client, slotId, &value](const char* key, double expected)
	{
		const Json started = run(client, "plugin.loadPreset", {{"slot", slotId}, {"name", "Elsewhere"}, {"key", key}});
		REQUIRE(gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>()).at("state") == "done");
		CHECK(value() == expected);
	};
	loadByKey("loud", 12.0);
	step(1);
	CHECK(value() == -12.0); // Quiet follows Loud
	loadByKey("loud", 12.0);
	step(-1);
	CHECK(value() == 6.0); // Bright precedes Loud
	step(1);
	step(1);
	CHECK(value() == -12.0);

	// User presets follow the plugin's own in plugin.presets' order.
	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}, {"value", -6.0}});
	run(client, "audio.render", {{"frames", 64}});
	const Json saved = run(client, "plugin.savePreset", {{"slot", slotId}, {"name", "Warm"}});
	REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
	REQUIRE(presetsReady(client, slotId, "test:gain").at("presets").size() == 4);
	step(1);
	CHECK(value() == -6.0); // the user preset after Quiet
	CHECK(current() == std::vector<std::string>{"Warm"});
	run(client, "plugin.renamePreset", {{"slot", slotId}, {"name", "Warm"}, {"newName", "Cosy"}});
	CHECK(current() == std::vector<std::string>{"Cosy"}); // it stays the current one
	step(-1);
	CHECK(value() == -12.0);
	step(1);
	CHECK(current() == std::vector<std::string>{"Cosy"});
	step(1);
	CHECK(value() == 6.0); // and wraps around to Bright

	CHECK_THAT(
		reject(client, "plugin.stepPreset", {{"slot", slotId}, {"direction", 0}}), ContainsSubstring("direction"));
	CHECK_THAT(
		reject(client, "plugin.stepPreset", {{"slot", slotId}, {"direction", 2}}), ContainsSubstring("direction"));
	CHECK_THAT(reject(client, "plugin.stepPreset", {{"slot", 999999}, {"direction", 1}}), ContainsSubstring("slot"));
}

TEST_CASE("plugin.copySettings and plugin.pasteSettings copy a plugin's state to another slot and undo in one step",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "plugin");
	scanAndWait(client, file.string());
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const auto insert = [&client, channel]
	{
		const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:gain"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
		gnubase::test::waitForPlugin(client, slot);
		return slot;
	};
	const ObjectId source = insert();
	const ObjectId target = insert();
	const auto setValue = [&client, channel](ObjectId slot, double value)
	{
		run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slot, 0)}, {"value", value}});
		run(client, "audio.render", {{"frames", 64}});
	};
	const auto value = [&client, channel](ObjectId slot)
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slot, 0)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};

	// Refusals: an empty clipboard and missing slots.
	CHECK_THAT(reject(client, "plugin.pasteSettings", {{"slot", target}}), ContainsSubstring("nothing copied"));
	CHECK_THAT(reject(client, "plugin.copySettings", {{"slot", 999999}}), ContainsSubstring("no slot"));
	CHECK_THAT(reject(client, "plugin.pasteSettings", {{"slot", 999999}}), ContainsSubstring("no slot"));

	// Copy the source's current state, change the source afterwards, and paste into the target.
	setValue(source, -6.0);
	const Json copied = run(client, "plugin.copySettings", {{"slot", source}});
	const Json copiedJob = gnubase::test::waitForJob(client, copied.at("job").at("id").get<uint64_t>());
	REQUIRE(copiedJob.at("state") == "done");
	CHECK(copiedJob.at("result").at("plugin") == "test:gain");
	setValue(source, 4.0);
	setValue(target, 3.0);
	CHECK(value(target) == 3.0);
	const int position = run(client, "history.get").at("position").get<int>();
	const Json pasted = run(client, "plugin.pasteSettings", {{"slot", target}});
	const Json pasteJob = gnubase::test::waitForJob(client, pasted.at("job").at("id").get<uint64_t>());
	REQUIRE(pasteJob.at("state") == "done");
	CHECK(pasteJob.at("result").at("slot").at("id") == target);
	CHECK(value(target) == -6.0);
	CHECK(run(client, "history.get").at("position").get<int>() == position + 1);
	const Json afterPaste = slotOf(run(client, "project.get"), target);
	CHECK(afterPaste.at("parameters").empty());
	CHECK(afterPaste.contains("state"));

	// One undo restores the target's previous parameters and the state its plugin had with them.
	run(client, "history.undo");
	CHECK(run(client, "history.get").at("position").get<int>() == position);
	const Json undone = slotOf(run(client, "project.get"), target);
	REQUIRE(undone.at("parameters").size() == 1);
	CHECK(undone.at("parameters").at(0).at("parameter") == 0);
	CHECK(undone.at("parameters").at(0).at("value") == 3.0);
	CHECK(undone.at("state") != afterPaste.at("state"));
	run(client, "history.redo");
	CHECK(value(target) == -6.0);

	// Settings for one plugin cannot be pasted into another.
	const ObjectId other = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}})
							   .at("slot")
							   .at("id")
							   .get<ObjectId>();
	const std::string mismatch = reject(client, "plugin.pasteSettings", {{"slot", other}});
	CHECK_THAT(mismatch, ContainsSubstring("test:gain"));
	CHECK_THAT(mismatch, ContainsSubstring("builtin:eq"));
}

TEST_CASE("a plugin's user default preset is set, cleared, listed and loaded into new slots", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "plugin");
	scanAndWait(client, file.string());
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const auto insert = [&client, channel]
	{
		const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:gain"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
		gnubase::test::waitForPlugin(client, slot);
		return slot;
	};
	const auto value = [&client, channel](ObjectId slot)
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slot, 0)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto setValue = [&client, channel](ObjectId slot, double setting)
	{
		run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slot, 0)}, {"value", setting}});
		run(client, "audio.render", {{"frames", 64}});
	};

	const ObjectId source = insert();
	setValue(source, -6.0);
	const Json saving = run(client, "plugin.savePreset", {{"slot", source}, {"name", "Warm"}});
	const auto savedEvent = gnubase::test::waitForEvent(client, "plugin.presetsChanged", [source](const Json& data)
		{ return data.contains("slot") && data.at("slot") == source && data.value("name", std::string()) == "Warm"; });
	REQUIRE(savedEvent.has_value());
	const Json savedJob = gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>());
	REQUIRE(savedJob.at("state") == "done");
	const std::string presetFile = savedJob.at("result").at("file").get<std::string>();

	CHECK(run(client, "plugin.defaultPresets").at("defaults").empty());
	CHECK_THAT(reject(client, "plugin.setDefaultPreset", {{"plugin", "test:gain"}, {"name", "Absent"}}),
		ContainsSubstring("no plugin preset"));
	const Json set = run(client, "plugin.setDefaultPreset", {{"plugin", "test:gain"}, {"name", "Warm"}});
	CHECK(set.at("plugin") == "test:gain");
	CHECK(set.at("name") == "Warm");
	CHECK(set.at("file") == presetFile);
	CHECK(run(client, "settings.get", {{"key", "plugins.defaultPresets"}}).at("value") == Json{{"test:gain", "Warm"}});
	const Json listed = run(client, "plugin.defaultPresets").at("defaults");
	REQUIRE(listed.size() == 1);
	CHECK(listed.at(0).at("plugin") == "test:gain");
	CHECK(listed.at(0).at("name") == "Warm");
	CHECK(listed.at(0).at("file") == presetFile);

	// A new slot of the plugin starts with the default preset, in the same undo step as its creation.
	const int position = run(client, "history.get").at("position").get<int>();
	const ObjectId withDefault = insert();
	CHECK(run(client, "history.get").at("position").get<int>() == position + 1);
	REQUIRE(until([&] { return value(withDefault) == -6.0; }));
	run(client, "history.undo");
	CHECK_THAT(reject(client, "plugin.get", {{"slot", withDefault}}), ContainsSubstring("no slot"));
	run(client, "history.redo");
	gnubase::test::waitForPlugin(client, withDefault);
	REQUIRE(until([&] { return value(withDefault) == -6.0; }));

	// Clearing the default leaves a new slot at the plugin's defaults.
	const Json cleared = run(client, "plugin.clearDefaultPreset", {{"plugin", "test:gain"}});
	CHECK(cleared.at("plugin") == "test:gain");
	CHECK(run(client, "plugin.defaultPresets").at("defaults").empty());
	CHECK(run(client, "settings.get", {{"key", "plugins.defaultPresets"}}).at("value") == Json::object());
	const ObjectId plain = insert();
	REQUIRE(until([&] { return value(plain) == 0.0; }));

	// Removing the user preset removes it as the default.
	run(client, "plugin.setDefaultPreset", {{"plugin", "test:gain"}, {"name", "Warm"}});
	run(client, "plugin.removePreset", {{"slot", source}, {"name", "Warm"}});
	CHECK(run(client, "plugin.defaultPresets").at("defaults").empty());
	CHECK(run(client, "settings.get", {{"key", "plugins.defaultPresets"}}).at("value") == Json::object());
	const ObjectId afterRemoval = insert();
	REQUIRE(until([&] { return value(afterRemoval) == 0.0; }));

	// Save as Default Preset (reference manual p. 569) saves and sets it in one command.
	const Json asDefault = run(client, "plugin.savePreset", {{"slot", source}, {"name", "Default"}, {"default", true}});
	REQUIRE(gnubase::test::waitForJob(client, asDefault.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(
		run(client, "settings.get", {{"key", "plugins.defaultPresets"}}).at("value") == Json{{"test:gain", "Default"}});
	const ObjectId saved = insert();
	REQUIRE(until([&] { return value(saved) == -6.0; }));
}

TEST_CASE("plugin preset favorites are marked, stored, and follow renamed and removed user presets", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 32}, {"captureSeconds", 1}});
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "plugin");
	scanAndWait(client, file.string());
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:gain"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, slot);
	REQUIRE(presetsReady(client, slot, "test:gain").at("presets").size() == 3);
	const Json saving = run(client, "plugin.savePreset", {{"slot", slot}, {"name", "Warm"}});
	REQUIRE(gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const auto presets = [&client, slot] { return presetsReady(client, slot, "test:gain").at("presets"); };
	const auto favoriteOf = [&presets](const std::string& source, const std::string& name)
	{
		const Json listed = presets();
		for (const Json& preset : listed)
			if (preset.at("source") == source && preset.at("name") == name)
				return preset.at("favorite").get<bool>();
		return false;
	};

	// A user preset is marked as a favorite and kept in the user setting, and the list reports it.
	const Json marked = run(
		client, "plugin.setPresetFavorite", {{"slot", slot}, {"name", "Warm"}, {"source", "user"}, {"favorite", true}});
	CHECK(marked.at("slot") == slot);
	CHECK(marked.at("name") == "Warm");
	CHECK(marked.at("favorite") == true);
	const auto changed = gnubase::test::waitForEvent(client, "plugin.presetsChanged",
		[](const Json& data) { return data.value("plugin", std::string()) == "test:gain"; });
	CHECK(changed.has_value());
	CHECK(favoriteOf("user", "Warm"));
	CHECK(!favoriteOf("plugin", "Bright"));
	CHECK(run(client, "settings.get", {{"key", "plugins.presetFavorites"}}).at("value") ==
		Json{{"test:gain",
			Json::array({{{"source", "user"}, {"name", "Warm"}, {"location", ""}, {"key", ""}, {"favorite", true}}})}});

	// A plugin's own preset can be marked too, by its identity.
	run(client, "plugin.setPresetFavorite",
		{{"slot", slot}, {"name", "Loud"}, {"source", "plugin"}, {"key", "loud"}, {"favorite", true}});
	CHECK(favoriteOf("plugin", "Loud"));
	CHECK(!favoriteOf("plugin", "Quiet"));

	// A plugin preset named by its name alone is looked up in the plugin's list, keeping its location and key.
	run(client, "plugin.setPresetFavorite",
		{{"slot", slot}, {"name", "Bright"}, {"source", "plugin"}, {"favorite", true}});
	CHECK(favoriteOf("plugin", "Bright"));
	const Json withBright = run(client, "settings.get", {{"key", "plugins.presetFavorites"}}).at("value");
	const Json& brightEntries = withBright.at("test:gain");
	const auto bright = std::find_if(
		brightEntries.begin(), brightEntries.end(), [](const Json& entry) { return entry.at("name") == "Bright"; });
	REQUIRE(bright != brightEntries.end());
	CHECK(bright->at("key") == "bright");
	CHECK(bright->at("location") == "");
	CHECK_THAT(reject(client, "plugin.setPresetFavorite",
				   {{"slot", slot}, {"name", "Absent"}, {"source", "plugin"}, {"favorite", true}}),
		ContainsSubstring("does not list"));

	// Unmarking keeps the preset in the setting with false, and takes the favorite flag away.
	run(client, "plugin.setPresetFavorite",
		{{"slot", slot}, {"name", "Loud"}, {"source", "plugin"}, {"key", "loud"}, {"favorite", false}});
	CHECK(!favoriteOf("plugin", "Loud"));

	// Renaming keeps a user preset's favorite mark; removing it drops the mark.
	run(client, "plugin.renamePreset", {{"slot", slot}, {"name", "Warm"}, {"newName", "Cosy"}});
	CHECK(favoriteOf("user", "Cosy"));
	CHECK(!favoriteOf("user", "Warm"));
	run(client, "plugin.removePreset", {{"slot", slot}, {"name", "Cosy"}});
	const Json afterRemoval = presets();
	CHECK(std::none_of(
		afterRemoval.begin(), afterRemoval.end(), [](const Json& preset) { return preset.at("source") == "user"; }));
	const Json stored = run(client, "settings.get", {{"key", "plugins.presetFavorites"}}).at("value");
	REQUIRE(stored.at("test:gain").is_array());
	CHECK(std::none_of(stored.at("test:gain").begin(), stored.at("test:gain").end(),
		[](const Json& entry) { return entry.at("source") == "user"; }));

	// A missing user preset and an unknown source are refused.
	CHECK_THAT(reject(client, "plugin.setPresetFavorite",
				   {{"slot", slot}, {"name", "Absent"}, {"source", "user"}, {"favorite", true}}),
		ContainsSubstring("no plugin preset"));
	CHECK(!client
			.call(
				"plugin.setPresetFavorite", {{"slot", slot}, {"name", "Loud"}, {"source", "other"}, {"favorite", true}})
			.ok());
}

TEST_CASE("plugin.compare switches a slot between its A and B settings, which the project keeps", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "plugin");
	scanAndWait(client, file.string());
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const auto insert = [&client, channel]
	{
		const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:gain"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
		gnubase::test::waitForPlugin(client, slot);
		return slot;
	};
	const auto value = [&client, channel](ObjectId slot)
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slot, 0)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto setValue = [&client, channel](ObjectId slot, double setting)
	{
		run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slot, 0)}, {"value", setting}});
		run(client, "audio.render", {{"frames", 64}});
	};
	const auto settingsB = [&client](ObjectId slot)
	{ return run(client, "plugin.get", {{"slot", slot}}).at("slot").value("settingsB", false); };
	const auto compare = [&client](ObjectId slot)
	{
		const Json started = run(client, "plugin.compare", {{"slot", slot}});
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO("plugin.compare job: " << job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result").at("slot");
	};

	const ObjectId first = insert();
	setValue(first, -6.0);
	CHECK(compare(first).at("settingsB") == true);
	CHECK(settingsB(first) == true);
	CHECK(value(first) == -6.0);
	setValue(first, 12.0);
	CHECK(value(first) == 12.0);
	CHECK(compare(first).at("settingsB") == false);
	CHECK(value(first) == -6.0);
	CHECK(compare(first).at("settingsB") == true);
	CHECK(value(first) == 12.0);

	// Each switch is one undo step.
	const int position = run(client, "history.get").at("position").get<int>();
	CHECK(compare(first).at("settingsB") == false);
	CHECK(run(client, "history.get").at("position").get<int>() == position + 1);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Switch plugin A/B settings");
	run(client, "history.undo");
	CHECK(settingsB(first) == true);
	CHECK(value(first) == 12.0);
	run(client, "history.redo");
	CHECK(settingsB(first) == false);
	CHECK(value(first) == -6.0);

	// Applying the current settings to both banks keeps the active one, in one undo step (p. 564).
	const auto apply = [&client](ObjectId slot)
	{
		const Json started = run(client, "plugin.applyCompare", {{"slot", slot}});
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO("plugin.applyCompare job: " << job.dump());
		REQUIRE(job.at("state") == "done");
	};
	apply(first);
	CHECK(settingsB(first) == false);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Apply plugin settings to A and B");
	CHECK(compare(first).at("settingsB") == true);
	CHECK(value(first) == -6.0);
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(compare(first).at("settingsB") == true);
	CHECK(value(first) == 12.0);
	CHECK(compare(first).at("settingsB") == false);
	CHECK(value(first) == -6.0);

	// On a slot without banks it makes both, with A active.
	const ObjectId fresh = insert();
	setValue(fresh, -6.0);
	apply(fresh);
	CHECK(settingsB(fresh) == false);
	setValue(fresh, 3.0);
	CHECK(compare(fresh).at("settingsB") == true);
	CHECK(value(fresh) == -6.0);

	// A bank loaded from a user preset keeps its state bytes too.
	const ObjectId second = insert();
	setValue(second, -6.0);
	const Json saving = run(client, "plugin.savePreset", {{"slot", second}, {"name", "Warm"}});
	REQUIRE(gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>()).at("state") == "done");
	setValue(second, 3.0);
	const Json loading = run(client, "plugin.loadPreset", {{"slot", second}, {"name", "Warm"}, {"source", "user"}});
	REQUIRE(gnubase::test::waitForJob(client, loading.at("job").at("id").get<uint64_t>()).at("state") == "done");
	REQUIRE(until([&] { return value(second) == -6.0; }));
	CHECK(compare(second).at("settingsB") == true);
	CHECK(value(second) == -6.0);
	setValue(second, 12.0);
	CHECK(compare(second).at("settingsB") == false);
	gnubase::test::waitForPlugin(client, second);
	REQUIRE(until([&] { return value(second) == -6.0; }));
	CHECK(compare(second).at("settingsB") == true);
	gnubase::test::waitForPlugin(client, second);
	REQUIRE(until([&] { return value(second) == 12.0; }));
	CHECK(compare(second).at("settingsB") == false);
	gnubase::test::waitForPlugin(client, second);
	REQUIRE(until([&] { return value(second) == -6.0; }));

	// The project keeps both banks and the active one.
	const std::string path = (dir.path() / "ab.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	const std::map<std::string, std::string> entries = gnubase::test::readZip(path);
	const Json native = Json::parse(entries.at("gnubase.json"));
	const auto storedSlot = [&native](ObjectId id)
	{
		for (const Json& slot : native.at("project").at("slots"))
			if (slot.at("id") == id)
				return slot;
		return Json();
	};
	CHECK(storedSlot(first).at("settingsB") == false);
	CHECK(storedSlot(first).contains("otherParameters"));
	CHECK(storedSlot(second).at("settingsB") == false);
	CHECK(storedSlot(second).contains("otherParameters"));
	CHECK(storedSlot(second).contains("otherState"));

	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	gnubase::test::waitForPlugin(client, first);
	gnubase::test::waitForPlugin(client, second);
	CHECK(settingsB(first) == false);
	CHECK(value(first) == -6.0);
	CHECK(compare(first).at("settingsB") == true);
	CHECK(value(first) == 12.0);
	CHECK(compare(first).at("settingsB") == false);
	CHECK(value(first) == -6.0);
	CHECK(settingsB(second) == false);
	REQUIRE(until([&] { return value(second) == -6.0; }));
	CHECK(compare(second).at("settingsB") == true);
	gnubase::test::waitForPlugin(client, second);
	REQUIRE(until([&] { return value(second) == 12.0; }));
	CHECK(compare(second).at("settingsB") == false);
	gnubase::test::waitForPlugin(client, second);
	REQUIRE(until([&] { return value(second) == -6.0; }));
}

TEST_CASE("plugin.compare loads the other bank into the running plugin after the plugin changes its own settings",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "plugin");
	scanAndWait(client, file.string());
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:gain"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, slot);
	const auto value = [&client, channel, slot]
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slot, 0)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto ownChange = [&](double setting)
	{
		control->ownValue.store(setting);
		control->ownChange.store(true);
		run(client, "audio.render", {{"frames", 64}});
		REQUIRE(until([&] { return value() == setting; }));
	};
	const auto liveValue = [&client, slot]
	{
		const Json saving = run(client, "plugin.savePreset", {{"slot", slot}, {"name", "Live"}});
		const Json job = gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>());
		REQUIRE(job.at("state") == "done");
		const std::filesystem::path path = std::filesystem::u8path(job.at("result").at("file").get<std::string>());
		std::ifstream input(path, std::ios::binary);
		const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
		REQUIRE(bytes.size() == sizeof(double));
		double saved = 0.0;
		std::memcpy(&saved, bytes.data(), sizeof(saved));
		return saved;
	};
	const auto compare = [&client](ObjectId slot)
	{
		const Json started = run(client, "plugin.compare", {{"slot", slot}});
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO("plugin.compare job: " << job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result").at("slot");
	};

	REQUIRE(until([&] { return value() == 0.0; }));
	ownChange(-6.0);
	CHECK(compare(slot).at("settingsB") == true);
	CHECK(value() == -6.0);
	CHECK(liveValue() == -6.0);

	// The plugin changes its own settings while B plays; switching back must load A into the plugin itself.
	ownChange(12.0);
	CHECK(liveValue() == 12.0);
	CHECK(compare(slot).at("settingsB") == false);
	CHECK(value() == -6.0);
	CHECK(liveValue() == -6.0);

	// B's edits were stored: switching to B loads them into the plugin again.
	CHECK(compare(slot).at("settingsB") == true);
	CHECK(value() == 12.0);
	CHECK(liveValue() == 12.0);
	CHECK(compare(slot).at("settingsB") == false);
	CHECK(value() == -6.0);
	CHECK(liveValue() == -6.0);

	// Applying after the plugin changed a value set with parameter.set: both banks get the plugin's own value, not
	// the older set one.
	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slot, 0)}, {"value", 3.0}});
	run(client, "audio.render", {{"frames", 64}});
	REQUIRE(liveValue() == 3.0);
	ownChange(12.0);
	const Json applying = run(client, "plugin.applyCompare", {{"slot", slot}});
	const Json applied = gnubase::test::waitForJob(client, applying.at("job").at("id").get<uint64_t>());
	INFO("plugin.applyCompare job: " << applied.dump());
	REQUIRE(applied.at("state") == "done");
	const auto checkBothBanks = [&]
	{
		for (const bool b : {false, true, false})
		{
			if (run(client, "plugin.get", {{"slot", slot}}).at("slot").at("settingsB") != b)
				CHECK(compare(slot).at("settingsB") == b);
			run(client, "audio.render", {{"frames", 64}});
			CHECK(value() == 12.0);
			CHECK(liveValue() == 12.0);
		}
	};
	checkBothBanks();

	const std::string path = (dir.path() / "apply.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	gnubase::test::waitForPlugin(client, slot);
	REQUIRE(until([&] { return value() == 12.0; }));
	checkBothBanks();
}

namespace
{
	// A track with a hosted effect in a slot, or with a hosted instrument, whose slot has its channel's id, whose Gain
	// a test sets and the plugin changes itself.
	struct GainSlot
	{
		gnubase::test::TempDir dir;
		std::shared_ptr<PresetControl> control = std::make_shared<PresetControl>();
		Engine engine{gnubase::audio::makeBackends(), dir.path() / "settings"};
		Client client{engine};
		ObjectId channel = 0;
		ObjectId slot = 0;
		Json target;

		explicit GainSlot(bool instrument = false)
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			engine.setRenderPluginFactory(
				[control = control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
				{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
			run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
			gnubase::plugin::Descriptor descriptor;
			descriptor.id = "test:gain";
			descriptor.format = "test";
			descriptor.formatId = "org.gnubase.test.gain";
			descriptor.name = "GNUbase Test Gain";
			descriptor.vendor = "GNUbase";
			descriptor.version = "1";
			descriptor.features = {instrument ? "instrument" : "audio-effect"};
			engine.pluginManager().noteLoaded({"test:gain", "", "GNUbase"}, descriptor);
			channel = run(client, "track.add", {{"type", instrument ? "instrument" : "audio"}})
						  .at("channel")
						  .at("id")
						  .get<ObjectId>();
			if (instrument)
			{
				run(client, "channel.set", {{"channel", channel}, {"instrument", "test:gain"}});
				slot = channel;
				target = {{"type", "instrument"}, {"parameter", 0}};
			}
			else
			{
				slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:gain"}})
						   .at("slot")
						   .at("id")
						   .get<ObjectId>();
				target = pluginTarget(slot, 0);
			}
			ready();
			REQUIRE(until([&] { return value() == 0.0; }));
		}

		void ready()
		{
			if (slot != channel)
			{
				gnubase::test::waitForPlugin(client, slot);
				return;
			}
			run(client, "audio.updatePlugins");
			engine.pluginHosts().run([] {}).get();
			run(client, "audio.updatePlugins");
		}

		// What the document has.
		double value()
		{
			const Json got = run(client, "parameter.get", {{"channel", channel}, {"target", target}});
			return got.at("parameter").at("value").get<double>();
		}

		// What the running plugin plays.
		double live()
		{
			ready();
			run(client, "audio.render", {{"frames", 64}});
			const Json saved = finish(start("plugin.savePreset", {{"name", "Live"}}));
			const std::filesystem::path path =
				std::filesystem::u8path(saved.at("result").at("file").get<std::string>());
			std::ifstream input(path, std::ios::binary);
			const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
			REQUIRE(bytes.size() == sizeof(double));
			double read = 0.0;
			std::memcpy(&read, bytes.data(), sizeof(read));
			return read;
		}

		// parameter.set, which the plugin gets with the next block.
		void set(double gain)
		{
			run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", gain}});
			run(client, "audio.render", {{"frames", 64}});
		}

		// The plugin turns the value itself, as in its editor, and reports it.
		void turn(double gain)
		{
			control->ownValue.store(gain);
			control->ownChange.store(true);
			run(client, "audio.render", {{"frames", 64}});
			REQUIRE(until([&] { return value() == gain; }));
		}

		uint64_t start(const std::string& command, Json parameters = Json::object())
		{
			parameters["slot"] = slot;
			return run(client, command, parameters).at("job").at("id").get<uint64_t>();
		}

		Json finish(uint64_t job)
		{
			Json done = gnubase::test::waitForJob(client, job);
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
			return done;
		}

		bool settingsB() { return run(client, "plugin.get", {{"slot", slot}}).at("slot").value("settingsB", false); }

		// Checks the active bank and its value, in the document and in the plugin.
		void plays(bool b, double gain)
		{
			CHECK(settingsB() == b);
			CHECK(value() == gain);
			CHECK(live() == gain);
		}
	};
}

TEST_CASE("A/B commands of a slot that overlap run one after the other", "[integration]")
{
	GainSlot g;
	g.set(-6.0);

	SECTION("the first two switches")
	{
		const uint64_t first = g.start("plugin.compare");
		const uint64_t second = g.start("plugin.compare");
		g.finish(first);
		g.finish(second);
		g.plays(false, -6.0);
	}

	SECTION("two switches and an apply while the plugin still loads")
	{
		g.finish(g.start("plugin.compare"));
		g.set(12.0);
		g.finish(g.start("plugin.compare"));
		g.plays(false, -6.0); // B has 12

		g.control->blockLoad.store(true);
		const uint64_t first = g.start("plugin.compare");
		const uint64_t second = g.start("plugin.compare");
		REQUIRE(waitFor(g.control, &PresetControl::loadEntered));
		const uint64_t third = g.start("plugin.compare");
		{
			const std::scoped_lock lock(g.control->mutex);
			g.control->releaseLoad = true;
		}
		g.control->changed.notify_all();
		for (const uint64_t job : {first, second, third})
			g.finish(job);
		g.plays(true, 12.0);
		g.finish(g.start("plugin.compare"));
		g.plays(false, -6.0);

		// The switch loads what the apply before it left in the other bank.
		g.set(3.0);
		const uint64_t apply = g.start("plugin.applyCompare");
		const uint64_t after = g.start("plugin.compare");
		g.finish(apply);
		g.finish(after);
		g.plays(true, 3.0);
	}
}

TEST_CASE("what saves or loads a slot's settings after an A/B switch works on the bank it switched to", "[integration]")
{
	GainSlot g;
	g.set(-9.0);
	g.finish(g.start("plugin.savePreset", {{"name", "Low"}}));
	g.set(-6.0);
	const auto release = [&g]
	{
		{
			const std::scoped_lock lock(g.control->mutex);
			g.control->releaseLoad = true;
		}
		g.control->changed.notify_all();
	};

	SECTION("a preset after the first switch")
	{
		const uint64_t compare = g.start("plugin.compare");
		const uint64_t load = g.start("plugin.loadPreset", {{"name", "Low"}, {"source", "user"}});
		g.finish(compare);
		g.finish(load);
		g.plays(true, -9.0);
		g.finish(g.start("plugin.compare"));
		g.plays(false, -6.0);
	}

	SECTION("with two banks")
	{
		g.finish(g.start("plugin.compare"));
		g.set(3.0);
		g.finish(g.start("plugin.compare"));
		g.plays(false, -6.0); // B has 3

		SECTION("a copy")
		{
			const uint64_t compare = g.start("plugin.compare");
			const uint64_t copy = g.start("plugin.copySettings");
			g.finish(compare);
			g.finish(copy);
			g.set(5.0);
			g.finish(g.start("plugin.pasteSettings"));
			g.plays(true, 3.0);
		}

		SECTION("a preset while the plugin still loads for an earlier switch")
		{
			g.control->blockLoad.store(true);
			const uint64_t first = g.start("plugin.compare");
			REQUIRE(waitFor(g.control, &PresetControl::loadEntered));
			const uint64_t second = g.start("plugin.compare");
			const uint64_t load = g.start("plugin.loadPreset", {{"name", "Low"}, {"source", "user"}});
			release();
			for (const uint64_t job : {first, second, load})
				g.finish(job);
			g.plays(false, -9.0);
			g.finish(g.start("plugin.compare"));
			g.plays(true, 3.0);
		}

		SECTION("a copy while the plugin still loads for an earlier switch")
		{
			g.control->blockLoad.store(true);
			const uint64_t first = g.start("plugin.compare");
			REQUIRE(waitFor(g.control, &PresetControl::loadEntered));
			const uint64_t second = g.start("plugin.compare");
			const uint64_t copy = g.start("plugin.copySettings");
			release();
			for (const uint64_t job : {first, second, copy})
				g.finish(job);
			g.set(5.0);
			g.finish(g.start("plugin.pasteSettings"));
			g.plays(false, -6.0);
		}

		SECTION("an FX chain preset")
		{
			const uint64_t compare = g.start("plugin.compare");
			const Json saving = run(g.client, "channel.saveFxChainPreset", {{"channel", g.channel}, {"name", "Chain"}});
			g.finish(compare);
			const Json saved = g.finish(saving.at("job").at("id").get<uint64_t>());
			std::ifstream input(std::filesystem::u8path(saved.at("result").at("file").get<std::string>()));
			const Json chain = Json::parse(input);
			CHECK(chain.at("slots").at(0).at("parameters").at(0).at("value") == 3.0);
		}
	}
}

TEST_CASE("redoing an apply to A and B after undoing past it gives both banks what it stored", "[integration]")
{
	GainSlot g;
	g.set(-9.0);
	g.finish(g.start("plugin.savePreset", {{"name", "Low"}}));
	bool joined = false;
	SECTION("after a value set")
	{
		g.set(3.0);
	}
	SECTION("after a preset")
	{
		g.finish(g.start("plugin.loadPreset", {{"name", "Low"}, {"source", "user"}}));
	}
	SECTION("joined with a value set, after a preset")
	{
		g.finish(g.start("plugin.loadPreset", {{"name", "Low"}, {"source", "user"}}));
		joined = true;
	}
	const Json after = run(g.client, "history.get").at("steps").back().at("id");
	if (joined)
		g.set(3.0);
	g.turn(12.0);
	g.finish(g.start("plugin.applyCompare"));
	if (joined)
		CHECK(run(g.client, "history.join", {{"after", after}, {"action", "Script"}}).at("steps") == 2);
	g.plays(false, 12.0);

	for (const bool atOnce : {false, true})
	{
		CAPTURE(atOnce);
		run(g.client, "history.undo", {{"steps", 2}});
		g.plays(false, -9.0);
		if (atOnce)
		{
			run(g.client, "history.redo", {{"steps", 2}});
		}
		else
		{
			run(g.client, "history.redo");
			g.ready();
			run(g.client, "audio.render", {{"frames", 64}});
			run(g.client, "history.redo");
		}
		g.plays(false, 12.0);
		g.finish(g.start("plugin.compare"));
		g.plays(true, 12.0);
		run(g.client, "history.undo");
		g.plays(false, 12.0);
	}
}

TEST_CASE("undoing a preset load gives a hosted instrument its own changes back", "[integration]")
{
	GainSlot g(true);
	SECTION("of a value set")
	{
		g.set(3.0);
	}
	SECTION("of a value never set")
	{
	}
	run(g.client, "channel.set", {{"channel", g.channel}, {"volume", -3.0}});
	g.turn(12.0); // which parameter.get has too
	CHECK(g.live() == 12.0);
	presetsReady(g.client, g.slot, "test:gain");
	g.finish(g.start("plugin.loadPreset", {{"name", "Bright"}, {"source", "plugin"}}));
	const auto plays = [&g](double gain)
	{
		CHECK(g.live() == gain);
		CHECK(g.value() == gain);
	};
	plays(6.0);
	run(g.client, "history.undo");
	plays(12.0);
	run(g.client, "history.redo");
	plays(6.0);
	run(g.client, "history.undo");
	plays(12.0);

	// Undoing the step before it leaves the settings, and the event has them, not the older step's.
	while (g.client.poll())
	{
	}
	run(g.client, "history.undo");
	const Json announced =
		gnubase::test::waitForEvent(g.client, "channel.changed").value_or(Json::object()).value("channel", Json());
	const Json project = run(g.client, "project.get");
	const Json& channels = project.at("channels");
	const auto stored = std::find_if(
		channels.begin(), channels.end(), [&g](const Json& channel) { return channel.at("id") == g.channel; });
	REQUIRE(stored != channels.end());
	CHECK(announced == *stored);
	CHECK(announced.at("volume") == 0.0);
	CHECK(announced.contains("instrumentState"));
	plays(12.0);
}

TEST_CASE("an A/B switch keeps the values the plugin changed itself after they were set", "[integration]")
{
	GainSlot g;
	g.set(-6.0);
	g.turn(12.0);
	g.finish(g.start("plugin.compare")); // the first switch copies A to B
	g.plays(true, 12.0);
	g.set(3.0);
	g.turn(5.0);
	g.finish(g.start("plugin.compare"));
	g.plays(false, 12.0);
	g.finish(g.start("plugin.compare"));
	g.plays(true, 5.0);
	g.set(-3.0);
	g.finish(g.start("plugin.compare")); // a value set last is the one that counts
	g.finish(g.start("plugin.compare"));
	g.plays(true, -3.0);
}

TEST_CASE("undoing a command that replaces a plugin's settings gives the plugin its own changes back", "[integration]")
{
	GainSlot g;
	g.set(-9.0);
	g.finish(g.start("plugin.savePreset", {{"name", "Low"}}));
	g.finish(g.start("plugin.copySettings"));
	g.set(3.0);
	const auto position = [&] { return run(g.client, "history.get").at("position").get<int>(); };
	run(g.client, "plugin.set", {{"slot", g.slot}, {"bypass", true}});
	int steps = 1;
	bool switched = false;
	double after = 12.0;
	double undone = 12.0;
	bool same = false; // the command doesn't change what plays, and neither does its undo
	std::string command;
	Json parameters = Json::object();

	SECTION("the first A/B switch")
	{
		command = "plugin.compare";
		switched = true;
	}
	SECTION("a later A/B switch")
	{
		g.finish(g.start("plugin.compare"));
		g.finish(g.start("plugin.compare"));
		steps += 2;
		command = "plugin.compare";
		switched = true;
		after = 3.0;
		undone = 3.0; // what the switches before had stored
	}
	SECTION("Apply Current Settings to A and B")
	{
		command = "plugin.applyCompare";
		same = true;
		undone = 5.0;
	}
	SECTION("a preset")
	{
		command = "plugin.loadPreset";
		parameters = {{"name", "Low"}, {"source", "user"}};
		after = -9.0;
	}
	SECTION("a program of the plugin's own")
	{
		presetsReady(g.client, g.slot, "test:gain");
		command = "plugin.stepPreset"; // the first one: Bright
		parameters = {{"direction", 1}};
		after = 6.0;
	}
	SECTION("pasted settings")
	{
		command = "plugin.pasteSettings";
		after = -9.0;
	}
	CAPTURE(command);
	g.turn(12.0);
	const int before = position();
	g.finish(g.start(command, parameters));
	CHECK(position() == before + 1);
	g.plays(switched, after);
	g.turn(5.0);
	run(g.client, "history.undo");
	g.plays(false, same ? 5.0 : 12.0);
	run(g.client, "history.redo");
	g.plays(switched, same ? 5.0 : after);
	run(g.client, "history.undo");
	g.plays(false, same ? 5.0 : 12.0);

	// Undoing the steps before it that didn't change the settings leaves them too.
	run(g.client, "history.undo", {{"steps", steps}});
	CHECK(run(g.client, "plugin.get", {{"slot", g.slot}}).at("slot").at("bypass") == false);
	CHECK(g.value() == undone);
	CHECK(g.live() == undone);
}

TEST_CASE("plugin presets work for a hosted instrument slot", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:synth";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.synth";
	descriptor.name = "GNUbase Test Synth";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"instrument"};
	engine.pluginManager().noteLoaded({"test:synth", "", "GNUbase"}, descriptor);
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
	const auto settle = [&engine, &client]
	{
		run(client, "audio.updatePlugins");
		engine.pluginHosts().run([] {}).get();
		run(client, "audio.updatePlugins");
	};
	settle();
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	const auto valueOf = [&client, &target](ObjectId id) -> std::optional<double>
	{
		const Result result = client.call("parameter.get", {{"channel", id}, {"target", target}});
		if (!result.ok())
			return std::nullopt;
		return result.value.at("parameter").at("value").get<double>();
	};
	const auto value = [&valueOf, channel] { return valueOf(channel); };
	const auto waitValue = [&value](double expected)
	{
		REQUIRE(until(
			[&]
			{
				const auto v = value();
				return v && *v == expected;
			}));
	};
	waitValue(0.0);
	const Json factory = presetsReady(client, channel, "test:synth").at("presets");
	REQUIRE(factory.size() == 3);
	CHECK(factory.at(0).at("name") == "Bright");
	CHECK(factory.at(0).at("source") == "plugin");

	// Loading a factory preset into the hosted instrument slot updates its state and parameters.
	const Json loading = run(client, "plugin.loadPreset", {{"slot", channel}, {"name", "Loud"}, {"source", "plugin"}});
	const Json loadedJob = gnubase::test::waitForJob(client, loading.at("job").at("id").get<uint64_t>());
	REQUIRE(loadedJob.at("state") == "done");
	CHECK(loadedJob.at("result").at("channel").at("id") == channel);
	waitValue(12.0);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Load plugin preset");
	run(client, "history.undo");
	settle();
	waitValue(0.0);
	run(client, "history.redo");
	settle();
	waitValue(12.0);

	// Saving the live state as a user preset, listing it and loading it back works as for an insert slot.
	run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", -6.0}});
	run(client, "audio.render", {{"frames", 64}});
	waitValue(-6.0);
	const Json saving = run(client, "plugin.savePreset", {{"slot", channel}, {"name", "Warm"}});
	const auto savedEvent = gnubase::test::waitForEvent(client, "plugin.presetsChanged", [channel](const Json& data)
		{ return data.contains("slot") && data.at("slot") == channel && data.value("name", std::string()) == "Warm"; });
	CHECK(savedEvent.has_value());
	const Json savedJob = gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>());
	REQUIRE(savedJob.at("state") == "done");
	const std::string file = savedJob.at("result").at("file").get<std::string>();
	CHECK(std::filesystem::is_regular_file(file));
	const Json listed = presetsReady(client, channel, "test:synth").at("presets");
	REQUIRE(listed.size() == 4);
	CHECK(listed.at(3).at("name") == "Warm");
	CHECK(listed.at(3).at("source") == "user");

	run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", 3.0}});
	run(client, "audio.render", {{"frames", 64}});
	waitValue(3.0);
	const Json loadingUser =
		run(client, "plugin.loadPreset", {{"slot", channel}, {"name", "Warm"}, {"source", "user"}});
	const Json userJob = gnubase::test::waitForJob(client, loadingUser.at("job").at("id").get<uint64_t>());
	REQUIRE(userJob.at("state") == "done");
	waitValue(-6.0);
	run(client, "history.undo");
	settle();
	waitValue(3.0);
	run(client, "history.redo");
	settle();
	waitValue(-6.0);

	// Stepping follows plugin.presets' order; Warm is last, so the next preset wraps to Bright.
	const Json stepping = run(client, "plugin.stepPreset", {{"slot", channel}, {"direction", 1}});
	REQUIRE(gnubase::test::waitForJob(client, stepping.at("job").at("id").get<uint64_t>()).at("state") == "done");
	waitValue(6.0);

	// Settings can be copied to another hosted instrument slot of the same plugin.
	const Json second = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId secondChannel = second.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", secondChannel}, {"instrument", "test:synth"}});
	settle();
	run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", 9.0}});
	run(client, "audio.render", {{"frames", 64}});
	waitValue(9.0);
	const Json copying = run(client, "plugin.copySettings", {{"slot", channel}});
	const Json copyJob = gnubase::test::waitForJob(client, copying.at("job").at("id").get<uint64_t>());
	REQUIRE(copyJob.at("state") == "done");
	CHECK(copyJob.at("result").at("plugin") == "test:synth");
	const Json pasting = run(client, "plugin.pasteSettings", {{"slot", secondChannel}});
	const Json pasteJob = gnubase::test::waitForJob(client, pasting.at("job").at("id").get<uint64_t>());
	REQUIRE(pasteJob.at("state") == "done");
	CHECK(pasteJob.at("result").at("channel").at("id") == secondChannel);
	REQUIRE(until(
		[&]
		{
			const auto v = valueOf(secondChannel);
			return v && *v == 9.0;
		}));

	// Renaming keeps the file's content, the attributes and the default preset.
	CHECK_THAT(reject(client, "plugin.renamePreset", {{"slot", channel}, {"name", "Nope"}, {"newName", "Cosy"}}),
		ContainsSubstring("there is no plugin preset"));
	run(client, "plugin.setDefaultPreset", {{"plugin", "test:synth"}, {"name", "Warm"}});
	const Json other =
		run(client, "plugin.savePreset", {{"slot", channel}, {"name", "Other"}, {"attributes", {{"category", "Pad"}}}});
	REQUIRE(gnubase::test::waitForJob(client, other.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK_THAT(reject(client, "plugin.renamePreset", {{"slot", channel}, {"name", "Warm"}, {"newName", "Other"}}),
		ContainsSubstring("there already is a plugin preset"));
	run(client, "plugin.renamePreset", {{"slot", channel}, {"name", "Other"}, {"newName", "Another"}});
	const std::string renamed =
		run(client, "plugin.renamePreset", {{"slot", channel}, {"name", "Warm"}, {"newName", "Cosy"}})
			.at("file")
			.get<std::string>();
	CHECK(!std::filesystem::exists(file));
	CHECK(std::filesystem::is_regular_file(renamed));
	const Json after = presetsReady(client, channel, "test:synth").at("presets");
	REQUIRE(after.size() == 5);
	CHECK(after.at(0).at("default") == false);
	CHECK(after.at(3).at("name") == "Another");
	CHECK(after.at(3).at("attributes") == Json{{"category", "Pad"}});
	CHECK(after.at(3).at("default") == false);
	CHECK(after.at(4).at("name") == "Cosy");
	CHECK(after.at(4).at("default") == true);

	// A new instance of the instrument starts with the default preset, in the undo step that loads it.
	const ObjectId third = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
	const size_t steps = run(client, "history.get").at("steps").size();
	const Json set = run(client, "channel.set", {{"channel", third}, {"instrument", "test:synth"}});
	CHECK(set.at("channel").contains("instrumentState"));
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	settle();
	REQUIRE(until([&] { return valueOf(third) == -6.0; }));

	// A track preset brings the instrument's state along, and one without a state doesn't leave the old one.
	const auto channelOf = [&client](ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == id)
				return each;
		return Json();
	};
	const auto trackOf = [&channelOf](ObjectId id) { return channelOf(id).at("track").get<ObjectId>(); };
	const Json fourthTrack = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId fourth = fourthTrack.at("channel").at("id").get<ObjectId>();
	run(client, "track.savePreset", {{"tracks", {trackOf(fourth)}}, {"name", "Empty"}});
	run(client, "track.savePreset", {{"tracks", {trackOf(third)}}, {"name", "Hosted"}});
	run(client, "track.loadPreset", {{"tracks", {trackOf(fourth)}}, {"name", "Hosted"}});
	const auto stateOf = [&channelOf](ObjectId id) { return channelOf(id).value("instrumentState", std::string()); };
	CHECK_FALSE(stateOf(third).empty());
	CHECK(stateOf(fourth) == stateOf(third));
	settle();
	REQUIRE(until([&] { return valueOf(fourth) == -6.0; }));
	run(client, "track.loadPreset", {{"tracks", {trackOf(fourth)}}, {"name", "Empty"}});
	CHECK(stateOf(fourth).empty());
	for (int step = 0; step < 3; ++step) // back to the third track's instrument
		run(client, "history.undo");

	run(client, "history.undo");
	run(client, "plugin.clearDefaultPreset", {{"plugin", "test:synth"}});
	CHECK_FALSE(run(client, "channel.set", {{"channel", third}, {"instrument", "test:synth"}})
			.at("channel")
			.contains("instrumentState"));

	run(client, "plugin.removePreset", {{"slot", channel}, {"name", "Cosy"}});
	CHECK(!std::filesystem::exists(renamed));
	CHECK(presetsReady(client, channel, "test:synth").at("presets").size() == 4);
}

TEST_CASE("channel FX chain presets save a channel's inserts and load them onto another channel", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	const auto control = std::make_shared<PresetControl>();
	engine.setRenderPluginFactory(
		[control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
		{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<PresetPlugin>(control, plugin)); });
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId source = added.at("channel").at("id").get<ObjectId>();
	const ObjectId first = run(client, "plugin.insert", {{"channel", source}, {"plugin", "builtin:eq"}})
							   .at("slot")
							   .at("id")
							   .get<ObjectId>();
	const ObjectId second = run(client, "plugin.insert", {{"channel", source}, {"plugin", "builtin:eq"}})
								.at("slot")
								.at("id")
								.get<ObjectId>();
	gnubase::test::waitForPlugin(client, second);
	run(client, "parameter.set", {{"channel", source}, {"target", pluginTarget(first, 0)}, {"value", -6.0}});
	run(client, "parameter.set", {{"channel", source}, {"target", pluginTarget(second, 0)}, {"value", 3.0}});
	run(client, "audio.render", {{"frames", 64}});
	run(client, "plugin.set", {{"slot", second}, {"bypass", true}, {"active", false}});
	run(client, "channel.set", {{"channel", source}, {"preFaderSlots", 1}});
	const int position = run(client, "history.get").at("position").get<int>();
	const Json saving = run(client, "channel.saveFxChainPreset", {{"channel", source}, {"name", "Vocal"}});
	const Json savedJob = gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>());
	INFO("save job: " << savedJob.dump());
	REQUIRE(savedJob.at("state") == "done");
	const std::string file = savedJob.at("result").at("file").get<std::string>();
	CHECK(std::filesystem::path(file).extension() == ".json");
	CHECK(std::filesystem::is_regular_file(file));
	CHECK(run(client, "history.get").at("position").get<int>() == position);

	const Json listed = run(client, "channel.fxChainPresets").at("presets");
	REQUIRE(listed.size() == 1);
	CHECK(listed.at(0).at("name") == "Vocal");
	CHECK(listed.at(0).at("file") == file);
	CHECK(listed.at(0).at("plugins") == Json::array({"builtin:eq", "builtin:eq"}));

	// The file holds the live plugin states, not just the document's parameters.
	{
		std::ifstream input(std::filesystem::u8path(file), std::ios::binary);
		const Json document = Json::parse(input);
		REQUIRE(document.at("preFaderSlots") == 1);
		const Json& slots = document.at("slots");
		REQUIRE(slots.size() == 2);
		CHECK(slots.at(0).at("plugin") == "builtin:eq");
		CHECK(slots.at(0).at("parameters").at(0).at("value") == -6.0);
		CHECK(slots.at(1).at("bypass") == true);
		CHECK(slots.at(1).at("active") == false);
		const auto stateValue = [&slots](size_t index)
		{
			const std::optional<std::vector<uint8_t>> bytes =
				fromBase64(slots.at(index).at("state").get<std::string>());
			REQUIRE(bytes.has_value());
			REQUIRE(bytes->size() == sizeof(double));
			double value = 0.0;
			std::memcpy(&value, bytes->data(), sizeof(value));
			return value;
		};
		CHECK(stateValue(0) == -6.0);
		CHECK(stateValue(1) == 3.0);
	}

	// Load into a channel with an existing slot and automation: one undo step replaces it all.
	const Json targetTrack = run(client, "track.add", {{"type", "audio"}});
	const ObjectId target = targetTrack.at("channel").at("id").get<ObjectId>();
	const ObjectId oldSlot = run(client, "plugin.insert", {{"channel", target}, {"plugin", "builtin:eq"}})
								 .at("slot")
								 .at("id")
								 .get<ObjectId>();
	run(client, "automationLane.add",
		{{"track", targetTrack.at("track").at("id")},
			{"target", {{"type", "plugin"}, {"slot", oldSlot}, {"parameter", 0}}}});
	const int beforeLoad = run(client, "history.get").at("position").get<int>();
	const Json loading = run(client, "channel.loadFxChainPreset", {{"channel", target}, {"name", "Vocal"}});
	CHECK(loading.at("channel").at("id") == target);
	CHECK(loading.at("channel").at("preFaderSlots") == 1);
	const Json& loadedSlots = loading.at("slots");
	REQUIRE(loadedSlots.size() == 2);
	CHECK(loadedSlots.at(0).at("plugin") == "builtin:eq");
	CHECK(run(client, "history.get").at("position").get<int>() == beforeLoad + 1);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Load FX chain preset");
	CHECK(run(client, "project.get").at("automation").empty());
	const ObjectId loadedFirst = loadedSlots.at(0).at("id").get<ObjectId>();
	const ObjectId loadedSecond = loadedSlots.at(1).at("id").get<ObjectId>();
	const Json projectAfter = run(client, "project.get");
	const auto slotJson = [&projectAfter](ObjectId id)
	{
		for (const Json& each : projectAfter.at("slots"))
			if (each.at("id") == id)
				return each;
		return Json();
	};
	CHECK(slotJson(loadedFirst).contains("state"));
	CHECK(run(client, "parameter.get", {{"channel", target}, {"target", pluginTarget(loadedFirst, 0)}})
			  .at("parameter")
			  .at("value") == -6.0);
	CHECK(run(client, "parameter.get", {{"channel", target}, {"target", pluginTarget(loadedSecond, 0)}})
			  .at("parameter")
			  .at("value") == 3.0);
	CHECK(run(client, "plugin.get", {{"slot", loadedSecond}}).at("slot").at("bypass") == true);
	CHECK(run(client, "plugin.get", {{"slot", loadedSecond}}).at("slot").at("active") == false);

	run(client, "history.undo");
	CHECK(run(client, "history.get").at("position").get<int>() == beforeLoad);
	const Json slotsAfterUndo = run(client, "plugin.list", {{"channel", target}}).at("slots");
	REQUIRE(slotsAfterUndo.size() == 1);
	CHECK(slotsAfterUndo.at(0).at("id") == oldSlot);
	CHECK(run(client, "project.get").at("automation").size() == 1);
	run(client, "history.redo");
	CHECK(run(client, "plugin.list", {{"channel", target}}).at("slots").size() == 2);

	const ObjectId midi = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	CHECK(!client.call("channel.saveFxChainPreset", {{"channel", midi}, {"name", "Vocal"}}).ok());
	CHECK_THAT(reject(client, "channel.saveFxChainPreset", {{"channel", target}, {"name", "bad/name"}}),
		ContainsSubstring("name"));
	CHECK_THAT(reject(client, "channel.loadFxChainPreset", {{"channel", target}, {"name", "Absent"}}),
		ContainsSubstring("no FX chain preset"));
	run(client, "channel.removeFxChainPreset", {{"name", "Vocal"}});
	CHECK(!std::filesystem::exists(file));
	CHECK(run(client, "channel.fxChainPresets").at("presets").empty());
	CHECK_THAT(reject(client, "channel.loadFxChainPreset", {{"channel", target}, {"name", "Vocal"}}),
		ContainsSubstring("no FX chain preset"));
}

TEST_CASE("presets and copied settings of a built-in effect whose slot is off have its latest values", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const ObjectId channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const auto insert = [&]
	{
		const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
		gnubase::test::waitForPlugin(client, slot);
		return slot;
	};
	const ObjectId source = insert();
	const auto set = [&](double gain)
	{ run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(source, 0)}, {"value", gain}}); };
	const auto gainOf = [&](ObjectId slot)
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slot, 0)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto finish = [&](const std::string& command, const Json& parameters)
	{
		const Json job =
			gnubase::test::waitForJob(client, run(client, command, parameters).at("job").at("id").get<uint64_t>());
		INFO(command << ": " << job.dump());
		REQUIRE(job.at("state") == "done");
		return job;
	};
	const auto savedBytes = [&](const std::string& name)
	{
		const Json job = finish("plugin.savePreset", {{"slot", source}, {"name", name}});
		std::ifstream input(std::filesystem::u8path(job.at("result").at("file").get<std::string>()), std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
	};
	set(-3.0);
	run(client, "audio.render", {{"frames", 64}});
	const std::string before = savedBytes("On");
	run(client, "plugin.set", {{"slot", source}, {"active", false}});
	REQUIRE(until([&] { return run(client, "plugin.get", {{"slot", source}}).at("slot").at("status") == "inactive"; }));

	set(-6.0);
	REQUIRE(gainOf(source) == -6.0);
	const std::string off = savedBytes("Off");
	CHECK(off != before);
	const ObjectId loaded = insert();
	finish("plugin.loadPreset", {{"slot", loaded}, {"name", "Off"}, {"source", "user"}});
	CHECK(gainOf(loaded) == -6.0);
	finish("plugin.copySettings", {{"slot", source}});
	const ObjectId pasted = insert();
	finish("plugin.pasteSettings", {{"slot", pasted}});
	CHECK(gainOf(pasted) == -6.0);

	// An undone value too, and the slot plays the same once it is on.
	run(client, "history.undo", {{"steps", 4}}); // the two loads and the two inserts
	run(client, "history.undo");
	REQUIRE(gainOf(source) == -3.0);
	CHECK(savedBytes("Undone") == before);
	run(client, "history.redo");
	run(client, "plugin.set", {{"slot", source}, {"active", true}});
	gnubase::test::waitForPlugin(client, source);
	run(client, "audio.render", {{"frames", 64}});
	CHECK(savedBytes("On again") == off);
}

TEST_CASE("listing a hosted plugin's presets leaves only the slot's instance in the host process", "[integration]")
{
	namespace remote = gnubase::plugin::remote;
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:synth";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.synth";
	descriptor.name = "GNUbase Test Synth";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"instrument"};
	engine.pluginManager().noteLoaded({"test:synth", "", "GNUbase"}, descriptor);
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const ObjectId channel = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
	engine.pluginHosts().run([] {}).get(); // the slot's instance is made
	CHECK(presetsReady(client, channel, "test:synth").at("presets").size() == 2);

	// A plugin of the test's own in the same process shows its connection. Initialized twice, it is one instance too.
	const std::unique_ptr<remote::RemotePlugin> probe = engine.pluginHosts().create({"test:synth", "", "GNUbase"});
	REQUIRE(engine.pluginHosts().hosts().size() == 1);
	REQUIRE(probe->init());
	REQUIRE(probe->init());
	const std::shared_ptr<remote::HostConnection> host = probe->host();
	const uint32_t next = host->newInstance();
	CHECK(next == 4); // after the slot's, the discovery's and the test's
	size_t instances = 0;
	for (uint32_t id = 1; id < next; ++id)
	{
		// An instance no proxy knows asks its host for a rescan here, which would go to a proxy that is gone.
		remote::Writer state;
		state.u8(static_cast<uint8_t>(gnubase::plugin::StateContext::Project));
		const remote::HostConnection::Reply saved =
			host->request(remote::Message::SaveState, id, state.data(), std::chrono::seconds(30));
		if (!saved.ok)
			continue;
		++instances;
		remote::Reader reader(saved.body);
		const std::vector<uint8_t> bytes = reader.bytes();
		state.bytes(bytes.data(), bytes.size());
		CHECK(host->request(remote::Message::LoadState, id, state.data(), std::chrono::seconds(30)).ok);
	}
	CHECK(instances == 2); // the slot's and the test's
}

TEST_CASE("presets, copied settings and FX chain presets of a hosted effect keep a moved parameter's own value",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	engine.pluginHosts().setLaunchTimeout(std::chrono::seconds(60));
	Client client(engine);
	REQUIRE(engine.pluginHosts().load({"test:gain", "", "GNUbase"}).get() != nullptr);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 2},
			{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
	const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:gain"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, slot);
	const auto parameterValue = [&client](ObjectId on, const Json& target) -> std::optional<double>
	{
		const Result result = client.call("parameter.get", {{"channel", on}, {"target", target}});
		if (!result.ok())
			return std::nullopt;
		return result.value.at("parameter").at("value").get<double>();
	};
	const auto settles = [&](ObjectId on, const Json& target, double expected)
	{
		return until(
			[&]
			{
				const std::optional<double> value = parameterValue(on, target);
				return value && std::abs(*value - expected) < 1e-9;
			});
	};

	// The plugin's own preset Quiet makes -12 dB its own value, not one set with parameter.set.
	const Json loadedPreset =
		run(client, "plugin.loadPreset", {{"slot", slot}, {"name", "Quiet"}, {"key", "quiet"}, {"source", "plugin"}});
	REQUIRE(gnubase::test::waitForJob(client, loadedPreset.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const Json gain = pluginTarget(slot, 1);
	REQUIRE(settles(channel, gain, -12.0));
	// A modulator moves the live gain to 6 dB.
	const ObjectId modulator =
		run(client, "modulator.add", {{"track", track}, {"type", "macro"}, {"parameters", {{"value", 1.0}}}})
			.at("modulator")
			.at("id")
			.get<ObjectId>();
	run(client, "modulator.connect", {{"modulator", modulator}, {"target", gain}, {"depth", 0.25}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 256}});
	REQUIRE(settles(channel, gain, -12.0)); // the document's own value is not the moved one

	// An FX chain preset saved now loads with -12 dB.
	const Json savedChain = run(client, "channel.saveFxChainPreset", {{"channel", channel}, {"name", "Moved"}});
	REQUIRE(gnubase::test::waitForJob(client, savedChain.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const ObjectId targetChannel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const Json applied = run(client, "channel.loadFxChainPreset", {{"channel", targetChannel}, {"name", "Moved"}});
	const ObjectId fxSlot = applied.at("slots").at(0).at("id").get<ObjectId>();
	gnubase::test::waitForPlugin(client, fxSlot);
	CHECK(settles(targetChannel, pluginTarget(fxSlot, 1), -12.0));

	// A user preset saved now loads with -12 dB.
	const Json savedPreset = run(client, "plugin.savePreset", {{"slot", slot}, {"name", "Own"}});
	REQUIRE(gnubase::test::waitForJob(client, savedPreset.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const ObjectId presetSlot = run(client, "plugin.insert", {{"channel", targetChannel}, {"plugin", "test:gain"}})
									.at("slot")
									.at("id")
									.get<ObjectId>();
	gnubase::test::waitForPlugin(client, presetSlot);
	const Json loadedUser =
		run(client, "plugin.loadPreset", {{"slot", presetSlot}, {"name", "Own"}, {"source", "user"}});
	REQUIRE(gnubase::test::waitForJob(client, loadedUser.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(settles(targetChannel, pluginTarget(presetSlot, 1), -12.0));

	// Copied settings saved now paste with -12 dB.
	const ObjectId copySlot = run(client, "plugin.insert", {{"channel", targetChannel}, {"plugin", "test:gain"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, copySlot);
	const Json copied = run(client, "plugin.copySettings", {{"slot", slot}});
	REQUIRE(gnubase::test::waitForJob(client, copied.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const Json pasted = run(client, "plugin.pasteSettings", {{"slot", copySlot}});
	REQUIRE(gnubase::test::waitForJob(client, pasted.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(settles(targetChannel, pluginTarget(copySlot, 1), -12.0));
}

TEST_CASE("presets, copied settings and FX chain presets of a built-in effect keep an automated parameter's own value",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 2},
			{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
	const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, slot);
	const Json gain = pluginTarget(slot, 0);
	run(client, "parameter.set", {{"channel", channel}, {"target", gain}, {"value", -24.0}});
	const ObjectId lane =
		run(client, "automationLane.add", {{"track", track}, {"target", gain}}).at("lane").at("id").get<ObjectId>();
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 256}});
	const auto parameterValue = [&client](ObjectId on, const Json& target) -> std::optional<double>
	{
		const Result result = client.call("parameter.get", {{"channel", on}, {"target", target}});
		if (!result.ok())
			return std::nullopt;
		return result.value.at("parameter").at("value").get<double>();
	};
	const auto settles = [&](ObjectId on, const Json& target, double expected)
	{
		return until(
			[&]
			{
				const std::optional<double> value = parameterValue(on, target);
				return value && std::abs(*value - expected) < 1e-9;
			});
	};
	REQUIRE(settles(channel, gain, -24.0));

	const Json savedChain = run(client, "channel.saveFxChainPreset", {{"channel", channel}, {"name", "Moved"}});
	REQUIRE(gnubase::test::waitForJob(client, savedChain.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const ObjectId targetChannel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const Json applied = run(client, "channel.loadFxChainPreset", {{"channel", targetChannel}, {"name", "Moved"}});
	const ObjectId fxSlot = applied.at("slots").at(0).at("id").get<ObjectId>();
	gnubase::test::waitForPlugin(client, fxSlot);
	CHECK(settles(targetChannel, pluginTarget(fxSlot, 0), -24.0));

	const Json savedPreset = run(client, "plugin.savePreset", {{"slot", slot}, {"name", "Own"}});
	REQUIRE(gnubase::test::waitForJob(client, savedPreset.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const ObjectId presetSlot =
		run(client, "plugin.insert", {{"channel", targetChannel}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	gnubase::test::waitForPlugin(client, presetSlot);
	const Json loadedUser =
		run(client, "plugin.loadPreset", {{"slot", presetSlot}, {"name", "Own"}, {"source", "user"}});
	REQUIRE(gnubase::test::waitForJob(client, loadedUser.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(settles(targetChannel, pluginTarget(presetSlot, 0), -24.0));

	const ObjectId copySlot = run(client, "plugin.insert", {{"channel", targetChannel}, {"plugin", "builtin:gainPan"}})
								  .at("slot")
								  .at("id")
								  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, copySlot);
	const Json copied = run(client, "plugin.copySettings", {{"slot", slot}});
	REQUIRE(gnubase::test::waitForJob(client, copied.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const Json pasted = run(client, "plugin.pasteSettings", {{"slot", copySlot}});
	REQUIRE(gnubase::test::waitForJob(client, pasted.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(settles(targetChannel, pluginTarget(copySlot, 0), -24.0));
}

TEST_CASE("presets and copied settings of a hosted instrument keep an automated parameter's own value", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	engine.pluginHosts().setLaunchTimeout(std::chrono::seconds(60));
	Client client(engine);
	REQUIRE(engine.pluginHosts().load({"test:synth", "", "GNUbase"}).get() != nullptr);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 2}});
	const auto parameterValue = [&client](ObjectId on, const Json& target) -> std::optional<double>
	{
		const Result result = client.call("parameter.get", {{"channel", on}, {"target", target}});
		if (!result.ok())
			return std::nullopt;
		return result.value.at("parameter").at("value").get<double>();
	};
	const auto settles = [&](ObjectId on, const Json& target, double expected)
	{
		return until(
			[&]
			{
				const std::optional<double> value = parameterValue(on, target);
				return value && std::abs(*value - expected) < 1e-9;
			});
	};
	const auto instrumentChannel = [&](ObjectId* track = nullptr)
	{
		const Json added = run(client, "track.add", {{"type", "instrument"}});
		const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
		if (track != nullptr)
			*track = added.at("track").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
		run(client, "audio.updatePlugins");
		engine.pluginHosts().run([] {}).get();
		run(client, "audio.updatePlugins");
		return channel;
	};
	ObjectId trackId = 0;
	const ObjectId channel = instrumentChannel(&trackId);
	const Json volume = {{"type", "instrument"}, {"parameter", 1}};
	REQUIRE(settles(channel, volume, -12.0));
	run(client, "parameter.set", {{"channel", channel}, {"target", volume}, {"value", -24.0}});
	const ObjectId lane =
		run(client, "automationLane.add", {{"track", trackId}, {"target", volume}}).at("lane").at("id").get<ObjectId>();
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -18.0}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 256}});
	REQUIRE(settles(channel, volume, -24.0));

	const ObjectId target = instrumentChannel();
	REQUIRE(settles(target, volume, -12.0));
	const Json copied = run(client, "plugin.copySettings", {{"slot", channel}});
	REQUIRE(gnubase::test::waitForJob(client, copied.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const Json pasted = run(client, "plugin.pasteSettings", {{"slot", target}});
	REQUIRE(gnubase::test::waitForJob(client, pasted.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(settles(target, volume, -24.0));

	const Json savedPreset = run(client, "plugin.savePreset", {{"slot", channel}, {"name", "Own"}});
	REQUIRE(gnubase::test::waitForJob(client, savedPreset.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const ObjectId presetChannel = instrumentChannel();
	REQUIRE(settles(presetChannel, volume, -12.0));
	const Json loadedUser =
		run(client, "plugin.loadPreset", {{"slot", presetChannel}, {"name", "Own"}, {"source", "user"}});
	REQUIRE(gnubase::test::waitForJob(client, loadedUser.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(settles(presetChannel, volume, -24.0));
}

namespace
{
	// A LivePlugin as an effect on an audio track, with the dummy device running in simulated real time.
	struct LiveSession
	{
		explicit LiveSession(const std::filesystem::path& settings) : engine(gnubase::audio::makeBackends(), settings)
		{
			engine.setRenderPluginFactory(
				[control = control](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
				{
					if (plugin != "test:live")
						return std::unique_ptr<gnubase::plugin::Plugin>();
					return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<LivePlugin>(control));
				});
			gnubase::plugin::Descriptor descriptor;
			descriptor.id = "test:live";
			descriptor.format = "test";
			descriptor.formatId = "org.gnubase.test.live";
			descriptor.name = "GNUbase Test Live";
			descriptor.vendor = "GNUbase";
			descriptor.version = "1";
			descriptor.features = {"audio-effect"};
			engine.pluginManager().noteLoaded({"test:live", "", "GNUbase"}, descriptor);
			run(client, "audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 4},
					{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
			const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
			slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:live"}})
					   .at("slot")
					   .at("id")
					   .get<ObjectId>();
			gnubase::test::waitForPlugin(client, slot);
			run(client, "audio.start");
			target = pluginTarget(slot, LivePlugin::g_gain);
		}

		double live() const { return control->liveValue.load(std::memory_order_relaxed); }

		Engine engine;
		std::shared_ptr<PresetControl> control = std::make_shared<PresetControl>();
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId slot = 0;
		Json target;
	};
}

TEST_CASE("a preset saved while the audio device runs holds a moved parameter's own value", "[integration]")
{
	const gnubase::test::TempDir dir;
	LiveSession session(dir.path() / "settings");
	Client& client = session.client;
	run(client, "parameter.set", {{"channel", session.channel}, {"target", session.target}, {"value", -12.0}});
	REQUIRE(until([&] { return std::abs(session.live() - (-12.0)) < 1e-9; }));

	SECTION("a macro")
	{
		const ObjectId modulator = run(
			client, "modulator.add", {{"track", session.track}, {"type", "macro"}, {"parameters", {{"value", 1.0}}}})
									   .at("modulator")
									   .at("id")
									   .get<ObjectId>();
		run(client, "modulator.connect", {{"modulator", modulator}, {"target", session.target}, {"depth", 0.25}});
		REQUIRE(until([&] { return std::abs(session.live() - 6.0) < 1e-6; }));
		const Json saved = run(client, "plugin.savePreset", {{"slot", session.slot}, {"name", "Macro"}});
		REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
		CHECK(std::abs(session.control->savedValue.load(std::memory_order_relaxed) - (-12.0)) < 1e-9);
	}
	SECTION("a flat automation lane")
	{
		const ObjectId lane = run(client, "automationLane.add", {{"track", session.track}, {"target", session.target}})
								  .at("lane")
								  .at("id")
								  .get<ObjectId>();
		run(client, "automationPoint.add",
			{{"lane", lane}, {"points", {{{"position", 0}, {"value", 6.0}, {"shape", "step"}}}}});
		run(client, "transport.play");
		REQUIRE(until([&] { return std::abs(session.live() - 6.0) < 1e-6; }));
		const Json saved = run(client, "plugin.savePreset", {{"slot", session.slot}, {"name", "Lane"}});
		REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
		CHECK(std::abs(session.control->savedValue.load(std::memory_order_relaxed) - (-12.0)) < 1e-9);
	}
}

TEST_CASE("a lane step during a preset save gives the plugin the stepped value afterwards", "[integration]")
{
	const gnubase::test::TempDir dir;
	LiveSession session(dir.path() / "settings");
	Client& client = session.client;
	run(client, "parameter.set", {{"channel", session.channel}, {"target", session.target}, {"value", -12.0}});
	REQUIRE(until([&] { return std::abs(session.live() - (-12.0)) < 1e-9; }));
	const ObjectId lane = run(client, "automationLane.add", {{"track", session.track}, {"target", session.target}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
					{{"position", 24000}, {"value", -20.0}, {"shape", "step"}}}}});
	run(client, "transport.play");
	REQUIRE(until([&] { return std::abs(session.live() - (-6.0)) < 1e-9; }));

	session.control->blockSave.store(true);
	const Json saving = run(client, "plugin.savePreset", {{"slot", session.slot}, {"name", "Stepped"}});
	REQUIRE(waitFor(session.control, &PresetControl::saveEntered));
	REQUIRE(until([&] { return run(client, "transport.get").at("position").get<int64_t>() > 24000 + 256; }));
	{
		const std::scoped_lock lock(session.control->mutex);
		session.control->releaseSave = true;
	}
	session.control->changed.notify_all();
	REQUIRE(gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(std::abs(session.control->savedValue.load(std::memory_order_relaxed) - (-12.0)) < 1e-9);
	REQUIRE(until([&] { return std::abs(session.live() - (-20.0)) < 1e-9; }));
}
