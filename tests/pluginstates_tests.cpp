// SPDX-License-Identifier: GPL-3.0-or-later
// What hosted plugins change by themselves, such as a patch chosen in their editor, is kept (#2937): project files,
// exports and duplicated tracks get the state that a plugin has at that moment. The plugins run in host processes.
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/time/tempomap.h"
#include "platform/process.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "vst3adapter/adaptertest.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// CMake passes the tests' host's full path (tests/pluginhost); the fallback only serves tools that compile this file
// on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif
#ifndef GNUBASE_VST3_ADAPTERTEST
#define GNUBASE_VST3_ADAPTERTEST "gnubase-vst3-adaptertest.vst3"
#endif

using namespace gnubase;
using namespace gnubase::engine;

namespace
{
	using Bytes = std::vector<uint8_t>;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	bool eventually(const std::function<bool()>& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return true;
	}

	// An engine with the test format's patch plugins (tests/pluginhost/testformat.cpp), as an effect of an audio track
	// or as the instrument of an instrument track. Showing the plugin's editor chooses the next patch.
	struct Session
	{
		Engine engine;
		Client client{engine};
		bool instrument;
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId slot = 0; // a hosted instrument's is its channel's id

		explicit Session(bool asInstrument, const std::filesystem::path& settings = {})
			: engine(gnubase::audio::makeBackends(), settings), instrument(asInstrument)
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			setStatesDeadline(test::g_waitTimeout);
			engine.pluginHosts().setLaunchTimeout(test::g_waitTimeout);
			for (const std::string name : {"patch", "patchsynth"})
			{
				plugin::Descriptor descriptor;
				descriptor.id = "test:" + name;
				descriptor.format = "test";
				descriptor.formatId = "org.gnubase.test." + name;
				descriptor.name = name;
				descriptor.vendor = "GNUbase";
				descriptor.features = {name == "patch" ? "audio-effect" : "instrument"};
				engine.pluginManager().noteLoaded({descriptor.id, "", descriptor.vendor}, descriptor);
			}
			run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
		}

		// How long commands wait for the plugins' states; the plugins get patient deadlines for their blocks.
		void setStatesDeadline(std::chrono::milliseconds states)
		{
			plugin::remote::Deadlines patient;
			patient.realtimeMinimum = patient.realtimeMaximum = patient.offline;
			patient.states = states;
			engine.pluginHosts().setDeadlines(patient);
		}

		// The project with a track that has the plugin.
		void make()
		{
			const Json added = run(client, "track.add", {{"type", instrument ? "instrument" : "audio"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			if (instrument)
				run(client, "channel.set", {{"channel", channel}, {"instrument", "test:patchsynth"}});
			slot = instrument ? channel
							  : run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:patch"}})
									.at("slot")
									.at("id")
									.get<ObjectId>();
			settle();
		}

		// Until the plugins that the slots want are made and activated.
		void settle()
		{
			run(client, "audio.updatePlugins");
			engine.pluginHosts().run([] {}).get();
			run(client, "audio.updatePlugins");
		}

		void finish(const std::string& command, Json parameters)
		{
			const Json started = run(client, command, std::move(parameters));
			const Json job = test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
		}

		// Another patch, or the level's knob turned to 0.75, which the plugin tells.
		void choosePatch(ObjectId of, bool turnLevel = false)
		{
			finish("plugin.openEditor", {{"slot", of}, {"floating", turnLevel}});
			finish("plugin.closeEditor", {{"slot", of}});
		}

		Json level(ObjectId of) const
		{
			return {{"type", instrument ? "instrument" : "plugin"}, {"slot", of}, {"parameter", 1}};
		}

		// The level's target on the plugin's own track.
		Json ownLevel() const
		{
			Json target = level(slot);
			if (instrument)
				target.erase("slot");
			return target;
		}

		void setLevel(double value)
		{
			run(client, "parameter.set", {{"channel", channel}, {"target", ownLevel()}, {"value", value}});
		}

		// The static value of the level's lane on a track, as automation tracks show it.
		double staticLevel(ObjectId of)
		{
			const Json listed = run(client, "automationLane.targets", {{"track", of}});
			for (const Json& target : listed.at("targets"))
				if (target.at("lane") != 0)
					return target.at("value").get<double>();
			return -1.0;
		}

		// The samples of the first channel of the main mix, or of what else settings export, from the project's start.
		std::vector<float> exported(
			const std::filesystem::path& folder, const std::string& name, const Json& settings = Json::object())
		{
			Json parameters = {{"folder", folder.u8string()}, {"name", name}, {"start", 0}, {"end", 4800},
				{"sampleFormat", "float32"}};
			parameters.update(settings);
			const Json started = run(client, "mixdown.export", parameters);
			const Json job = test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			const std::unique_ptr<AudioFileReader> reader =
				AudioFileReader::open(job.at("result").at("files").at(0).at("path").get<std::string>());
			const auto frames = static_cast<size_t>(reader->info().frames);
			const auto channels = static_cast<size_t>(reader->info().channels);
			std::vector<float> samples(frames * channels);
			REQUIRE(reader->read(samples.data(), frames) == frames);
			std::vector<float> first(frames);
			for (size_t i = 0; i < frames; ++i)
				first[i] = samples[i * channels];
			return first;
		}

		bool modified() { return run(client, "project.revision").at("modified").get<bool>(); }

		// The host process that runs the plugin, and the plugin's instance in it.
		std::pair<uint32_t, uint64_t> instance()
		{
			const std::vector<plugins::HostManager::HostStatus> hosts = engine.pluginHosts().hosts();
			REQUIRE(hosts.size() == 1);
			REQUIRE(hosts[0].instances.size() == 1);
			return {hosts[0].process, hosts[0].instances[0].instance};
		}
	};

	// What a project file has of a slot, or of a hosted instrument for its channel's id.
	struct Saved
	{
		Bytes state;
		std::map<uint32_t, double> parameters;
	};

	Saved savedIn(const std::filesystem::path& file, ObjectId slot)
	{
		const test::TempDir media;
		const Project project = loadDawProject(file.u8string(), media.path().u8string());
		if (const auto effect = project.slots.find(slot); effect != project.slots.end())
			return {effect->second.state ? *effect->second.state : Bytes(), effect->second.parameters};
		const Channel& channel = project.channels.at(slot);
		return {channel.instrumentState ? *channel.instrumentState : Bytes(), channel.instrumentParameters};
	}

	// The id of the VST3 adapter's test plugin (tests/vst3adapter), or of its class without a component state.
	std::string adapterTest(bool stateless)
	{
		return std::string("vst3:") +
			(stateless ? tests::vst3adapter::g_statelessClassId : tests::vst3adapter::g_classId);
	}

	// As if a scan had found it.
	void knowAdapterTest(Session& session, const std::string& id)
	{
		plugin::Descriptor descriptor;
		descriptor.id = id;
		descriptor.format = "vst3";
		descriptor.formatId = id.substr(id.find(':') + 1);
		descriptor.name = "Adapter Test";
		descriptor.vendor = "GNUbase";
		descriptor.features = {"audio-effect"};
		session.engine.pluginManager().noteLoaded({id, GNUBASE_VST3_ADAPTERTEST, descriptor.vendor}, descriptor);
	}
}

TEST_CASE("saving a project keeps what a hosted plugin changed in its own state", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	ObjectId slot = 0;
	{
		Session session(instrument);
		Client& client = session.client;
		session.make();
		slot = session.slot;
		session.setLevel(1.0);
		run(client, "audio.render", {{"frames", 256}}); // which brings the plugin the value
		run(client, "project.save", {{"path", file.u8string()}});
		CHECK(savedIn(file, slot).state == Bytes{'P', 100});
		REQUIRE(!session.modified());
		const Json history = run(client, "history.get");
		const auto instance = session.instance();

		// The plugin says that its state changed, and nothing else.
		session.choosePatch(slot);
		CHECK(eventually([&session] { return session.modified(); }));
		run(client, "project.save");
		CHECK(!session.modified());
		// The level is what the patch set, not the value set before.
		CHECK(savedIn(file, slot).state == Bytes{'P', 1, 25});
		CHECK(savedIn(file, slot).parameters.empty());

		// Auto saves, new versions and backups have it too.
		session.choosePatch(slot);
		REQUIRE(eventually([&session] { return session.modified(); }));
		const Json autoSave = run(client, "project.autoSave");
		REQUIRE(autoSave.at("file").is_string());
		CHECK(savedIn(std::filesystem::u8path(autoSave.at("file").get<std::string>()), slot).state ==
			Bytes{'P', 1, 2, 25});
		const Json backup = run(client, "project.backup", {{"folder", (dir.path() / "backup").u8string()}});
		const Json backedUp = test::waitForJob(client, backup.at("job").at("id").get<uint64_t>());
		REQUIRE(backedUp.at("state") == "done");
		CHECK(savedIn(std::filesystem::u8path(backedUp.at("result").at("file").get<std::string>()), slot).state ==
			Bytes{'P', 1, 2, 25});
		CHECK(savedIn(file, slot).state == Bytes{'P', 1, 25});
		const Json version = run(client, "project.saveNewVersion");
		CHECK(savedIn(std::filesystem::u8path(version.at("file").get<std::string>()), slot).state ==
			Bytes{'P', 1, 2, 25});

		// None of it was an undo step or made the plugin again.
		CHECK(run(client, "history.get") == history);
		session.settle();
		CHECK(session.instance() == instance);
	}

	// Loaded again, the plugin has the state: it saves the same one.
	Session session(instrument);
	run(session.client, "project.load", {{"path", file.u8string()}});
	session.settle();
	run(session.client, "audio.render", {{"frames", 256}});
	const std::filesystem::path again = dir.path() / "again.dawproject";
	run(session.client, "project.save", {{"path", again.u8string()}});
	CHECK(savedIn(again, slot).state == Bytes{'P', 1, 25});
}

TEST_CASE("a value set for a hosted plugin that it doesn't have yet is saved with the project", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	Session session(false);
	session.make();
	session.setLevel(1.0); // which waits for the next block
	run(session.client, "project.save", {{"path", file.u8string()}});
	CHECK(savedIn(file, session.slot).state == Bytes{'P', 50});
	CHECK(savedIn(file, session.slot).parameters == std::map<uint32_t, double>{{1, 1.0}});

	// Loaded again, the value goes on top of the state, also in what the engine reports.
	Session loaded(false);
	run(loaded.client, "project.load", {{"path", file.u8string()}});
	run(loaded.client, "plugin.set", {{"slot", session.slot}, {"active", true}});
	loaded.settle();
	const auto level = [&]
	{
		return run(
			loaded.client, "parameter.get", {{"channel", session.channel}, {"target", session.level(session.slot)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	CHECK(level() == 1.0);
	run(loaded.client, "audio.render", {{"frames", 256}});
	CHECK(level() == 1.0);
	run(loaded.client, "project.save", {{"path", file.u8string()}});
	CHECK(savedIn(file, session.slot).state == Bytes{'P', 100});
	CHECK(savedIn(file, session.slot).parameters.empty());
}

TEST_CASE("values set for a hosted VST3 plugin are saved, also without a state of its own or while it is off",
	"[integration]")
{
	using namespace tests::vst3adapter;
	const bool stateless = GENERATE(false, true);
	const bool active = GENERATE(false, true);
	CAPTURE(stateless, active);
	const std::string id = adapterTest(stateless);
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	ObjectId channel = 0;
	ObjectId slot = 0;
	const auto target = [&] { return Json{{"type", "plugin"}, {"slot", slot}, {"parameter", int{Gain}}}; };
	{
		Session session(false);
		Client& client = session.client;
		knowAdapterTest(session, id);
		channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", id}}).at("slot").at("id").get<ObjectId>();
		session.settle();
		run(client, "plugin.set", {{"slot", slot}, {"active", active}});
		session.settle();
		run(client, "parameter.set", {{"channel", channel}, {"target", target()}, {"value", 0.75}});
		session.settle(); // while the slot is off, the plugin gets the value without a block
		if (active)
			run(client, "audio.render", {{"frames", 256}});
		CHECK(run(client, "project.save", {{"path", file.u8string()}}).at("outdatedPlugins") == Json::array());
		CHECK(!session.modified());
		CHECK(!savedIn(file, slot).state.empty());
		// Saving gave the processor of a plugin that is off the value, but the value is saved beside the state too, as
		// the state of a plugin that can't be activated for that lacks it.
		CHECK(savedIn(file, slot).parameters ==
			(active ? std::map<uint32_t, double>{} : std::map<uint32_t, double>{{Gain, 0.75}}));
		CHECK(run(client, "project.autoSave").at("file").is_null());
	}

	Session loaded(false);
	knowAdapterTest(loaded, id);
	run(loaded.client, "project.load", {{"path", file.u8string()}});
	loaded.settle();
	CHECK(
		run(loaded.client, "parameter.get", {{"channel", channel}, {"target", target()}}).at("parameter").at("value") ==
		0.75);
}

TEST_CASE(
	"a project saved while latency is constrained opens with its plugins' own low-latency setting", "[integration]")
{
	const std::string id = adapterTest(GENERATE(false, true));
	CAPTURE(id);
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	ObjectId channel = 0;
	const auto latency = [&channel](Session& session)
	{
		const Json all = run(session.client, "channel.latency", {{"channels", {channel}}});
		for (const Json& source : all.at("channels").at(0).at("sources"))
			if (source.at("type") == "insert")
				return std::pair{source.at("latency").get<int>(), source.at("lowLatency").get<bool>()};
		return std::pair{-1, false};
	};
	const std::pair normal{64, false};
	{
		Session session(false);
		Client& client = session.client;
		knowAdapterTest(session, id);
		channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		run(client, "plugin.insert", {{"channel", channel}, {"plugin", id}});
		run(client, "channel.set", {{"channel", channel}, {"recordEnable", true}}); // on a live path
		CHECK(eventually([&] { return session.settle(), latency(session) == normal; }));
		run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
		CHECK(eventually([&] { return session.settle(), latency(session) == std::pair{0, true}; }));
		run(client, "project.save", {{"path", file.u8string()}});
		run(client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", false}});
		CHECK(eventually([&] { return session.settle(), latency(session) == normal; }));
	}

	// The setting is off in the other session, so nothing switches the mode off there.
	Session loaded(false);
	knowAdapterTest(loaded, id);
	run(loaded.client, "project.load", {{"path", file.u8string()}});
	CHECK(eventually([&] { return loaded.settle(), latency(loaded).first > 0; }));
	CHECK(latency(loaded) == normal);
}

TEST_CASE("an FST plugin that the scan found keeps its state in a saved project", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	const std::filesystem::path folder = std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "fst";
#ifdef _WIN32
	const std::string path = (folder / "gnubase-test-gain.dll").u8string();
#elif defined(__APPLE__)
	const std::string path = (folder / "gnubase-test-gain.vst").u8string();
#else
	const std::string path = (folder / "gnubase-test-gain.so").u8string();
#endif
	const auto scan = [&path](Client& client)
	{
		run(client, "plugins.scan", {{"paths", Json::array({path})}});
		const std::optional<Json> scanned = test::waitForEvent(client, "plugins.scanned");
		REQUIRE(scanned.has_value());
		return scanned.value_or(Json::object()).at("plugins").at(0).at("plugins").at(0).get<std::string>();
	};
	ObjectId channel = 0;
	ObjectId slot = 0;
	const auto gain = [&]
	{ return Json{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}}; };
	{
		Session session(false);
		Client& client = session.client;
		const std::string id = scan(client);
		channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", id}}).at("slot").at("id").get<ObjectId>();
		session.settle();
		Json set = gain();
		set["value"] = 0.75;
		run(client, "parameter.set", set);
		run(client, "audio.render", {{"frames", 256}});
		run(client, "project.save", {{"path", file.u8string()}});
		const Saved saved = savedIn(file, slot);
		CHECK(saved.parameters.empty()); // all of it is in the preset file
		REQUIRE(saved.state.size() > 4);
		CHECK(std::string(saved.state.begin(), saved.state.begin() + 4) == "CcnK");
	}
	{
		Session loaded(false);
		scan(loaded.client);
		run(loaded.client, "project.load", {{"path", file.u8string()}});
		loaded.settle();
		CHECK(run(loaded.client, "parameter.get", gain()).at("parameter").at("value") == 0.75);
	}

	// The state is a bank. From project.xml alone, as another application writes it, the unsigned deviceID finds the
	// plugin, although its unique id is negative in the interface.
	std::map<std::string, std::string> entries = test::readZip(file.u8string());
	CHECK(entries.count("plugins/" + std::to_string(slot) + ".fxb") == 1);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string& xml = entries.at("project.xml");
	const size_t element = xml.find("<Vst2Plugin");
	REQUIRE(element != std::string::npos);
	const std::string name = "deviceID=\"";
	const size_t deviceId = xml.find(name, element) + name.size();
	CHECK(std::stoll(xml.substr(deviceId)) > std::numeric_limits<int32_t>::max());
	const std::string foreign = (dir.path() / "foreign.dawproject").u8string();
	test::writeZip(foreign, entries);
	Session loaded(false);
	scan(loaded.client);
	run(loaded.client, "project.load", {{"path", foreign}});
	loaded.settle();
	CHECK(run(loaded.client, "parameter.get", gain()).at("parameter").at("value") == 0.75);
}

TEST_CASE("settings copied from a hosted VST3 plugin whose slot is off have its latest values", "[integration]")
{
	using namespace tests::vst3adapter;
	Session session(false);
	Client& client = session.client;
	const std::string id = std::string("vst3:") + g_classId;
	plugin::Descriptor descriptor;
	descriptor.id = id;
	descriptor.format = "vst3";
	descriptor.formatId = g_classId;
	descriptor.name = "Adapter Test";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"audio-effect"};
	session.engine.pluginManager().noteLoaded({id, GNUBASE_VST3_ADAPTERTEST, descriptor.vendor}, descriptor);
	const auto channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const auto insert = [&]
	{
		const auto slot =
			run(client, "plugin.insert", {{"channel", channel}, {"plugin", id}}).at("slot").at("id").get<ObjectId>();
		session.settle();
		return slot;
	};
	const auto gain = [&](ObjectId slot)
	{ return Json{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", int{Gain}}}}}; };
	const ObjectId source = insert();
	const ObjectId copy = insert();
	run(client, "plugin.set", {{"slot", source}, {"active", false}});
	session.settle();
	Json set = gain(source);
	set["value"] = 0.75;
	run(client, "parameter.set", set);
	session.settle();
	for (const auto& [command, slot] : {std::pair{"plugin.copySettings", source}, {"plugin.pasteSettings", copy}})
	{
		const Json job =
			test::waitForJob(client, run(client, command, {{"slot", slot}}).at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
	}
	CHECK(run(client, "parameter.get", gain(copy)).at("parameter").at("value") == 0.75);
	CHECK(run(client, "parameter.get", gain(source)).at("parameter").at("value") == 0.75);
}

TEST_CASE("a hosted plugin whose process is gone is saved with the state it had", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	Session session(false);
	session.make();
	session.choosePatch(session.slot);
	run(session.client, "project.save", {{"path", file.u8string()}});
	REQUIRE(savedIn(file, session.slot).state == Bytes{'P', 1, 25});

	const uint32_t process = session.instance().first;
	REQUIRE(session.engine.pluginHosts().kill(process));
	REQUIRE(eventually([process] { return !platform::processExists(process); }));
	run(session.client, "project.save");
	CHECK(savedIn(file, session.slot).state == Bytes{'P', 1, 25});
}

TEST_CASE("exports and duplicated tracks have what a hosted plugin changed in its own state", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	const test::TempDir dir;
	Session session(instrument);
	Client& client = session.client;
	session.make();
	const auto exportedPeak = [&session, &dir](const std::string& name, const Json& settings = Json::object())
	{
		float peak = 0.0f;
		for (const float sample : session.exported(dir.path(), name, settings))
			peak = std::max(peak, std::abs(sample));
		return peak;
	};
	session.setLevel(1.0);
	run(client, "audio.render", {{"frames", 256}});
	CHECK(exportedPeak("before") == 0.0f); // no patch yet
	session.choosePatch(session.slot);
	const float one = exportedPeak("one");
	CHECK(one > 0.1f);
	session.choosePatch(session.slot);
	CHECK(exportedPeak("two") == Catch::Approx(2.0f * one));
	CHECK(exportedPeak("path", {{"channels", {session.channel}}, {"processing", "completeSignalPath"}}) ==
		Catch::Approx(2.0f * one));

	const Json copy = run(client, "track.duplicate", {{"track", session.track}}).at("track");
	const ObjectId channel = copy.at("channel").get<ObjectId>();
	session.settle();
	const std::filesystem::path file = dir.path() / "song.dawproject";
	run(client, "project.save", {{"path", file.u8string()}});
	const test::TempDir media;
	const Project project = loadDawProject(file.u8string(), media.path().u8string());
	const ObjectId slot = instrument ? channel : project.channels.at(channel).slots.at(0);
	REQUIRE(slot != session.slot);
	CHECK(savedIn(file, slot).state == Bytes{'P', 1, 2, 25});
	CHECK(savedIn(file, session.slot).state == Bytes{'P', 1, 2, 25});
}

TEST_CASE("a copied insert, and an export of one on an output bus, have what a hosted plugin changed in its own state",
	"[integration]")
{
	const test::TempDir dir;
	Session session(false);
	Client& client = session.client;
	session.make();
	session.setLevel(1.0);
	run(client, "audio.render", {{"frames", 256}});
	session.choosePatch(session.slot);
	ObjectId main = 0;
	const Json project = run(client, "project.get");
	for (const Json& bus : project.at("busses"))
		if (bus.at("mainMix") == true)
			main = bus.at("id").get<ObjectId>();
	const auto copy = run(client, "plugin.copy", {{"slot", session.slot}, {"channel", main}, {"index", 0}})
						  .at("slot")
						  .at("id")
						  .get<ObjectId>();
	session.settle();
	const auto saved = [&](ObjectId slot)
	{
		const std::filesystem::path file = dir.path() / "song.dawproject";
		run(client, "project.save", {{"path", file.u8string()}});
		return savedIn(file, slot).state;
	};
	CHECK(saved(copy) == Bytes{'P', 1, 25});
	const auto exportedPeak = [&session, &dir](const std::string& name)
	{
		float peak = 0.0f;
		for (const float sample : session.exported(dir.path(), name))
			peak = std::max(peak, std::abs(sample));
		return peak;
	};
	const float both = exportedPeak("both");
	CHECK(both > 0.1f);

	// The copy goes on by itself, also in an export.
	session.choosePatch(copy);
	CHECK(exportedPeak("changed") > both + 0.1f);
	CHECK(saved(copy) == Bytes{'P', 1, 2, 25});
	CHECK(saved(session.slot) == Bytes{'P', 1, 25});
}

TEST_CASE("every file of an export has the plugin states of when it started", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	const bool queued = GENERATE(false, true);
	CAPTURE(instrument, queued);
	const test::TempDir dir;
	Session session(instrument);
	Client& client = session.client;
	session.make();
	session.setLevel(1.0);
	run(client, "audio.render", {{"frames", 256}});
	session.choosePatch(session.slot);

	Json settings = {{"folder", dir.path().u8string()}, {"name", "file"}, {"channels", {session.channel}},
		{"sampleFormat", "float32"}};
	if (queued)
	{
		settings.update({{"start", 0}, {"end", 4800}});
		for (int i = 0; i < 2; ++i)
			run(client, "mixdown.queueAdd", {{"settings", settings}});
	}
	else
	{
		const Json markers = run(client, "track.add", {{"type", "marker"}}).at("track").at("id");
		for (int i = 0; i < 2; ++i)
			settings["cycleMarkers"].push_back(run(client, "marker.add",
				{{"track", markers}, {"type", "cycle"}, {"position", 0}, {"end", time::g_ticksPerQuarter / 5}})
					.at("marker")
					.at("id"));
	}
	const Json job = test::whileHeld(session.engine, client, queued ? "mixdown.queueExport" : "mixdown.export",
		queued ? Json::object() : settings,
		[&](uint64_t /*job*/)
		{
			session.choosePatch(session.slot);
			run(client, "project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
		});
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	REQUIRE(savedIn(dir.path() / "song.dawproject", session.slot).state == Bytes{'P', 1, 2, 25});
	const auto peak = [](const std::string& path)
	{
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
		const auto frames = static_cast<size_t>(reader->info().frames);
		std::vector<float> samples(frames * static_cast<size_t>(reader->info().channels));
		REQUIRE(reader->read(samples.data(), frames) == frames);
		float highest = 0.0f;
		for (const float sample : samples)
			highest = std::max(highest, std::abs(sample));
		return highest;
	};
	std::vector<Json> files;
	if (queued)
		for (const Json& entry : job.at("result").at("entries"))
			files.push_back(entry.at("files").at(0));
	else
		files = job.at("result").at("files").get<std::vector<Json>>();
	REQUIRE(files.size() == 2);
	const float first = peak(files[0].at("path").get<std::string>());
	CHECK(first > 0.1f);
	CHECK(peak(files[1].at("path").get<std::string>()) == Catch::Approx(first));
	const std::vector<float> now = session.exported(dir.path(), "now");
	CHECK(*std::max_element(now.begin(), now.end()) == Catch::Approx(2.0f * first));
}

TEST_CASE(
	"the slots that render in place copies have what a hosted plugin changed in its own state (#3023)", "[integration]")
{
	const std::string processing = GENERATE(as<std::string>{}, "dry", "channelSettings");
	CAPTURE(processing);
	const test::TempDir dir;
	Session session(false);
	Client& client = session.client;
	session.make();
	const std::filesystem::path file = dir.path() / "song.dawproject";
	run(client, "project.save", {{"path", file.u8string()}});
	run(client, "channel.set", {{"channel", session.channel}, {"preFaderSlots", 0}});
	session.choosePatch(session.slot);
	const Json started = run(client, "track.renderInPlace",
		{{"tracks", {session.track}}, {"start", 0}, {"end", 4800}, {"processing", processing}});
	const Json job = test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	session.settle();
	run(client, "project.save");
	const test::TempDir media;
	const Project project = loadDawProject(file.u8string(), media.path().u8string());
	const ObjectId track = job.at("result").at("tracks").at(0).get<ObjectId>();
	const ObjectId slot = project.channels.at(project.trackById.at(track).channel).slots.at(0);
	REQUIRE(slot != session.slot);
	CHECK(savedIn(file, slot).state == Bytes{'P', 1, 25});
}

TEST_CASE("a project whose plugins don't tell their state in time stays modified", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	Session session(instrument);
	Client& client = session.client;
	session.make();
	session.choosePatch(session.slot);
	REQUIRE(eventually([&session] { return session.modified(); }));
	CHECK(run(client, "project.save", {{"path", file.u8string()}}).at("outdatedPlugins") == Json::array());
	REQUIRE(!session.modified());
	session.choosePatch(session.slot);
	REQUIRE(eventually([&session] { return session.modified(); }));

	// The plugin job thread is busy, as with another plugin that loads.
	const Json outdated = Json::array({session.slot});
	std::promise<void> held; // it goes before the engine, which lets the job go on if the test fails
	std::future<void> job = session.engine.pluginHosts().run([free = held.get_future().share()] { free.wait(); });
	session.setStatesDeadline(std::chrono::milliseconds(20));
	CHECK(run(client, "project.save").at("outdatedPlugins") == outdated);
	CHECK(session.modified());
	CHECK(savedIn(file, session.slot).state == Bytes{'P', 1, 25});
	// Each auto save leaves it due for the next one.
	for (int i = 0; i < 2; ++i)
	{
		const Json autoSave = run(client, "project.autoSave");
		CHECK(autoSave.at("file").is_string());
		CHECK(autoSave.value("outdatedPlugins", Json()) == outdated);
	}
	CHECK(run(client, "project.saveNewVersion").at("outdatedPlugins") == outdated);
	CHECK(session.modified());
	// A backup without the state doesn't replace the project that has it.
	const Json backup =
		run(client, "project.backup", {{"folder", (dir.path() / "backup").u8string()}, {"activate", true}});
	const Json backedUp = test::waitForJob(client, backup.at("job").at("id").get<uint64_t>());
	REQUIRE(backedUp.at("state") == "done");
	CHECK(backedUp.at("result").at("outdatedPlugins") == outdated);
	CHECK(backedUp.at("result").at("activated") == false);
	CHECK(backedUp.at("result").at("activationError").is_string());

	held.set_value();
	job.get();
	session.setStatesDeadline(test::g_waitTimeout);
	CHECK(run(client, "project.save", {{"path", file.u8string()}}).at("outdatedPlugins") == Json::array());
	CHECK(!session.modified());
	CHECK(savedIn(file, session.slot).state == Bytes{'P', 1, 2, 25});
	CHECK(run(client, "project.autoSave").at("file").is_null());
}

TEST_CASE("a hosted plugin's automated parameter keeps its static value", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	const bool set = GENERATE(true, false); // otherwise it is what the plugin reported
	CAPTURE(instrument, set);
	const double value = set ? 0.8 : 0.5;
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	Session session(instrument);
	Client& client = session.client;
	session.make();
	session.choosePatch(session.slot);
	if (set)
		session.setLevel(value);
	const Json lane =
		run(client, "automationLane.add", {{"track", session.track}, {"target", session.ownLevel()}}).at("lane");
	// 0.2 for 2400 samples, then a gap.
	run(client, "automationPoint.add",
		{{"lane", lane.at("id")},
			{"points",
				{{{"position", 0}, {"value", 0.2}, {"shape", "step"}},
					{{"position", time::g_ticksPerQuarter / 10}, {"value", 0.2}, {"shape", "step"},
						{"terminator", true}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 256}});

	// Exports play it in the lane's gap, as playback does.
	const std::vector<float> samples = session.exported(dir.path(), "gap");
	REQUIRE(samples.size() == 4800);
	CHECK(samples[1000] > 0.01f);
	CHECK(samples[4000] / samples[1000] == Catch::Approx(value / 0.2));

	// Saved projects and duplicated tracks have it beside the state, which has what the lane played last.
	run(client, "project.save", {{"path", file.u8string()}});
	CHECK(savedIn(file, session.slot).state == Bytes{'P', 1, 20});
	CHECK(savedIn(file, session.slot).parameters == std::map<uint32_t, double>{{1, value}});
	const Json copy = run(client, "track.duplicate", {{"track", session.track}}).at("track");
	session.settle();
	CHECK(session.staticLevel(session.track) == value);
	CHECK(session.staticLevel(copy.at("id").get<ObjectId>()) == value);

	Session loaded(instrument);
	run(loaded.client, "project.load", {{"path", file.u8string()}});
	loaded.settle();
	CHECK(loaded.staticLevel(session.track) == value);
}

TEST_CASE("a hosted plugin's modulated parameter keeps the value it is moved around", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	const bool set = GENERATE(true, false); // otherwise it is what the plugin reported
	CAPTURE(instrument, set);
	const double value = set ? 0.8 : 0.5;
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	Session session(instrument);
	Client& client = session.client;
	session.make();
	session.choosePatch(session.slot);
	if (set)
		session.setLevel(value);
	run(client, "audio.render", {{"frames", 256}});
	const std::vector<float> plain = session.exported(dir.path(), "plain");
	const double level = set ? value : 0.25; // the patch chosen sets it without telling the host
	REQUIRE(plain[1000] > 0.01f);
	const Json macro =
		run(client, "modulator.add", {{"track", session.track}, {"type", "macro"}, {"parameters", {{"value", 1.0}}}})
			.at("modulator")
			.at("id");
	// A hosted instrument's parameter may also be named as one of the plugin with the channel's id.
	Json target = session.ownLevel();
	if (instrument)
		target = {{"type", "plugin"}, {"slot", session.slot}, {"parameter", 1}};
	run(client, "modulator.connect", {{"modulator", macro}, {"target", target}, {"depth", -0.3}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 256}});

	// The export's plugin gets the state of the live one, whose level the modulator moved already.
	CHECK(session.exported(dir.path(), "moved")[1000] / plain[1000] == Catch::Approx((value - 0.3) / level));

	const Json copy = run(client, "track.duplicate", {{"track", session.track}}).at("track");
	session.settle();
	run(client, "project.save", {{"path", file.u8string()}});
	CHECK(savedIn(file, session.slot).parameters == std::map<uint32_t, double>{{1, value}});
	ObjectId copied = copy.at("channel").get<ObjectId>();
	if (!instrument)
		copied = run(client, "plugin.list", {{"channel", copied}}).at("slots").at(0).at("id").get<ObjectId>();
	CHECK(savedIn(file, copied).parameters == std::map<uint32_t, double>{{1, value}});

	// So does what stops the plugin, for the one that undo makes, and a copy of its slot.
	run(client, "track.remove", {{"track", session.track}});
	session.settle();
	run(client, "history.undo");
	session.settle();
	if (!instrument)
		copied = run(client, "plugin.copy", {{"slot", session.slot}, {"index", 1}}).at("slot").at("id").get<ObjectId>();
	run(client, "project.save", {{"path", file.u8string()}});
	CHECK(savedIn(file, session.slot).parameters == std::map<uint32_t, double>{{1, value}});
	CHECK(savedIn(file, copied).parameters == std::map<uint32_t, double>{{1, value}});
}

TEST_CASE("a modulator moves a hosted plugin's parameter around the value the plugin changed itself", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	const test::TempDir dir;
	Session session(instrument, dir.path() / "settings");
	Client& client = session.client;
	session.make();
	const ObjectId slot = session.slot;
	session.choosePatch(slot); // one patch: the output is the level
	const auto level = [&]
	{
		return run(client, "parameter.get", {{"channel", session.channel}, {"target", session.ownLevel()}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	int64_t rendered = 0;
	const auto render = [&]
	{
		run(client, "audio.render", {{"frames", 256}});
		rendered += 256;
	};
	const auto played = [&]
	{
		render(); // the audio thread tells what the plugin changed itself
		render();
		return run(client, "audio.capture", {{"channel", 0}, {"start", rendered - 1}, {"frames", 1}})
			.at("samples")
			.at(0)
			.get<double>();
	};
	for (const auto& [name, value] : {std::pair("Low", 0.5), std::pair("High", 0.9)})
	{
		session.setLevel(value);
		played();
		session.finish("plugin.savePreset", {{"slot", slot}, {"name", name}});
	}
	const auto load = [&](const char* name)
	{ session.finish("plugin.loadPreset", {{"slot", slot}, {"name", name}, {"source", "user"}}); };
	load("Low");
	const double unit = played() / 0.5; // what a level of 1 plays at
	REQUIRE(unit > 0.01);

	const Json macro =
		run(client, "modulator.add", {{"track", session.track}, {"type", "macro"}, {"parameters", {{"value", 1.0}}}})
			.at("modulator")
			.at("id");
	const auto connect = [&]
	{
		return run(client, "modulator.connect", {{"modulator", macro}, {"target", session.ownLevel()}, {"depth", -0.3}})
			.at("connection")
			.at("id");
	};
	Json connection = connect();
	int exports = 0;
	const auto movedFrom = [&](double value)
	{
		INFO("moved from " << value);
		CHECK(played() / unit == Catch::Approx(value - 0.3));
		CHECK(level() == Catch::Approx(value));
		CHECK(session.exported(dir.path(), "moved" + std::to_string(++exports))[1000] / unit ==
			Catch::Approx(value - 0.3));
		// The export's saving, and the re-posted parameters, change nothing.
		CHECK(level() == Catch::Approx(value));
	};
	const auto disconnected = [&](double value)
	{
		INFO("disconnected at " << value);
		run(client, "modulator.disconnect", {{"connection", connection}});
		CHECK(played() / unit == Catch::Approx(value));
		CHECK(level() == Catch::Approx(value));
		connection = connect();
		movedFrom(value);
	};
	movedFrom(0.5);
	load("Low"); // the value it has
	movedFrom(0.5);
	load("High");
	movedFrom(0.9);
	disconnected(0.9);
	load("Low");
	run(client, "history.undo");
	session.settle();
	movedFrom(0.9);

	session.choosePatch(slot, true); // turns the level to 0.75
	movedFrom(0.75);
	session.choosePatch(slot, true); // and back to it from where the modulator has it
	movedFrom(0.75);
	disconnected(0.75);

	// A value that changes while nothing plays, right before the connection goes.
	load("High");
	run(client, "modulator.disconnect", {{"connection", connection}});
	CHECK(played() / unit == Catch::Approx(0.9));
	connection = connect();

	// The plugin's values read again have the parameter where the signal moved it.
	run(client, "plugin.parameters",
		{{"slots",
			{{{"slot", slot}, {"rescan", true},
				{"parameters",
					{{{"id", 1}, {"name", "Level"}, {"module", ""}, {"unit", ""}, {"minimum", 0.0}, {"maximum", 1.0},
						{"default", 0.5}, {"stepCount", 0}, {"stepped", false}, {"automatable", true},
						{"hidden", false}, {"readOnly", false}, {"value", 0.6}}}}}}}});
	movedFrom(0.9);

	// Its instance made again after its host crashed.
	const auto [process, instance] = session.instance();
	REQUIRE(session.engine.pluginHosts().kill(process));
	REQUIRE(eventually([id = process] { return !platform::processExists(id); }));
	render();
	run(client, "pluginhost.reload", {{"instance", instance}});
	session.settle();
	movedFrom(0.9);

	if (instrument)
		return;
	const auto compare = [&] { session.finish("plugin.compare", {{"slot", slot}}); };
	compare();
	movedFrom(0.9);
	session.choosePatch(slot, true);
	movedFrom(0.75); // in B
	compare();
	movedFrom(0.9);
	disconnected(0.9);
	compare();
	movedFrom(0.75);
	// Left while modulated and back without the modulator.
	run(client, "modulator.disconnect", {{"connection", connection}});
	compare();
	CHECK(level() == Catch::Approx(0.9));
	CHECK(played() / unit == Catch::Approx(0.9));
	connection = connect();
	session.finish("plugin.applyCompare", {{"slot", slot}});
	movedFrom(0.9);
	compare();
	movedFrom(0.9);
	disconnected(0.9);
}

namespace
{
	// What the session's project has of a slot now, with what its plugin holds, as a saved file does.
	Bytes stateNow(Session& session, const test::TempDir& dir, ObjectId slot)
	{
		session.settle();
		run(session.client, "audio.render", {{"frames", 256}}); // which brings the plugin the values set
		const std::filesystem::path file = dir.path() / "now.dawproject";
		run(session.client, "project.save", {{"path", file.u8string()}});
		return savedIn(file, slot).state;
	}

	// Gives an audio track an audio event, or an instrument track a note, so that it can be rendered.
	void addContent(Session& session, const test::TempDir& dir)
	{
		Client& client = session.client;
		if (session.instrument)
		{
			const Json part = run(client, "midiPart.add",
				{{"track", session.track}, {"position", 0}, {"length", time::g_ticksPerQuarter}});
			run(client, "note.add",
				{{"part", part.at("part").at("id")},
					{"notes",
						{{{"position", 0}, {"length", time::g_ticksPerQuarter}, {"pitch", 60}, {"velocity", 0.8}}}}});
			return;
		}
		test::Audio audio;
		audio.channels = 2;
		audio.samples.assign(size_t{2} * 4800, 0.25f);
		const std::filesystem::path file = dir.path() / "event.wav";
		test::writeWav(file, audio);
		const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media");
		const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
		run(client, "audioEvent.add", {{"track", session.track}, {"clip", clip.at("id")}, {"position", 0}});
	}

	Json finished(Client& client, const std::string& command, const Json& parameters)
	{
		const Json job = test::waitForJob(client, run(client, command, parameters).at("job").at("id").get<uint64_t>());
		INFO(command << ": " << job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result");
	}
}

TEST_CASE("copied channel settings, snapshots and saved channels have what a plugin changed itself", "[integration]")
{
	const test::TempDir dir;
	Session session(false);
	Client& client = session.client;
	session.make();
	const auto lane = run(client, "automationLane.add", {{"track", session.track}, {"target", session.ownLevel()}})
						  .at("lane")
						  .at("id")
						  .get<ObjectId>();
	session.choosePatch(session.slot);
	const Bytes one{'P', 1, 25};
	const Bytes two{'P', 1, 2, 25};

	run(client, "channel.copySettings", {{"channel", session.channel}});
	run(client, "mixer.saveSnapshot");
	const std::filesystem::path channels = dir.path() / "channels.json";
	run(client, "mixer.saveChannels", {{"channels", {session.channel}}, {"path", channels.u8string()}});
	session.choosePatch(session.slot);

	const auto other = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const auto insertOf = [&client](ObjectId channel)
	{ return run(client, "plugin.list", {{"channel", channel}}).at("slots").at(0).at("id").get<ObjectId>(); };
	run(client, "channel.pasteSettings", {{"channels", {other}}});
	CHECK(stateNow(session, dir, insertOf(other)) == one);
	run(client, "mixer.loadChannels", {{"channels", {other}}, {"path", channels.u8string()}});
	CHECK(stateNow(session, dir, insertOf(other)) == one);

	// The recall gives the plugin its settings back; its slot and its automation stay.
	CHECK(stateNow(session, dir, session.slot) == two);
	run(client, "mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(insertOf(session.channel) == session.slot);
	CHECK(run(client, "automationLane.list", {{"track", session.track}}).at("lanes").at(0).at("id") == lane);
	CHECK(stateNow(session, dir, session.slot) == one);
	run(client, "history.undo");
	CHECK(stateNow(session, dir, session.slot) == two);
	run(client, "history.redo");
	CHECK(stateNow(session, dir, session.slot) == one);

	session.choosePatch(session.slot); // since it was made with the saved state
	run(client, "mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(stateNow(session, dir, session.slot) == one);

	// One that the plugin has already doesn't make it again.
	const auto instances = [&session]
	{
		std::vector<uint64_t> ids;
		for (const plugins::HostManager::HostStatus& host : session.engine.pluginHosts().hosts())
			for (const auto& each : host.instances)
				ids.push_back(each.instance);
		return ids;
	};
	const std::vector<uint64_t> before = instances();
	run(client, "mixer.recallSnapshot", {{"snapshot", 1}});
	session.settle();
	CHECK(instances() == before);

	session.choosePatch(session.slot);
	run(client, "mixer.updateSnapshot", {{"snapshot", 1}});
	session.choosePatch(session.slot);
	run(client, "mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(stateNow(session, dir, session.slot) == two);
}

TEST_CASE("the inserts on a render's new track have what a plugin had when the render began", "[integration]")
{
	const std::string processing = GENERATE(as<std::string>{}, "dry", "channelSettings");
	CAPTURE(processing);
	const test::TempDir dir;
	Session session(false);
	Client& client = session.client;
	session.make();
	addContent(session, dir);
	run(client, "project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
	run(client, "channel.set", {{"channel", session.channel}, {"preFaderSlots", 0}});
	session.choosePatch(session.slot);
	const Json job = test::whileHeld(session.engine, client, "track.renderInPlace",
		{{"tracks", {session.track}}, {"processing", processing}},
		[&](uint64_t)
		{
			session.choosePatch(session.slot);
			run(client, "project.save"); // which asks the plugin for its state
		});
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json& rendered = job.at("result");
	const auto track = rendered.at("tracks").at(0).get<ObjectId>();
	ObjectId channel = 0;
	const Json project = run(client, "project.get");
	for (const Json& each : project.at("channels"))
		if (each.at("track") == track)
			channel = each.at("id").get<ObjectId>();
	const Json slots = run(client, "plugin.list", {{"channel", channel}}).at("slots");
	REQUIRE(slots.size() == 1);
	CHECK(stateNow(session, dir, slots.at(0).at("id").get<ObjectId>()) == Bytes{'P', 1, 25});
	CHECK(stateNow(session, dir, session.slot) == Bytes{'P', 1, 2, 25});
}

TEST_CASE("every file of a render in place has the plugin states of the command (#3055)", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	const std::string render = GENERATE(as<std::string>{}, "tracks", "separateEvents", "completeSignalPath");
	CAPTURE(instrument, render);
	const test::TempDir dir;
	Session session(instrument);
	Client& client = session.client;
	session.make();
	addContent(session, dir);
	session.choosePatch(session.slot);
	ObjectId last = session.slot; // the plugin of the last file
	Json parameters = {{"tracks", {session.track}}, {"tail", 0}, {"folder", dir.path().u8string()}};
	if (render == "separateEvents")
	{
		parameters["mode"] = render;
		// The same again, a second later.
		const Json project = run(client, "project.get");
		const Json event = project.at(instrument ? "midiParts" : "audioEvents").at(0).at("id");
		run(client, "event.duplicate", {{"events", {event}}});
	}
	else
	{
		const Json copy = run(client, "track.duplicate", {{"track", session.track}}).at("track");
		session.settle();
		parameters["tracks"].push_back(copy.at("id"));
		const auto channel = copy.at("channel").get<ObjectId>();
		last = instrument
			? channel
			: run(client, "plugin.list", {{"channel", channel}}).at("slots").at(0).at("id").get<ObjectId>();
		if (render == "completeSignalPath")
			parameters["processing"] = render;
	}
	const std::filesystem::path file = dir.path() / "song.dawproject";
	const Json job = test::whileHeld(session.engine, client, "track.renderInPlace", parameters,
		[&](uint64_t /*job*/)
		{
			session.choosePatch(last);
			run(client, "project.save", {{"path", file.u8string()}}); // which asks the plugins for their states
		});
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	REQUIRE(savedIn(file, last).state == Bytes{'P', 1, 2, 25});
	std::vector<float> peaks;
	const Json& rendered = job.at("result").at("media");
	const Json project = run(client, "project.get");
	for (const Json& media : project.at("media"))
		if (std::find(rendered.begin(), rendered.end(), media.at("id")) != rendered.end())
		{
			const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(media.at("path").get<std::string>());
			const auto frames = static_cast<size_t>(reader->info().frames);
			std::vector<float> samples(frames * static_cast<size_t>(reader->info().channels));
			REQUIRE(reader->read(samples.data(), frames) == frames);
			peaks.push_back(*std::max_element(samples.begin(), samples.end()));
		}
	REQUIRE(peaks.size() == 2);
	CHECK(peaks[0] > 0.01f);
	CHECK(peaks[1] == Catch::Approx(peaks[0]));
}

TEST_CASE("an edit that a running render refuses leaves a hosted plugin as it is", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	const test::TempDir dir;
	Session session(instrument);
	Client& client = session.client;
	session.make();
	addContent(session, dir);
	run(client, "project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
	finished(client, "plugin.copySettings", {{"slot", session.slot}});
	session.setLevel(1.0);
	run(client, "audio.render", {{"frames", 256}});
	const auto instance = session.instance();
	const Json job = test::whileHeld(session.engine, client, "track.renderInPlace", {{"tracks", {session.track}}},
		[&](uint64_t)
		{
			session.choosePatch(session.slot);
			const Json project = run(client, "project.get");
			const Json history = run(client, "history.get");
			const auto refused = [](const std::string& error)
			{ CHECK(error.find("being rendered") != std::string::npos); };
			const auto unchanged = [&]
			{
				CHECK(run(client, "project.get") == project);
				CHECK(run(client, "history.get") == history);
			};

			refused(instrument ? client.call("channel.set", {{"channel", session.channel}, {"instrument", ""}}).error
							   : client.call("plugin.remove", {{"slot", session.slot}}).error);
			unchanged();
			refused(client.call("track.remove", {{"track", session.track}}).error);
			unchanged();
			// The plugin has the copied settings already when they are refused.
			const Json loading = run(client, "plugin.pasteSettings", {{"slot", session.slot}});
			const Json load = test::waitForJob(client, loading.at("job").at("id").get<uint64_t>());
			CHECK(load.at("state") == "failed");
			refused(load.at("error").get<std::string>());
			unchanged();

			// The plugin gets its own settings back, which the document follows.
			CHECK(eventually(
				[&]
				{
					return run(client, "parameter.get", {{"channel", session.channel}, {"target", session.ownLevel()}})
							   .at("parameter")
							   .at("value") == 0.25;
				}));

			// What the render doesn't hear can still change.
			run(client, "channel.set", {{"channel", session.channel}, {"volume", -6.0}});
		});
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	CHECK(stateNow(session, dir, session.slot) == Bytes{'P', 1, 25});
	CHECK(session.instance() == instance);
}

TEST_CASE("a plugin that is removed or undone comes back as it was", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	const test::TempDir dir;
	Session session(instrument);
	Client& client = session.client;
	session.make();
	session.setLevel(1.0);
	run(client, "audio.render", {{"frames", 256}});
	session.choosePatch(session.slot);
	const Bytes one{'P', 1, 25};
	const Bytes two{'P', 1, 2, 25};
	const Bytes three{'P', 1, 2, 3, 25};

	run(client, "track.remove", {{"track", session.track}});
	session.settle();
	run(client, "history.undo");
	CHECK(stateNow(session, dir, session.slot) == one);
	session.choosePatch(session.slot);
	run(client, "history.redo");
	session.settle();
	run(client, "history.undo");
	CHECK(stateNow(session, dir, session.slot) == two);

	// Undoing the insert, or loading the instrument, and redoing it.
	run(client, "history.undo"); // the level, which the plugin gets as a value set for it
	run(client, "history.undo");
	session.settle();
	run(client, "history.redo");
	CHECK(stateNow(session, dir, session.slot) == Bytes{'P', 1, 2, 50});
	session.choosePatch(session.slot);

	// A slot of its own, or another instrument.
	if (instrument)
		run(client, "channel.set", {{"channel", session.channel}, {"instrument", ""}});
	else
		run(client, "plugin.remove", {{"slot", session.slot}});
	session.settle();
	run(client, "history.undo");
	CHECK(stateNow(session, dir, session.slot) == three);
}

TEST_CASE("a plugin's values read before one was set for it don't replace that one", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	Session session(instrument);
	Client& client = session.client;
	session.make();
	session.setLevel(1.0);
	// The plugin's values read again, with the value that was set for the slot then.
	const auto rescan = [&](double value, const Json& set)
	{
		run(client, "plugin.parameters",
			{{"slots",
				{{{"slot", session.slot}, {"rescan", true},
					{"parameters",
						{{{"id", 1}, {"name", "Level"}, {"module", ""}, {"unit", ""}, {"minimum", 0.0},
							{"maximum", 1.0}, {"default", 0.5}, {"stepCount", 0}, {"stepped", false},
							{"automatable", true}, {"hidden", false}, {"readOnly", false}, {"value", value},
							{"set", set}}}}}}}});
		return run(client, "parameter.get", {{"channel", session.channel}, {"target", session.ownLevel()}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	CHECK(rescan(0.25, nullptr) == 1.0); // read before the level was set
	CHECK(rescan(0.25, 0.5) == 1.0);     // or set to this
	CHECK(rescan(0.25, 1.0) == 0.25);    // the plugin changed it since
}

TEST_CASE("a frozen track's plugins keep what they changed themselves", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	Session session(instrument);
	Client& client = session.client;
	session.make();
	addContent(session, dir);
	run(client, "project.save", {{"path", file.u8string()}});
	session.setLevel(1.0);
	run(client, "audio.render", {{"frames", 256}});
	session.choosePatch(session.slot);
	const Bytes one{'P', 1, 25};
	const Bytes two{'P', 1, 2, 25};

	finished(client, "track.freeze", {{"tracks", {session.track}}, {"tail", 0}});
	session.settle();
	run(client, "project.save");
	CHECK(savedIn(file, session.slot).state == one);
	CHECK(savedIn(file, session.slot).parameters.empty());
	run(client, "track.unfreeze", {{"tracks", {session.track}}});
	CHECK(stateNow(session, dir, session.slot) == one);

	// Undo freezes it again, and redo unfreezes it.
	session.choosePatch(session.slot);
	run(client, "history.undo");
	session.settle();
	CHECK(stateNow(session, dir, session.slot) == two);
	run(client, "history.redo");
	CHECK(stateNow(session, dir, session.slot) == two);
}

TEST_CASE("a channel that changes its format keeps what its plugins changed themselves", "[integration]")
{
	const bool instrument = GENERATE(false, true);
	CAPTURE(instrument);
	const test::TempDir dir;
	Session session(instrument);
	Client& client = session.client;
	session.make();
	session.setLevel(1.0);
	run(client, "audio.render", {{"frames", 256}});
	session.choosePatch(session.slot);
	const auto instance = session.instance();
	run(client, "channel.set", {{"channel", session.channel}, {"format", "mono"}});
	CHECK(stateNow(session, dir, session.slot) == Bytes{'P', 1, 25});
	CHECK(session.instance() != instance);

	// Undo changes it back; the value that is undone with it is the plugin's.
	session.choosePatch(session.slot);
	run(client, "history.undo");
	CHECK(stateNow(session, dir, session.slot) == Bytes{'P', 1, 2, 25});
	run(client, "history.redo");
	run(client, "history.undo", {{"steps", 2}});
	run(client, "audio.render", {{"frames", 256}});
	CHECK(stateNow(session, dir, session.slot) == Bytes{'P', 1, 2, 50});
}

TEST_CASE("snapshots, removal and moves keep what an output bus's plugin changed itself", "[integration]")
{
	const test::TempDir dir;
	Session session(false);
	Client& client = session.client;
	session.make();
	ObjectId main = 0;
	const Json project = run(client, "project.get");
	for (const Json& bus : project.at("busses"))
		if (bus.at("mainMix") == true)
			main = bus.at("id").get<ObjectId>();
	const auto instance = session.instance();
	session.choosePatch(session.slot);
	const Bytes one = stateNow(session, dir, session.slot);

	// The plugin goes on when its slot moves between a channel and a bus.
	run(client, "plugin.move", {{"slot", session.slot}, {"channel", main}, {"index", 0}});
	CHECK(stateNow(session, dir, session.slot) == one);
	CHECK(session.instance() == instance);

	run(client, "mixer.saveSnapshot");
	session.choosePatch(session.slot);
	const Bytes two = stateNow(session, dir, session.slot);
	REQUIRE(two != one);
	run(client, "mixer.recallSnapshot", {{"snapshot", 1}});
	const Json slots = run(client, "plugin.list", {{"channel", main}}).at("slots");
	REQUIRE(slots.size() == 1);
	CHECK(slots.at(0).at("id") == session.slot);
	CHECK(stateNow(session, dir, session.slot) == one);
	run(client, "history.undo");
	CHECK(stateNow(session, dir, session.slot) == two);

	run(client, "plugin.remove", {{"slot", session.slot}});
	session.settle();
	run(client, "history.undo");
	CHECK(stateNow(session, dir, session.slot) == two);
}
