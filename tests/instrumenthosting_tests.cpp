// SPDX-License-Identifier: GPL-3.0-or-later
// Instrument hosting (#73): an instrument track plays a third-party instrument through the plugin API, in the engine's
// process or in a plugin host process. Its notes come from the track's parts, sample-accurately, its main output plays
// on the track's channel, and its reported latency counts for delay compensation.
#include "engine/audio/sequencer.h"
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/graph/processor.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/slotinstances.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace gnubase::engine;
using gnubase::test::ticks;

#ifndef GNUBASE_NO_TEST_PLUGINS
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
#endif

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

TEST_CASE("a hosted instrument is initialized once", "[unit]")
{
	// The remote factory (HostManager::loadHere) creates the plugin already initialized; make() must not initialize it
	// again, or the host process keeps a second, orphaned instance whose listener points at a freed proxy (#73).
	class CountingPlugin final : public gnubase::plugin::Plugin
	{
	public:
		explicit CountingPlugin(std::shared_ptr<std::atomic<int>> inits) : m_inits(std::move(inits)) {}
		const gnubase::plugin::Descriptor& descriptor() const override
		{
			static const gnubase::plugin::Descriptor descriptor{
				"test:count", "test", "count", "Count", "GNUbase", "1", {"instrument"}};
			return descriptor;
		}
		bool init() override
		{
			m_inits->fetch_add(1);
			return true;
		}
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& /*process*/) noexcept override
		{
			return gnubase::plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view /*id*/) override { return nullptr; }

	private:
		std::shared_ptr<std::atomic<int>> m_inits;
	};

	const auto inits = std::make_shared<std::atomic<int>>(0);
	plugins::HostManager hosts;
	// The remote factory initializes the plugin it returns, as HostManager::loadHere does.
	const plugins::SlotInstances::RemoteFactory remote =
		[inits](
			const std::string& /*plugin*/, gnubase::plugin::Host& /*host*/) -> std::unique_ptr<gnubase::plugin::Plugin>
	{
		auto plugin = std::make_unique<CountingPlugin>(inits);
		plugin->init();
		return plugin;
	};
	plugins::SlotInstances slots(hosts, [] {}, [](uint64_t) { return true; }, {}, remote);
	RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:count";
	slots.update({{&slot, 2, true}}, 48000.0, 64);
	hosts.run([] {}).get(); // the plugin is made on the job thread
	CHECK(inits->load() == 1);
	CHECK(slots.status(1) == "active");
}

#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	constexpr int64_t g_frames = 57600; // 1.2 s at 48 kHz, with the notes' releases

	// Makes a test plugin known to the plugin manager, of a kind ("instrument" or "audio-effect"): channel.set and
	// track.add accept a plugin id only if the manager knows it and the selectors offer it (#73). The hosted renders
	// create it through a host process below; this registers it without one, as the host manager reports a plugin it
	// created.
	void registerTestPlugin(Engine& engine, const std::string& name, const std::string& kind)
	{
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = "test:" + name;
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test." + name;
		descriptor.name = "GNUbase Test " + name;
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {kind};
		engine.pluginManager().noteLoaded({"test:" + name, "", "GNUbase"}, descriptor);
	}

	void registerTestSynth(Engine& engine)
	{
		registerTestPlugin(engine, "synth", "instrument");
	}

	// Patient deadlines, so a host process a loaded CI machine doesn't run for a few milliseconds is never late and
	// the hosted blocks stay bit-identical to the in-process render (#950).
	void setPatientDeadlines(Engine& engine)
	{
		gnubase::plugin::remote::Deadlines patient;
		patient.realtimeMinimum = patient.offline;
		patient.realtimeMaximum = patient.offline;
		engine.pluginHosts().setDeadlines(patient);
	}

	// An instrument track playing the test synth, rendered offline in the engine's process (the tests' plugin factory)
	// or through a plugin host process, with the given number of processing threads. edit changes the project before
	// the render; with a roundTrip file the project is saved and loaded again before the render.
	std::vector<float> renderSynth(bool hosted, int threads, const std::string& mode = std::string(),
		const std::function<void(Client&, ObjectId)>& edit = {}, const std::filesystem::path& roundTrip = {})
	{
		Engine engine;
		Client client(engine);
		if (hosted)
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			setPatientDeadlines(engine);
			if (!mode.empty())
				run(client, "pluginhost.setMode", {{"mode", mode}});
		}
		else
		{
			engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
											  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
				{ return gnubase::testformat::createTestPlugin(plugin, host); });
		}
		registerTestSynth(engine);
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
		if (edit)
		{
			edit(client, channel);
			engine.pluginHosts().run([] {}).get();
			run(client, "audio.updatePlugins");
		}
		if (!roundTrip.empty())
		{
			run(client, "project.save", {{"path", roundTrip.u8string()}});
			run(client, "project.new");
			run(client, "project.load", {{"path", roundTrip.u8string()}});
			run(client, "audio.updatePlugins");
			engine.pluginHosts().run([] {}).get();
			run(client, "audio.updatePlugins");
		}
		run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", g_frames}});
		std::vector<float> samples = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", g_frames}})
										 .at("samples")
										 .get<std::vector<float>>();
		REQUIRE(samples.size() == static_cast<size_t>(g_frames));
		return samples;
	}

	Json volumeTarget(Client& client, ObjectId channel)
	{
		const Json listed = run(client, "parameter.list", {{"channel", channel}}).at("parameters");
		for (const Json& parameter : listed)
			if (parameter.at("name") == "Volume" && parameter.at("target").at("type") == "instrument")
				return parameter.at("target");
		throw std::runtime_error("the hosted instrument has no Volume parameter");
	}

	// TestPlugin's state blob: its magic, parameter count, then each parameter id and value.
	std::vector<uint8_t> synthState(double volumeDb, double releaseMs)
	{
		std::vector<uint8_t> bytes;
		const auto append = [&bytes](const auto& value)
		{
			const size_t at = bytes.size();
			bytes.resize(at + sizeof(value));
			std::memcpy(bytes.data() + at, &value, sizeof(value));
		};
		append(uint32_t{0x50544247U}); // "GBTP"
		append(uint32_t{2});
		append(uint32_t{1});
		append(volumeDb);
		append(uint32_t{2});
		append(releaseMs);
		return bytes;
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
	setPatientDeadlines(engine);
	registerTestSynth(engine);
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

TEST_CASE("a hosted instrument's parameters survive a project save and load and render the same", "[integration]")
{
	const gnubase::test::TempDir dir;
	const auto setVolume = [](Client& client, ObjectId channel)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", volumeTarget(client, channel)}, {"value", -24.0}});
	};
	for (const bool hosted : {false, true})
		for (const char* mode : {"", "shared", "perVendor", "perPlugin", "perInstance"})
		{
			if (!hosted && mode[0] != '\0')
				continue;
			CAPTURE(hosted, mode);
			const std::filesystem::path file = dir.path() / "instrument-parameters.dawproject";
			const std::vector<float> before = renderSynth(hosted, 1, std::string(mode), setVolume);
			const std::vector<float> after = renderSynth(hosted, 1, std::string(mode), setVolume, file);
			REQUIRE(audible(before));
			CHECK(after == before);
		}
}

TEST_CASE("a hosted instrument's state blob is saved, loaded and rendered in every hosting mode", "[integration]")
{
	const gnubase::test::TempDir dir;
	std::string file;
	{
		Engine engine;
		Client client(engine);
		registerTestSynth(engine);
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
		Project project = projectFromJson(run(client, "project.get"));
		project.channels.at(channel).instrumentState =
			std::make_shared<const std::vector<uint8_t>>(synthState(-24.0, 20.0));
		file = (dir.path() / "instrument-state.dawproject").u8string();
		saveDawProject(project, file, {});
	}
	const auto render = [&file](bool hosted, const std::string& mode)
	{
		Engine engine;
		Client client(engine);
		if (hosted)
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			setPatientDeadlines(engine);
			if (!mode.empty())
				run(client, "pluginhost.setMode", {{"mode", mode}});
		}
		else
		{
			engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/,
											  gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
				{ return gnubase::testformat::createTestPlugin(plugin, host); });
		}
		registerTestSynth(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 5}});
		run(client, "project.load", {{"path", file}});
		run(client, "audio.updatePlugins");
		engine.pluginHosts().run([] {}).get();
		run(client, "audio.updatePlugins");
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", g_frames}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", g_frames}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> expected = renderSynth(false, 1, std::string(),
		[](Client& client, ObjectId channel)
		{
			run(client, "parameter.set",
				{{"channel", channel}, {"target", volumeTarget(client, channel)}, {"value", -24.0}});
		});
	REQUIRE(audible(expected));
	for (const bool hosted : {false, true})
		for (const char* mode : {"", "shared", "perVendor", "perPlugin", "perInstance"})
		{
			if (!hosted && mode[0] != '\0')
				continue;
			CAPTURE(hosted, mode);
			const std::vector<float> rendered = render(hosted, mode);
			CHECK(rendered == expected);
		}
}

TEST_CASE("a hosted instrument's state is an instrument device's state file in the project container", "[unit]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "state.dawproject").u8string();
	const std::vector<uint8_t> state = synthState(-24.0, 20.0);
	ObjectId channel = 0;
	{
		Engine engine;
		Client client(engine);
		const Json track = run(client, "track.add", {{"type", "instrument"}});
		channel = track.at("channel").at("id").get<ObjectId>();
		Json project = run(client, "project.get");
		for (Json& each : project.at("channels"))
			if (each.at("id") == channel)
			{
				each["instrument"] = "clap:org.gnubase.test.synth";
				each["instrumentState"] = toBase64(state);
			}
		saveDawProject(projectFromJson(project), file, {});
	}
	const std::string path = "plugins/" + std::to_string(channel) + ".clap-preset";
	const std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	const auto saved = entries.find(path);
	REQUIRE(saved != entries.end());
	CHECK(std::vector<uint8_t>(saved->second.begin(), saved->second.end()) == state);
	const std::string xml = entries.at("project.xml");
	CHECK(xml.find("ClapPlugin") != std::string::npos);
	CHECK(xml.find("deviceRole=\"instrument\"") != std::string::npos);
	CHECK(xml.find("org.gnubase.test.synth") != std::string::npos);
	CHECK(xml.find("plugins/" + std::to_string(channel) + ".clap-preset") != std::string::npos);

	// A file without GNUbase's entry reads the instrument and its state from project.xml and the container.
	std::map<std::string, std::string> without = entries;
	REQUIRE(without.erase("gnubase.json") == 1);
	const std::string fromXml = (dir.path() / "from-xml.dawproject").u8string();
	gnubase::test::writeZip(fromXml, without);
	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", fromXml}});
	const Json project = run(client, "project.get");
	bool kept = false;
	for (const Json& each : project.at("channels"))
		if (each.at("id") == channel)
		{
			kept =
				each.at("instrument") == "clap:org.gnubase.test.synth" && each.at("instrumentState") == toBase64(state);
		}
	CHECK(kept);
}

TEST_CASE("channel.set and track.add refuse plugin instruments the selectors don't offer", "[integration]")
{
	// A plugin instrument id must be known, an instrument and offered, as plugin.insert requires; an unknown id would
	// start a host process just to fail, and nothing reports a silent instrument slot (#73).
	Engine engine;
	Client client(engine);
	registerTestPlugin(engine, "synth", "instrument");
	registerTestPlugin(engine, "gain", "audio-effect");
	const ObjectId channel = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
	const auto set = [&](const std::string& instrument)
	{ return client.call("channel.set", {{"channel", channel}, {"instrument", instrument}}); };
	// Neither a built-in nor a plugin id.
	CHECK(!set("foobar").ok());
	// An unknown plugin id.
	const Result unknown = set("test:nonexistent");
	CHECK(!unknown.ok());
	CHECK(unknown.error.find("no plugin") != std::string::npos);
	// A known effect, not an instrument.
	const Result effect = set("test:gain");
	CHECK(!effect.ok());
	CHECK(effect.error.find("not an instrument") != std::string::npos);
	// A hidden instrument.
	run(client, "plugins.setHidden", {{"plugin", "test:synth"}, {"hidden", true}});
	const Result hidden = set("test:synth");
	CHECK(!hidden.ok());
	CHECK(hidden.error.find("hidden") != std::string::npos);
	// track.add refuses an unknown plugin instrument too.
	CHECK(!client.call("track.add", {{"type", "rackInstrument"}, {"instrument", "test:nonexistent"}}).ok());
	// In the safe mode, where third-party plugins are deactivated, even a known instrument is refused.
	engine.pluginHosts().setDeactivated(true);
	const Result deactivated = set("test:synth");
	CHECK(!deactivated.ok());
	CHECK(deactivated.error.find("deactivated") != std::string::npos);
}

TEST_CASE("instrument.createRack accepts a plugin instrument the selectors offer", "[integration]")
{
	// Add Rack Instrument offers plugin instruments, so the command makes a return for one and names it after the
	// plugin when no name is given (#73).
	Engine engine;
	Client client(engine);
	registerTestSynth(engine);
	registerTestPlugin(engine, "gain", "audio-effect");
	const Json rack = run(client, "instrument.createRack", {{"instrument", "test:synth"}});
	CHECK(rack.at("track").at("type") == "rackInstrument");
	CHECK(rack.at("track").at("name") == "GNUbase Test synth");
	CHECK(rack.at("channel").at("instrument") == "test:synth");
	CHECK(rack.at("channel").at("instrumentActive") == true);
	CHECK(rack.at("midiTrack") != 0);
	// An effect, an unknown plugin and a hidden instrument are refused, as in channel.set.
	CHECK(!client.call("instrument.createRack", {{"instrument", "test:gain"}}).ok());
	CHECK(!client.call("instrument.createRack", {{"instrument", "test:nonexistent"}}).ok());
	run(client, "plugins.setHidden", {{"plugin", "test:synth"}, {"hidden", true}});
	CHECK(!client.call("instrument.createRack", {{"instrument", "test:synth"}}).ok());
}

TEST_CASE("loading a project keeps a plugin instrument id", "[integration]")
{
	// A plugin instrument survives a save and load round trip: the file keeps the id, and loading doesn't clear it the
	// way it clears a built-in this build doesn't have (#73).
	const gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	registerTestSynth(engine);
	const ObjectId channel = run(client, "track.add", {{"type", "instrument"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
	const std::string file = (dir.path() / "instrument.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json project = run(client, "project.get");
	bool kept = false;
	for (const Json& loaded : project.at("channels"))
		if (loaded.value("instrument", std::string()) == "test:synth")
			kept = true;
	CHECK(kept);
}

// An instrument track playing the test synth through a host process, set up for the export and freeze tests: they
// render it with mixdown.export's private render, which makes the plugin through the remote factory (#73).
namespace
{
	struct HostedSong
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;

		HostedSong()
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			setPatientDeadlines(engine);
			registerTestSynth(engine);
			run(client, "audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 2}});
			const Json added = run(client, "track.add", {{"type", "instrument"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
			const ObjectId part =
				run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", ticks(24000)}})
					.at("part")
					.at("id")
					.get<ObjectId>();
			run(client, "note.add",
				{{"part", part},
					{"notes",
						{{{"position", 0}, {"length", ticks(12000)}, {"pitch", 60}, {"velocity", 1.0}},
							{{"position", ticks(12000)}, {"length", ticks(12000)}, {"pitch", 64},
								{"velocity", 1.0}}}}});
			run(client, "audio.updatePlugins");
			engine.pluginHosts().run([] {}).get();
			run(client, "audio.updatePlugins");
		}

		// The samples of an exported or frozen file.
		static std::vector<float> read(const std::string& path)
		{
			const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
			const AudioFileInfo& info = reader->info();
			std::vector<float> samples(static_cast<size_t>(info.frames * info.channels));
			REQUIRE(reader->read(samples.data(), static_cast<size_t>(info.frames)) == static_cast<size_t>(info.frames));
			return samples;
		}
	};
}

TEST_CASE("a hosted instrument compares and copies its A/B settings through the plugin host", "[integration]")
{
	HostedSong song;
	Client& client = song.client;
	const ObjectId channel = song.channel;
	const Json target = volumeTarget(client, channel);
	const auto volume = [&]
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", target}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const auto set = [&](double value)
	{ run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", value}}); };
	const auto finish = [&](const char* command)
	{
		const Json started = run(client, command, {{"slot", channel}});
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result").at("channel").at("settingsB").get<bool>();
	};
	set(-18.0);
	CHECK(finish("plugin.compare"));
	CHECK(volume() == -18.0);
	set(-36.0);
	CHECK_FALSE(finish("plugin.compare"));
	CHECK(volume() == -18.0);
	run(client, "history.undo");
	CHECK(volume() == -36.0);
	run(client, "history.redo");
	CHECK(volume() == -18.0);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "banks.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	song.engine.pluginHosts().run([] {}).get();
	run(client, "audio.updatePlugins");
	CHECK(finish("plugin.compare"));
	CHECK(volume() == -36.0);
	CHECK(finish("plugin.applyCompare"));
	CHECK_FALSE(finish("plugin.compare"));
	CHECK(volume() == -36.0);
}

TEST_CASE("exporting a hosted instrument track renders the plugin through the remote factory", "[integration]")
{
	HostedSong song;
	const gnubase::test::TempDir folder;
	const Json exported = run(song.client, "mixdown.export",
		{{"folder", folder.path().u8string()}, {"name", "export"}, {"start", 0}, {"end", 24000},
			{"sampleFormat", "float32"}});
	const Json job = gnubase::test::waitForJob(song.client, exported.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json files = job.at("result").at("files");
	REQUIRE(files.size() == 1);
	// The private render made the instrument through the remote factory and required it active, so the export is the
	// synth, not silence (#73).
	CHECK(audible(HostedSong::read(files.at(0).at("path").get<std::string>())));
}

namespace
{
	// The test format's instrument with three outputs on an instrument track named Kit, which plays a steady tone from
	// frame 0 on, 128 samples late. Its further outputs play it at a half ("Bass", stereo) and at minus a quarter
	// ("Click", mono), once they are active. With rack it is a rack instrument in a folder that a MIDI track plays.
	struct MultiOutputSong
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId folder = 0;      // the rack instrument's
		ObjectId midi = 0;        // the channel of the MIDI track that plays the rack instrument
		int64_t played = 0;       // frames rendered so far
		int64_t silentOffset = 0; // the record offset without the instrument in the graph

		explicit MultiOutputSong(bool hosted, const std::string& plugin = "multioutput", bool rack = false,
			const std::filesystem::path& settings = {})
			: engine(gnubase::audio::makeBackends(), settings)
		{
			if (hosted)
			{
				engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
				setPatientDeadlines(engine);
			}
			else
			{
				engine.setRenderPluginFactory(
					[](const std::string& plugin, uint32_t /*channels*/,
						gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
					{ return gnubase::testformat::createTestPlugin(plugin, host); });
			}
			registerTestPlugin(engine, plugin, "instrument");
			run(client, "audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 10}});
			silentOffset = recordOffset();
			const Json added = rack
				? run(client, "instrument.createRack", {{"instrument", "test:" + plugin}, {"name", "Kit"}})
				: run(client, "track.add", {{"type", "instrument"}, {"name", "Kit"}, {"instrument", "test:" + plugin}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			ObjectId notes = track;
			if (rack)
			{
				folder = added.at("folder").get<ObjectId>();
				notes = added.at("midiTrack").get<ObjectId>();
				midi = trackOf(notes).at("channel").get<ObjectId>();
			}
			const ObjectId part =
				run(client, "midiPart.add", {{"track", notes}, {"position", 0}, {"length", ticks(24000)}})
					.at("part")
					.at("id")
					.get<ObjectId>();
			run(client, "note.add",
				{{"part", part},
					{"notes", {{{"position", 0}, {"length", ticks(24000)}, {"pitch", 60}, {"velocity", 1.0}}}}});
		}

		// Waits until the graph plays the instrument as the project has it now. A new instrument's job is queued when
		// updatePlugins returns, but one that switches its outputs leaves the graph first, and a thread of the
		// engine's own queues the job that activates it again. The instrument's latency on the way to the main mix,
		// which the record offset includes, tells when it is back in the graph. latency is the
		// one to wait for when the instrument was in the graph with another one.
		void settle(std::optional<int64_t> latency = std::nullopt)
		{
			const auto settled = [&]
			{
				const int64_t now = recordOffset() - silentOffset;
				return latency ? now == *latency : now != 0;
			};
			run(client, "audio.updatePlugins");
			engine.pluginHosts().run([] {}).get();
			run(client, "audio.updatePlugins");
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (!settled() && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				run(client, "audio.updatePlugins");
			}
			REQUIRE(settled());
		}

		int64_t recordOffset() { return run(client, "audio.get").at("device").at("recordOffset").get<int64_t>(); }

		Json trackOf(ObjectId id)
		{
			const Json project = run(client, "project.get");
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == id)
					return each;
			throw std::runtime_error("no such track");
		}

		Json channelOf(ObjectId id)
		{
			const Json project = run(client, "project.get");
			for (const Json& each : project.at("channels"))
				if (each.at("id") == id)
					return each;
			throw std::runtime_error("no such channel");
		}

		// Activates an output; the id of the return that plays it.
		ObjectId activate(int output, bool active = true)
		{
			const Json result = run(
				client, "instrument.setOutputActive", {{"channel", channel}, {"output", output}, {"active", active}});
			settle();
			return result.at("channel").get<ObjectId>();
		}

		std::string refuse(const std::string& command, const Json& parameters)
		{
			const Result result = client.call(command, parameters);
			CHECK_FALSE(result.ok());
			return result.error;
		}

		void mute(ObjectId id, bool on) { run(client, "channel.set", {{"channel", id}, {"mute", on}}); }
		void solo(ObjectId id, bool on) { run(client, "channel.set", {{"channel", id}, {"solo", on}}); }

		// The left output channel from the project start, after letting the previous play fade out. A capture can
		// skip the live path's latency to compare it with a freeze file, which is already aligned to the timeline.
		std::vector<float> play(int64_t skipLatency = 0)
		{
			constexpr int64_t frames = 4800;
			run(client, "audio.render", {{"frames", frames}});
			played += frames;
			run(client, "transport.locate", {{"position", 0}});
			run(client, "transport.play");
			run(client, "audio.render", {{"frames", frames + skipLatency}});
			run(client, "transport.stop");
			std::vector<float> samples =
				run(client, "audio.capture", {{"channel", 0}, {"start", played + skipLatency}, {"frames", frames}})
					.at("samples")
					.get<std::vector<float>>();
			REQUIRE(samples.size() == frames);
			played += frames + skipLatency;
			return samples;
		}
	};
}

TEST_CASE("a hosted instrument's active outputs play on rack returns of their own", "[integration]")
{
	const bool hosted = GENERATE(false, true);
	CAPTURE(hosted);
	MultiOutputSong song(hosted);
	Client& client = song.client;
	song.settle();
	const Json outputs = run(client, "instrument.outputs", {{"channel", song.channel}}).at("outputs");
	REQUIRE(outputs.size() == 3);
	CHECK(outputs.at(0).at("main") == true);
	CHECK(outputs.at(1) == Json{{"output", 1}, {"name", "Bass"}, {"channels", 2}, {"main", false}, {"return", 0}});
	CHECK(outputs.at(2) == Json{{"output", 2}, {"name", "Click"}, {"channels", 1}, {"main", false}, {"return", 0}});
	const std::vector<float> alone = song.play();
	CHECK(alone[127] == 0.0f);
	CHECK(alone[128] == 0.25f);

	const size_t steps = run(client, "history.get").at("steps").size();
	const ObjectId bass = song.activate(1);
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Activate instrument output");
	const ObjectId click = song.activate(2);
	CHECK(song.activate(1) == bass); // it is active already
	const Json listed = run(client, "instrument.outputs", {{"channel", song.channel}}).at("outputs");
	CHECK(listed.at(1).at("return") == bass);
	CHECK(listed.at(2).at("return") == click);
	const auto channelOf = [&client](ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return channel;
		return Json();
	};
	CHECK(channelOf(bass).at("format") == "stereo");
	CHECK(channelOf(click).at("format") == "mono");
	CHECK(channelOf(click).at("instrumentOutput") == Json{{"channel", song.channel}, {"output", 2}});
	const Json tracks = run(client, "project.get").at("tracks");
	REQUIRE(tracks.size() == 3);
	CHECK(tracks.at(1).at("name") == "Kit Click"); // each goes right after the instrument
	CHECK(tracks.at(1).at("type") == "rackInstrument");
	CHECK(tracks.at(2).at("name") == "Kit Bass");

	// Each return plays its output, on its own fader and at the same frame as the instrument's channel.
	const std::vector<float> all = song.play();
	song.mute(song.channel, true);
	song.mute(click, true);
	const std::vector<float> bassOnly = song.play();
	CHECK(bassOnly[127] == 0.0f);
	CHECK(bassOnly[128] == 0.125f);
	CHECK(bassOnly[4000] == 0.125f);
	song.mute(click, false);
	song.mute(bass, true);
	const std::vector<float> clickOnly = song.play();
	CHECK(clickOnly[127] == 0.0f);
	CHECK(clickOnly[128] < -0.01f);
	song.mute(song.channel, false);
	song.mute(bass, false);
	CHECK(std::abs(all[4000] - (alone[4000] + bassOnly[4000] + clickOnly[4000])) < 1e-6f);
	// Any number of threads plays the same.
	run(client, "audio.setProcessing", {{"multiProcessing", true}, {"threads", 8}});
	CHECK(song.play() == all);

	// The returns are saved with the project and play again after loading it, and so does an export of one alone.
	const gnubase::test::TempDir folder;
	const std::string file = (folder.path() / "kit.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	song.settle();
	CHECK(channelOf(bass).at("instrumentOutput") == Json{{"channel", song.channel}, {"output", 1}});
	CHECK(song.play() == all);
	const Json exported = run(client, "mixdown.export",
		{{"folder", folder.path().u8string()}, {"name", "bass"}, {"start", 0}, {"end", 4800}, {"channels", {bass}},
			{"sampleFormat", "float32"}});
	const Json job = gnubase::test::waitForJob(client, exported.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const std::vector<float> written =
		HostedSong::read(job.at("result").at("files").at(0).at("path").get<std::string>());
	REQUIRE(written.size() == 9600);
	CHECK(written[8000] == 0.125f);
}

TEST_CASE("an instrument's complete signal path file leaves its returns to their own files", "[integration]")
{
	// Reference manual p. 1484: the file has the channel's own path to the output channel, and a return is a channel
	// of its own, so the files add up to the mix.
	MultiOutputSong song(false);
	song.settle();
	const ObjectId bass = song.activate(1);
	const gnubase::test::TempDir folder;
	const auto exported = [&](const std::string& name, const Json& more)
	{
		Json parameters = {{"folder", folder.path().u8string()}, {"name", name}, {"start", 0}, {"end", 4800},
			{"sampleFormat", "float32"}};
		parameters.update(more);
		const Json started = run(song.client, "mixdown.export", parameters);
		const Json job = gnubase::test::waitForJob(song.client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		std::vector<std::vector<float>> files;
		for (const Json& file : job.at("result").at("files"))
			files.push_back(HostedSong::read(file.at("path").get<std::string>()));
		return files;
	};
	const std::vector<std::vector<float>> mix = exported("mix", Json::object());
	REQUIRE(mix.size() == 1);
	REQUIRE(mix[0].size() == 9600);
	const std::string processing = GENERATE("completeSignalPath", "completeSignalPathMasterFx");
	CAPTURE(processing);
	const std::vector<std::vector<float>> files =
		exported("path", {{"channels", {song.channel, bass}}, {"processing", processing}});
	REQUIRE(files.size() == 2);
	REQUIRE(files[0].size() == mix[0].size());
	REQUIRE(files[1].size() == mix[0].size());
	CHECK(files[0][8000] == 0.25f); // frame 4000
	CHECK(files[1][8000] == 0.125f);
	std::vector<float> sum = files[0];
	for (size_t i = 0; i < sum.size(); ++i)
		sum[i] += files[1][i];
	CHECK(sum == mix[0]);
}

TEST_CASE("a hosted instrument's outputs are checked, undone, deactivated and disconnected", "[integration]")
{
	MultiOutputSong song(false);
	Client& client = song.client;
	const auto output = [&song](int index)
	{ return Json{{"channel", song.channel}, {"output", index}, {"active", true}}; };
	song.settle();
	const std::vector<float> alone = song.play();
	CHECK(song.refuse("instrument.setOutputActive", output(0)).find("main output") != std::string::npos);
	CHECK(song.refuse("instrument.setOutputActive", output(3)).find("no output 3") != std::string::npos);

	const ObjectId bass = song.activate(1);
	CHECK(song.play() != alone);
	// The return plays that output only: it loads no instrument, takes no MIDI and feeds nothing that comes back.
	CHECK(song.refuse("channel.set", {{"channel", bass}, {"instrument", "test:multioutput"}})
			  .find("output of another instrument") != std::string::npos);
	const ObjectId midi = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	song.refuse("channel.set", {{"channel", midi}, {"output", bass}});
	const Json loop = {{{"channel", bass}}};
	CHECK(song.refuse("instrument.setSideChain", {{"channel", song.channel}, {"sideChain", loop}}).find("loop") !=
		std::string::npos);
	CHECK(song.refuse("channel.set", {{"channel", bass}, {"output", song.channel}}).find("loop") != std::string::npos);
	// Deactivating removes the return, and undo and redo follow it.
	CHECK(song.activate(1, false) == 0);
	CHECK(song.play() == alone);
	run(client, "history.undo");
	song.settle();
	CHECK(song.play() != alone);
	run(client, "history.redo");
	song.settle();
	CHECK(song.play() == alone);

	// Without its instrument, a return is an unloaded one.
	const ObjectId click = song.activate(2);
	run(client, "track.remove", {{"track", song.track}});
	const Json channels = run(client, "project.get").at("channels");
	const auto left = std::find_if(
		channels.begin(), channels.end(), [click](const Json& channel) { return channel.at("id") == click; });
	REQUIRE(left != channels.end());
	CHECK_FALSE(left->contains("instrumentOutput"));
}

TEST_CASE("freezing a hosted instrument renders each active output and keeps its return controls live", "[integration]")
{
	const bool rack = GENERATE(true, false);
	const bool inserts = GENERATE(true, false);
	CAPTURE(rack, inserts);
	const gnubase::test::TempDir dir;
	MultiOutputSong song(false, "multioutput", rack, dir.path() / "settings");
	Client& client = song.client;
	song.settle();
	const ObjectId bass = song.activate(1);
	const ObjectId click = song.activate(2);
	const ObjectId bassTrack = song.channelOf(bass).at("track").get<ObjectId>();
	const ObjectId clickTrack = song.channelOf(click).at("track").get<ObjectId>();
	const auto tracks = {song.track, bassTrack, clickTrack};
	const auto frozen = [&](ObjectId track) { return song.trackOf(track).at("frozen"); };
	run(client, "channel.set", {{"channel", bass}, {"pre", {{"gain", -6.0}}}});
	const int64_t latency = song.recordOffset() - song.silentOffset;
	REQUIRE(latency > 0);
	const auto before = song.play(latency);
	song.solo(bass, true);
	const auto solo = song.play(latency);
	song.solo(bass, false);
	REQUIRE(audible(solo));
	const std::string path = (dir.path() / "outputs.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	const Json started =
		run(client, "track.freeze", {{"tracks", {song.track, bassTrack}}, {"tail", 0}, {"includeInserts", inserts}});
	const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
	INFO(job.at("error").dump());
	REQUIRE(job.at("state") == "done");
	REQUIRE(job.at("result").at("tracks").size() == tracks.size());
	std::vector<std::string> paths;
	for (const ObjectId track : tracks)
	{
		const Json state = frozen(track);
		REQUIRE(state.is_object());
		CHECK(state.at("inserts") == inserts);
		paths.push_back(state.at("path").get<std::string>());
		CHECK(audible(HostedSong::read(paths.back())));
	}
	std::sort(paths.begin(), paths.end());
	CHECK(std::adjacent_find(paths.begin(), paths.end()) == paths.end());
	CHECK(song.play() == before);
	song.solo(bass, true);
	CHECK(song.play() == solo);
	song.solo(bass, false);
	song.solo(song.channel, true);
	CHECK(song.play() == before);
	song.solo(song.channel, false);
	song.mute(bass, true);
	CHECK(song.play() != before);
	song.mute(bass, false);

	run(client, "project.save", {{"path", path}});
	run(client, "project.load", {{"path", path}});
	CHECK(song.play() == before);
	run(client, "track.unfreeze", {{"tracks", {bassTrack}}});
	for (const ObjectId track : tracks)
		CHECK(frozen(track).is_null());
	song.settle();
	CHECK(song.play(latency) == before);
	run(client, "history.undo");
	CHECK(song.play() == before);
	for (const ObjectId track : tracks)
		CHECK(!frozen(track).is_null());
}

TEST_CASE("a return refuses a track preset with an instrument and keeps its output with one without", "[integration]")
{
	const gnubase::test::TempDir dir;
	MultiOutputSong song(false, "multioutput", false, dir.path() / "settings");
	Client& client = song.client;
	song.settle();
	const ObjectId bass = song.activate(1);
	const Json connected = song.channelOf(bass);
	const ObjectId bassTrack = connected.at("track").get<ObjectId>();

	// track.savePreset and track.export refuse rack returns, but a project in the presets' folder is a preset too.
	std::filesystem::create_directories(dir.path() / "settings" / "Track Presets");
	const auto savePreset = [&dir](const std::string& name, const std::string& instrument)
	{
		Engine engine;
		registerTestPlugin(engine, "multioutput", "instrument");
		Client other{engine};
		const ObjectId channel =
			run(other, "track.add", {{"type", "rackInstrument"}}).at("channel").at("id").get<ObjectId>();
		run(other, "channel.set", {{"channel", channel}, {"instrument", instrument}, {"volume", 0.5}});
		const std::filesystem::path file = dir.path() / "settings" / "Track Presets" / (name + ".dawproject");
		run(other, "project.save", {{"path", file.u8string()}});
	};
	savePreset("Instrument", "test:multioutput");
	savePreset("Sound", "");

	CHECK(song.refuse("track.loadPreset", {{"tracks", {bassTrack}}, {"name", "Instrument"}})
			  .find("output of another instrument") != std::string::npos);
	CHECK(song.channelOf(bass) == connected);

	run(client, "track.loadPreset", {{"tracks", {bassTrack}}, {"name", "Sound"}});
	CHECK(song.channelOf(bass).at("volume") == 0.5);
	CHECK(song.channelOf(bass).at("instrumentOutput") == connected.at("instrumentOutput"));
}

TEST_CASE("deactivating a hosted instrument silences its outputs and preserves both settings banks", "[integration]")
{
	const bool rack = GENERATE(false, true);
	CAPTURE(rack);
	MultiOutputSong song(false, "multioutput", rack);
	song.settle();
	const ObjectId bass = song.activate(1);
	const Json target = {{"type", "instrument"}, {"parameter", 1}};
	const auto compare = [&]
	{
		const Json started = run(song.client, "plugin.compare", {{"slot", song.channel}});
		const Json job = gnubase::test::waitForJob(song.client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result").at("channel").at("settingsB").get<bool>();
	};
	const auto setActive = [&](bool active)
	{ return run(song.client, "instrument.setActive", {{"channel", song.channel}, {"active", active}}).at("channel"); };
	REQUIRE(compare());
	song.mute(bass, true);
	REQUIRE(audible(song.play()));
	song.mute(bass, false);
	song.mute(song.channel, true);
	REQUIRE(audible(song.play()));
	song.mute(song.channel, false);
	run(song.client, "parameter.set", {{"channel", song.channel}, {"target", target}, {"value", 192.0}});
	const Json before = song.channelOf(song.channel);
	const Json inactive = setActive(false);
	CHECK(inactive.at("instrumentActive") == false);
	CHECK(inactive.at("settingsB") == true);
	CHECK(inactive.at("instrumentParameters") == before.at("instrumentParameters"));
	CHECK(inactive.at("otherParameters") == before.at("otherParameters"));
	CHECK(inactive.at("instrumentState") == before.at("instrumentState"));
	CHECK(inactive.at("otherInstrumentState") == before.at("otherInstrumentState"));
	CHECK_FALSE(audible(song.play()));
	CHECK(song.channelOf(bass).at("instrumentOutput").at("channel") == song.channel);
	CHECK(setActive(true).at("instrumentActive") == true);
	song.settle();
	// The latency parameter's value gets to the instrument with the first blocks, and it restarts for it.
	song.play();
	song.settle(192);
	song.mute(bass, true);
	CHECK(audible(song.play()));
	song.mute(bass, false);
	song.mute(song.channel, true);
	CHECK(audible(song.play()));
	const auto latency = [&]
	{
		return run(song.client, "parameter.get", {{"channel", song.channel}, {"target", target}})
			.at("parameter")
			.at("value");
	};
	CHECK(latency() == 192.0);
	CHECK_FALSE(compare());
	CHECK(latency() == 128.0);
}

TEST_CASE("soloing a return plays its output alone, and soloing the instrument its returns too", "[integration]")
{
	// Reference manual p. 466: solo mutes all other channels. The instrument's own channel is silent with a return
	// soloed, but the MIDI track that plays the instrument still does.
	const bool rack = GENERATE(false, true);
	CAPTURE(rack);
	MultiOutputSong song(false, "multioutput", rack);
	song.settle();
	const ObjectId bass = song.activate(1);
	const ObjectId click = song.activate(2);
	const std::vector<float> all = song.play();
	song.mute(song.channel, true);
	song.mute(click, true);
	const std::vector<float> bassOnly = song.play();
	REQUIRE(bassOnly[4000] == 0.125f);
	song.mute(song.channel, false);
	song.mute(click, false);

	song.solo(bass, true);
	CHECK(song.play() == bassOnly);
	song.solo(bass, false);
	song.solo(song.channel, true);
	CHECK(song.play() == all);
	song.solo(song.channel, false);
	if (rack)
	{
		song.solo(song.midi, true);
		CHECK(song.play() == all);
		song.solo(song.midi, false);
	}
	// Nor is the instrument's channel heard with a soloed group that a return plays through.
	const ObjectId group = run(song.client, "track.add", {{"type", "group"}}).at("channel").at("id").get<ObjectId>();
	run(song.client, "channel.set", {{"channel", bass}, {"output", group}});
	song.solo(group, true);
	CHECK(song.play() == bassOnly);
}

TEST_CASE("the main output is the one the instrument's channel plays, whatever the plugin flags", "[integration]")
{
	// Many VST3 instruments flag every output as a main one, and a plugin may flag none: the first plays on the
	// instrument's channel then, and the others are further ones.
	const std::string plugin = GENERATE("multioutputallmain", "multioutputnomain");
	CAPTURE(plugin);
	MultiOutputSong song(false, plugin);
	song.settle();
	const Json outputs = run(song.client, "instrument.outputs", {{"channel", song.channel}}).at("outputs");
	REQUIRE(outputs.size() == 3);
	CHECK(outputs.at(0).at("main") == true);
	CHECK(outputs.at(1).at("main") == false);
	CHECK(outputs.at(2).at("main") == false);
	const std::vector<float> alone = song.play();
	CHECK(alone[4000] == 0.25f);
	CHECK(song.refuse("instrument.setOutputActive", {{"channel", song.channel}, {"output", 0}, {"active", true}})
			  .find("main output") != std::string::npos);
	song.activate(1);
	CHECK(song.play()[4000] == 0.375f);
	song.activate(1, false);
	CHECK(song.play() == alone);
}

TEST_CASE("a return kept from another instrument doesn't double or switch off the main output", "[integration]")
{
	MultiOutputSong song(false);
	registerTestPlugin(song.engine, "multioutputsecondmain", "instrument");
	song.settle();
	const ObjectId bass = song.activate(1);
	run(song.client, "channel.set", {{"channel", song.channel}, {"instrument", "test:multioutputsecondmain"}});
	song.settle();
	const Json outputs = run(song.client, "instrument.outputs", {{"channel", song.channel}}).at("outputs");
	REQUIRE(outputs.size() == 3);
	CHECK(outputs.at(0).at("main") == false);
	CHECK(outputs.at(1).at("main") == true);
	CHECK(outputs.at(1).at("return") == bass);
	CHECK(song.play()[4000] == 0.125f);
	song.activate(1, false);
	CHECK(song.play()[4000] == 0.125f);
}

TEST_CASE("a rack instrument's returns go into its folder, and a duplicated folder's play its copy", "[integration]")
{
	MultiOutputSong song(false, "multioutput", true);
	Client& client = song.client;
	song.settle();
	const ObjectId bass = song.activate(1);
	const ObjectId bassTrack = song.channelOf(bass).at("track").get<ObjectId>();
	const auto tracksIn = [&client](ObjectId parent)
	{
		std::vector<ObjectId> tracks;
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("parent") == parent)
				tracks.push_back(each.at("id").get<ObjectId>());
		return tracks;
	};
	CHECK(tracksIn(song.folder) == std::vector<ObjectId>{song.track, bassTrack}); // right after the instrument
	const std::vector<float> both = song.play();
	CHECK(both[4000] == 0.375f);

	const ObjectId copy = run(client, "track.duplicate", {{"track", song.folder}}).at("track").at("id").get<ObjectId>();
	const std::vector<ObjectId> children = tracksIn(copy);
	REQUIRE(children.size() == 2);
	const ObjectId instrument = song.trackOf(children[0]).at("channel").get<ObjectId>();
	const ObjectId copied = song.trackOf(children[1]).at("channel").get<ObjectId>();
	CHECK(song.channelOf(copied).at("instrumentOutput") == Json{{"channel", instrument}, {"output", 1}});
	CHECK(song.channelOf(bass).at("instrumentOutput") == Json{{"channel", song.channel}, {"output", 1}});
	run(client, "channel.set", {{"channel", song.midi}, {"output", instrument}});
	song.settle();
	CHECK(song.play() == both);

	// Without its instrument, a duplicated return is unloaded.
	const ObjectId single =
		run(client, "track.duplicate", {{"track", bassTrack}}).at("track").at("channel").get<ObjectId>();
	CHECK_FALSE(song.channelOf(single).contains("instrumentOutput"));
}

TEST_CASE("no output of an instrument can be activated while it is being frozen", "[integration]")
{
	const gnubase::test::TempDir folder;
	MultiOutputSong song(false);
	run(song.client, "project.save", {{"path", (folder.path() / "kit.dawproject").u8string()}});
	song.settle();
	Client remote(song.engine, "remote");
	const Json finished = gnubase::test::whileHeld(song.engine, song.client, "track.freeze",
		{{"tracks", {song.track}}, {"tail", 0}},
		[&](uint64_t)
		{
			const Result refused =
				remote.call("instrument.setOutputActive", {{"channel", song.channel}, {"output", 1}, {"active", true}});
			CHECK_FALSE(refused.ok());
			CHECK(refused.error.find("being rendered") != std::string::npos);
		});
	INFO(finished.dump());
	CHECK(finished.at("state") == "done");
	CHECK(song.trackOf(song.track).contains("frozen"));
	CHECK(run(song.client, "project.get").at("tracks").size() == 1);
}

TEST_CASE("a real-time export waits for a plugin's late blocks instead of writing silence", "[integration]")
{
	// A plugin that takes 300 ms for its first block is far past the real-time deadline (at most 100 ms) and the
	// 250 ms that hang a plugin. The private render's instance waits as an offline render's does, so the file is the
	// offline export's, with no silent gap (#2430).
	HostedSong song;
	song.engine.pluginHosts().setDeadlines({}); // the real-time deadlines of a user's session, for the plugins made now
	registerTestPlugin(song.engine, "stall", "audio-effect");
	ObjectId channel = 0;
	for (const RenderChannel& each : song.engine.renderSnapshots().acquire().channels)
		if (each.track == song.track)
			channel = each.id;
	REQUIRE(channel != 0);
	const ObjectId slot = run(song.client, "plugin.insert", {{"channel", channel}, {"plugin", "test:stall"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	run(song.client, "audio.updatePlugins");
	song.engine.pluginHosts().run([] {}).get();
	run(song.client, "audio.updatePlugins");
	run(song.client, "parameter.set",
		{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 1}}}, {"value", 300.0}});
	const gnubase::test::TempDir folder;
	const auto exportRange = [&](const std::string& name, bool realTime)
	{
		const Json exported = run(song.client, "mixdown.export",
			{{"folder", folder.path().u8string()}, {"name", name}, {"start", 0}, {"end", 12000},
				{"sampleFormat", "float32"}, {"realTime", realTime}});
		const Json job = gnubase::test::waitForJob(song.client, exported.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return HostedSong::read(job.at("result").at("files").at(0).at("path").get<std::string>());
	};
	const std::vector<float> offline = exportRange("offline", false);
	REQUIRE(audible(offline));
	CHECK(exportRange("realtime", true) == offline);
}

TEST_CASE("freezing a hosted instrument track replaces the plugin with its rendered file", "[integration]")
{
	HostedSong song;
	const Json freeze = run(song.client, "track.freeze", {{"tracks", {song.track}}, {"tail", 0}});
	const Json job = gnubase::test::waitForJob(song.client, freeze.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	// The track is frozen now: it plays the file the private render made through the remote factory, not the plugin.
	std::string path;
	const Json project = run(song.client, "project.get");
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == song.track && !track.at("frozen").is_null())
			path = track.at("frozen").at("path").get<std::string>();
	REQUIRE(!path.empty());
	CHECK(audible(HostedSong::read(path)));
	// The frozen track no longer hosts the instrument: its render channel has no instrument slot, so the engine
	// unloads the plugin from its host process (#73).
	bool hosted = false;
	for (const RenderChannel& channel : song.engine.renderSnapshots().acquire().channels)
		if (channel.track == song.track && channel.instrumentSlot)
			hosted = true;
	CHECK(!hosted);
}
#endif
