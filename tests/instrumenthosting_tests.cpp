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

#include <algorithm>
#include <atomic>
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

		HostedSong()
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			setPatientDeadlines(engine);
			registerTestSynth(engine);
			run(client, "audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 2}});
			const Json added = run(client, "track.add", {{"type", "instrument"}});
			track = added.at("track").at("id").get<ObjectId>();
			run(client, "channel.set",
				{{"channel", added.at("channel").at("id").get<ObjectId>()}, {"instrument", "test:synth"}});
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
