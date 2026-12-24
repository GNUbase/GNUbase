// SPDX-License-Identifier: GPL-3.0-or-later
// Jobs that build on what an earlier one of the same slot or of the settings clipboard leaves (#3044): each chooses
// the preset or the copied settings when its turn comes, not when its command is called.
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "plugin/events.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::HeldJob;

namespace
{
	struct Failures
	{
		std::atomic<int> loads{0}; // how many preset loads from now on fail
		std::atomic<int> saves{0}; // how many saves for plugin.copySettings from now on fail
	};

	bool takeFailure(std::atomic<int>& failures)
	{
		int left = failures.load();
		while (left > 0)
			if (failures.compare_exchange_weak(left, left - 1))
				return true;
		return false;
	}

	// One parameter, Gain, which its state holds. test:gain has the presets One, Two and Three, which set it to their
	// number; other ids have none.
	class StepPlugin final : public gnubase::plugin::Plugin,
							 public gnubase::plugin::Params,
							 public gnubase::plugin::State,
							 public gnubase::plugin::Presets
	{
	public:
		StepPlugin(std::shared_ptr<Failures> failures, std::string id) : m_failures(std::move(failures))
		{
			m_descriptor.id = std::move(id);
			m_descriptor.format = "test";
			m_descriptor.name = "Step Test";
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
			for (const gnubase::plugin::Event& event : process.eventsIn)
				if (event.type == gnubase::plugin::EventType::ParamValue && event.param == 0)
					m_value.store(event.value);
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
			info.minimum = 0.0;
			info.maximum = 24.0;
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			if (param != 0)
				return false;
			value = m_value.load();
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
		bool saveState(std::vector<uint8_t>& data, gnubase::plugin::StateContext context) override
		{
			if (context == gnubase::plugin::StateContext::Duplicate && takeFailure(m_failures->saves))
				return false;
			const double value = m_value.load();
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
			m_value.store(value);
			return true;
		}

		// Presets
		std::vector<gnubase::plugin::PresetInfo> presets() override
		{
			std::vector<gnubase::plugin::PresetInfo> list;
			if (m_descriptor.id != "test:gain")
				return list;
			for (const char* name : {"One", "Two", "Three"})
			{
				gnubase::plugin::PresetInfo info;
				info.name = name;
				info.key = name;
				info.flags = gnubase::plugin::PresetInfo::Factory;
				list.push_back(std::move(info));
			}
			return list;
		}
		bool loadPreset(const gnubase::plugin::PresetInfo& preset) override
		{
			if (takeFailure(m_failures->loads))
				return false;
			if (preset.key == "One")
				m_value.store(1.0);
			else if (preset.key == "Two")
				m_value.store(2.0);
			else if (preset.key == "Three")
				m_value.store(3.0);
			else
				return false;
			return true;
		}

	private:
		gnubase::plugin::Descriptor m_descriptor;
		std::shared_ptr<Failures> m_failures;
		std::atomic<double> m_value{0.0};
	};

	struct Slots
	{
		gnubase::test::TempDir dir;
		std::shared_ptr<Failures> failures = std::make_shared<Failures>();
		Engine engine{gnubase::audio::makeBackends(), dir.path() / "settings"};
		Client client{engine};
		ObjectId channel = 0;

		Slots()
		{
			engine.setRenderPluginFactory(
				[failures = failures](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& /*host*/)
				{ return std::unique_ptr<gnubase::plugin::Plugin>(std::make_unique<StepPlugin>(failures, plugin)); });
			run("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
			note("test:gain", "audio-effect");
			note("test:plain", "audio-effect");
			note("test:synth", "instrument");
			note("test:other", "instrument");
			channel = run("track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		}

		// Makes the plugin known without a scan.
		void note(const std::string& id, const std::string& feature)
		{
			gnubase::plugin::Descriptor descriptor;
			descriptor.id = id;
			descriptor.format = "test";
			descriptor.formatId = "org.gnubase." + id;
			descriptor.name = id;
			descriptor.vendor = "GNUbase";
			descriptor.version = "1";
			descriptor.features = {feature};
			engine.pluginManager().noteLoaded({id, "", "GNUbase"}, descriptor);
		}

		Json run(const std::string& command, Json parameters = Json::object())
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string refused(const std::string& command, Json parameters)
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " succeeded: " << result.value.dump());
			REQUIRE(!result.ok());
			return result.error;
		}

		// A new slot whose plugin runs and whose presets are known.
		ObjectId insert(const std::string& plugin = "test:gain")
		{
			const Json added = run("plugin.insert", {{"channel", channel}, {"plugin", plugin}});
			const ObjectId slot = added.at("slot").at("id").get<ObjectId>();
			gnubase::test::waitForPlugin(client, slot);
			while (run("plugin.presets", {{"slot", slot}}).at("pending").get<bool>())
				REQUIRE(gnubase::test::waitForEvent(client, "plugin.presetsChanged").has_value());
			return slot;
		}

		double value(ObjectId slot)
		{
			const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
			const Json got = run("parameter.get", {{"channel", channel}, {"target", target}});
			return got.at("parameter").at("value").get<double>();
		}

		// Sets the value in the document and in the plugin, after what the plugin job thread has to do already.
		void set(ObjectId slot, double gain)
		{
			engine.pluginHosts().run([] {}).get();
			const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
			run("parameter.set", {{"channel", channel}, {"target", target}, {"value", gain}});
			run("audio.render", {{"frames", 64}});
		}

		uint64_t start(const std::string& command, ObjectId slot, Json parameters = Json::object())
		{
			parameters["slot"] = slot;
			return run(command, std::move(parameters)).at("job").at("id").get<uint64_t>();
		}

		uint64_t step(ObjectId slot, int direction = 1)
		{
			return start("plugin.stepPreset", slot, {{"direction", direction}});
		}

		uint64_t copy(ObjectId slot) { return start("plugin.copySettings", slot); }
		uint64_t paste(ObjectId slot) { return start("plugin.pasteSettings", slot); }

		// Waits for the job's end and checks its state; returns why it failed, if it did.
		std::string ends(uint64_t job, const std::string& state)
		{
			const Json done = gnubase::test::waitForJob(client, job);
			INFO(done.dump());
			CHECK(done.at("state") == state);
			return done.at("error").is_string() ? done.at("error").get<std::string>() : std::string();
		}

		int position() { return run("history.get").at("position").get<int>(); }
	};
}

TEST_CASE("plugin.stepPreset called before the earlier steps are done moves on by one preset each", "[integration]")
{
	Slots s;
	const ObjectId slot = s.insert();
	const int position = s.position();
	const auto steps = [&s, slot](const std::vector<int>& directions)
	{
		HeldJob held(s.engine, "plugin.stepPreset");
		std::vector<uint64_t> jobs;
		jobs.reserve(directions.size());
		for (const int direction : directions)
			jobs.push_back(s.step(slot, direction));
		REQUIRE(held.waitUntilHeld());
		CHECK(held.job() == jobs.front());
		REQUIRE(held.release());
		for (const uint64_t job : jobs)
			s.ends(job, "done");
	};

	SECTION("forward across the end, each an undo step of its own")
	{
		steps({1, 1, 1, 1});
		CHECK(s.value(slot) == 1.0);
		CHECK(s.position() == position + 4);
		for (const double before : {3.0, 2.0, 1.0, 0.0})
		{
			s.run("history.undo");
			CHECK(s.value(slot) == before);
		}
	}

	SECTION("backward across the start")
	{
		steps({-1, -1});
		CHECK(s.value(slot) == 2.0);
		steps({-1, -1});
		CHECK(s.value(slot) == 3.0);
	}

	SECTION("in both directions")
	{
		steps({1, 1, -1});
		CHECK(s.value(slot) == 1.0);
	}
}

TEST_CASE("plugin.stepPreset goes on from what the jobs before it left", "[integration]")
{
	Slots s;
	const ObjectId slot = s.insert();

	SECTION("a preset that is loaded")
	{
		HeldJob held(s.engine, "plugin.loadPreset");
		const uint64_t load = s.start("plugin.loadPreset", slot, {{"name", "Two"}, {"source", "plugin"}});
		const uint64_t step = s.step(slot);
		REQUIRE(held.waitUntilHeld());
		REQUIRE(held.release());
		s.ends(load, "done");
		s.ends(step, "done");
		CHECK(s.value(slot) == 3.0);
	}

	SECTION("a user preset that is saved, the last of the list")
	{
		s.set(slot, 9.0);
		HeldJob held(s.engine, "plugin.savePreset");
		const uint64_t save = s.start("plugin.savePreset", slot, {{"name", "Nine"}});
		REQUIRE(held.waitUntilHeld());
		s.set(slot, 5.0);
		const uint64_t step = s.step(slot, -1);
		REQUIRE(held.release());
		s.ends(save, "done");
		s.ends(step, "done");
		CHECK(s.value(slot) == 9.0);
	}

	SECTION("a load that fails leaves the current preset")
	{
		s.ends(s.step(slot), "done");
		const int position = s.position();
		s.failures->loads = 1;
		HeldJob held(s.engine, "plugin.stepPreset");
		const uint64_t first = s.step(slot);
		const uint64_t second = s.step(slot);
		const uint64_t third = s.step(slot);
		REQUIRE(held.waitUntilHeld());
		REQUIRE(held.release());
		CHECK_THAT(s.ends(first, "failed"), ContainsSubstring("cannot load the preset Two"));
		s.ends(second, "done");
		s.ends(third, "done");
		CHECK(s.value(slot) == 3.0);
		CHECK(s.position() == position + 2);
	}

	SECTION("a step cancelled before its turn loads nothing")
	{
		const int position = s.position();
		HeldJob held(s.engine, "plugin.stepPreset");
		const uint64_t first = s.step(slot);
		const uint64_t second = s.step(slot);
		const uint64_t third = s.step(slot);
		REQUIRE(held.waitUntilHeld());
		s.run("job.cancel", {{"job", second}});
		REQUIRE(held.release());
		s.ends(first, "done");
		s.ends(second, "cancelled");
		s.ends(third, "done");
		CHECK(s.value(slot) == 2.0);
		CHECK(s.position() == position + 2);
	}

	SECTION("a step cancelled while its preset loads still loads it")
	{
		HeldJob held(s.engine, "plugin.stepPreset");
		const uint64_t first = s.step(slot);
		const uint64_t second = s.step(slot);
		REQUIRE(held.waitUntilHeld());
		s.run("job.cancel", {{"job", first}});
		REQUIRE(held.release());
		s.ends(first, "done");
		s.ends(second, "done");
		CHECK(s.value(slot) == 2.0);
	}

	SECTION("another slot doesn't wait")
	{
		const ObjectId other = s.insert();
		HeldJob held(s.engine, "plugin.stepPreset");
		const uint64_t first = s.step(slot);
		REQUIRE(held.waitUntilHeld());
		s.ends(s.step(other), "done");
		s.ends(s.step(other), "done");
		CHECK(s.value(other) == 2.0);
		CHECK(held.held());
		REQUIRE(held.release());
		s.ends(first, "done");
		CHECK(s.value(slot) == 1.0);
	}

	SECTION("a slot removed meanwhile")
	{
		HeldJob held(s.engine, "plugin.stepPreset");
		const uint64_t first = s.step(slot);
		const uint64_t second = s.step(slot);
		REQUIRE(held.waitUntilHeld());
		s.run("plugin.remove", {{"slot", slot}});
		REQUIRE(held.release());
		CHECK_THAT(s.ends(first, "failed"), ContainsSubstring("no slot"));
		CHECK_THAT(s.ends(second, "failed"), ContainsSubstring("no slot"));
	}

	SECTION("a plugin without presets is refused at once, or by the job if it has to wait")
	{
		const ObjectId plain = s.insert("test:plain");
		CHECK_THAT(s.refused("plugin.stepPreset", {{"slot", plain}, {"direction", 1}}),
			ContainsSubstring("no presets to step through"));
		HeldJob held(s.engine, "plugin.copySettings");
		const uint64_t copy = s.copy(plain);
		const uint64_t step = s.step(plain);
		REQUIRE(held.waitUntilHeld());
		REQUIRE(held.release());
		s.ends(copy, "done");
		CHECK_THAT(s.ends(step, "failed"), ContainsSubstring("no presets to step through"));
	}
}

TEST_CASE("a step that waits fails when the slot gets another plugin meanwhile", "[integration]")
{
	Slots s;
	const Json added = s.run("track.add", {{"type", "instrument"}});
	const ObjectId slot = added.at("channel").at("id").get<ObjectId>();
	s.run("channel.set", {{"channel", slot}, {"instrument", "test:synth"}});
	s.run("audio.updatePlugins");
	s.engine.pluginHosts().run([] {}).get();
	s.run("audio.updatePlugins");

	HeldJob held(s.engine, "plugin.copySettings");
	const uint64_t copy = s.copy(slot);
	const uint64_t step = s.step(slot);
	REQUIRE(held.waitUntilHeld());
	s.run("channel.set", {{"channel", slot}, {"instrument", "test:other"}});
	REQUIRE(held.release());
	CHECK_THAT(s.ends(copy, "failed"), ContainsSubstring("the slot's plugin changed"));
	CHECK_THAT(s.ends(step, "failed"), ContainsSubstring("the slot's plugin changed"));
}

TEST_CASE("plugin.pasteSettings called before the copy is done pastes what that copy saves", "[integration]")
{
	Slots s;
	const ObjectId source = s.insert();
	const ObjectId target = s.insert();

	SECTION("with nothing copied before, onto the same slot and another one")
	{
		s.set(source, 4.0);
		HeldJob held(s.engine, "plugin.copySettings");
		const uint64_t copy = s.copy(source);
		REQUIRE(held.waitUntilHeld());
		s.set(source, 9.0);
		const int position = s.position();
		const uint64_t same = s.paste(source);
		const uint64_t other = s.paste(target);
		REQUIRE(held.release());
		s.ends(copy, "done");
		s.ends(same, "done");
		s.ends(other, "done");
		CHECK(s.value(source) == 4.0);
		CHECK(s.value(target) == 4.0);
		CHECK(s.position() == position + 2);
		s.run("history.undo");
		CHECK(s.value(target) == 0.0);
		CHECK(s.value(source) == 4.0);
		s.run("history.undo");
		CHECK(s.value(source) == 9.0);
	}

	SECTION("with older settings of the same plugin")
	{
		s.set(source, 7.0);
		s.ends(s.copy(source), "done");
		s.set(source, 4.0);
		HeldJob held(s.engine, "plugin.copySettings");
		const uint64_t copy = s.copy(source);
		REQUIRE(held.waitUntilHeld());
		const uint64_t paste = s.paste(target);

		SECTION("the copy is done")
		{
			REQUIRE(held.release());
			s.ends(copy, "done");
			s.ends(paste, "done");
			CHECK(s.value(target) == 4.0);
		}

		SECTION("a later copy doesn't replace them")
		{
			s.set(source, 8.0);
			const uint64_t later = s.copy(source);
			REQUIRE(held.release());
			s.ends(copy, "done");
			s.ends(paste, "done");
			s.ends(later, "done");
			CHECK(s.value(target) == 4.0);
			s.ends(s.paste(target), "done");
			CHECK(s.value(target) == 8.0);
		}

		SECTION("a cancelled copy leaves the older ones")
		{
			s.run("job.cancel", {{"job", copy}});
			REQUIRE(held.release());
			s.ends(copy, "cancelled");
			s.ends(paste, "done");
			CHECK(s.value(target) == 7.0);
		}
	}

	SECTION("a copy that fails")
	{
		const bool older = GENERATE(false, true);
		if (older)
		{
			s.set(source, 7.0);
			s.ends(s.copy(source), "done");
		}
		s.failures->saves = 1;
		HeldJob held(s.engine, "plugin.copySettings");
		const uint64_t copy = s.copy(source);
		const uint64_t paste = s.paste(target);
		REQUIRE(held.waitUntilHeld());
		REQUIRE(held.release());
		CHECK_THAT(s.ends(copy, "failed"), ContainsSubstring("cannot save its settings"));
		const std::string error = s.ends(paste, older ? "done" : "failed");
		CHECK_THAT(error, ContainsSubstring(older ? "" : "nothing copied"));
		CHECK(s.value(target) == (older ? 7.0 : 0.0));
	}

	SECTION("another plugin's settings")
	{
		const ObjectId plain = s.insert("test:plain");
		s.ends(s.copy(plain), "done");
		CHECK_THAT(s.refused("plugin.pasteSettings", {{"slot", target}}), ContainsSubstring("are for test:plain"));
		s.set(source, 4.0);
		HeldJob held(s.engine, "plugin.copySettings");
		const uint64_t copy = s.copy(source);
		const uint64_t fits = s.paste(target);
		const uint64_t other = s.paste(plain);
		REQUIRE(held.waitUntilHeld());
		REQUIRE(held.release());
		s.ends(copy, "done");
		s.ends(fits, "done");
		CHECK(s.value(target) == 4.0);
		CHECK_THAT(s.ends(other, "failed"), ContainsSubstring("the copied settings are for test:gain, not test:plain"));
	}
}
