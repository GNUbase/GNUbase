// SPDX-License-Identifier: GPL-3.0-or-later
// Plugins for another processor architecture than GNUbase's (#151, #153): the engine reads a plugin file's
// architectures from its libraries and runs it in the bridge, the plugin host built for that architecture. The tests
// of the bridges themselves run for each one that the build has (GNUBASE_BRIDGES), with its build of the test plugins.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginbinary.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/pluginscanner.h"
#include "engine/settings/usersettings.h"
#include "plugin/events.h"
#include "plugin/extensions.h"
#include "plugin/remote/hostconnection.h"
#include "plugin/remote/proxy.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

// CMake passes these; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_BRIDGES
#define GNUBASE_BRIDGES ""
#endif
#ifndef GNUBASE_SHIPPED_PLUGINHOST
#define GNUBASE_SHIPPED_PLUGINHOST "gnubase-pluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif
#ifndef GNUBASE_BRIDGE_PLUGINS_DIR
#define GNUBASE_BRIDGE_PLUGINS_DIR "bridge-?"
#endif

using namespace gnubase;
using namespace gnubase::engine;

namespace
{
	constexpr uint32_t g_frames = 64;

	std::vector<std::string> bridges()
	{
		std::istringstream names(GNUBASE_BRIDGES);
		std::vector<std::string> result;
		for (std::string name; std::getline(names, name, ',');)
			result.push_back(name);
		return result;
	}

	// The test plugin `name` of a format, built for a bridge, or for GNUbase itself with an empty one.
	std::string testPlugin(const std::string& format, const std::string& name, const std::string& bridge = {})
	{
		std::string folder = bridge.empty() ? GNUBASE_TEST_PLUGINS_DIR : GNUBASE_BRIDGE_PLUGINS_DIR;
		if (!bridge.empty())
			folder.replace(folder.find('?'), 1, bridge);
#ifdef _WIN32
		const std::string fstExtension = "dll";
#elif defined(__APPLE__)
		const std::string fstExtension = "vst";
#else
		const std::string fstExtension = "so";
#endif
		const std::string extension = format == "fst" ? fstExtension : format;
		return (std::filesystem::u8path(folder) / format / ("gnubase-test-" + name + "." + extension)).u8string();
	}

	// The id of a test plugin's first parameter: an FST plugin's parameters have their index.
	uint32_t firstParam(const std::string& format)
	{
		return format == "fst" ? 0 : 1;
	}

	void writeFile(const std::filesystem::path& file, const std::vector<unsigned char>& bytes)
	{
		std::filesystem::create_directories(file.parent_path());
		std::ofstream(file, std::ios::binary)
			.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}

	// The start of a Windows library for a machine.
	std::vector<unsigned char> windowsLibrary(uint16_t machine)
	{
		std::vector<unsigned char> bytes(256);
		bytes[0] = 'M';
		bytes[1] = 'Z';
		bytes[60] = 128;
		bytes[128] = 'P';
		bytes[129] = 'E';
		bytes[132] = static_cast<unsigned char>(machine);
		bytes[133] = static_cast<unsigned char>(machine >> 8);
		return bytes;
	}

	// The start of a Linux library for a machine.
	std::vector<unsigned char> linuxLibrary(unsigned char machine)
	{
		std::vector<unsigned char> bytes(64);
		bytes[0] = 0x7F;
		bytes[1] = 'E';
		bytes[2] = 'L';
		bytes[3] = 'F';
		bytes[18] = machine;
		return bytes;
	}

	plugins::HostManager::Options shippedHost()
	{
		plugins::HostManager::Options options;
		options.executable = GNUBASE_SHIPPED_PLUGINHOST;
		return options;
	}

	std::unique_ptr<plugin::remote::RemotePlugin> load(plugins::HostManager& manager, const plugins::PluginRef& ref)
	{
		std::unique_ptr<plugin::remote::RemotePlugin> remote = manager.create(ref);
		REQUIRE(remote->init());
		return remote;
	}

	std::string scannedId(const std::string& path)
	{
		const plugins::PluginScanner::Result scanned =
			plugins::PluginScanner(GNUBASE_SHIPPED_PLUGINHOST).scan(path, test::g_waitTimeout);
		INFO(path << ": " << scanned.error);
		REQUIRE(scanned.ok());
		const plugin::remote::ScanResult found = scanned.found.value_or(plugin::remote::ScanResult());
		REQUIRE(found.plugins.size() == 1);
		return found.plugins.front().id;
	}

	void setParam(plugin::Plugin& plugin, uint32_t param, double value)
	{
		plugin::EventList in(2);
		plugin::Event event;
		event.type = plugin::EventType::ParamValue;
		event.param = param;
		event.value = value;
		in.push(event);
		plugin::EventList out(16);
		plugin::extension<plugin::Params>(plugin)->flushParams(in, out);
	}

	std::vector<uint8_t> stateOf(plugin::Plugin& plugin)
	{
		std::vector<uint8_t> state;
		REQUIRE(plugin::extension<plugin::State>(plugin)->saveState(state, plugin::StateContext::Project));
		return state;
	}

	// The left output of a few blocks of a sine, processed offline, so a block may take its time.
	std::vector<float> render(plugin::Plugin& plugin)
	{
		REQUIRE(plugin.setProcessMode(plugin::ProcessMode::Offline));
		REQUIRE(plugin.activate(48000.0, 1, g_frames));
		REQUIRE(plugin.startProcessing());
		std::vector<float> rendered;
		std::array<std::array<float, g_frames>, 4> samples{};
		std::array<float*, 2> in{samples[0].data(), samples[1].data()};
		std::array<float*, 2> out{samples[2].data(), samples[3].data()};
		for (uint32_t block = 0; block < 4; ++block)
		{
			for (uint32_t i = 0; i < g_frames; ++i)
				in[0][i] = in[1][i] = std::sin(static_cast<float>((block * g_frames) + i) * 0.1f);
			const plugin::AudioBuffer input{in.data(), 2, 0};
			plugin::AudioBuffer output{out.data(), 2, 0};
			const plugin::EventList eventsIn;
			plugin::EventList eventsOut(16);
			const plugin::TransportSegment transport;
			const plugin::Process process{g_frames, int64_t{block} * g_frames, plugin::ProcessMode::Offline, &input, 1,
				&output, 1, eventsIn, eventsOut, &transport, 1};
			CHECK(plugin.process(process) != plugin::ProcessStatus::Error);
			rendered.insert(rendered.end(), samples[2].begin(), samples[2].end());
		}
		plugin.stopProcessing();
		plugin.deactivate();
		return rendered;
	}
}

TEST_CASE("a plugin file's architectures are read from its libraries", "[unit][bridge]")
{
	using Architectures = std::vector<std::string>;
	const test::TempDir folder;
	const auto file = [&folder](const char* name, const std::vector<unsigned char>& bytes)
	{
		writeFile(folder.path() / name, bytes);
		return plugins::pluginArchitectures(folder.path() / name);
	};
	CHECK(file("a.clap", windowsLibrary(0x014C)) == Architectures{"x86"});
	CHECK(file("b.clap", windowsLibrary(0x8664)) == Architectures{"x64"});
	CHECK(file("c.clap", windowsLibrary(0xAA64)) == Architectures{"arm64"});
	CHECK(file("d.clap", linuxLibrary(3)) == Architectures{"x86"});
	CHECK(file("e.clap", linuxLibrary(62)) == Architectures{"x64"});
	CHECK(file("f.clap", linuxLibrary(183)) == Architectures{"arm64"});
	CHECK(file("other machine.clap", linuxLibrary(8)).empty());
	CHECK(file("short.clap", {'M', 'Z'}).empty());
	std::vector<unsigned char> broken = windowsLibrary(0x8664);
	broken[63] = 0xFF; // the PE header is said to be far behind the file's end
	CHECK(file("broken.clap", broken).empty());
	CHECK(plugins::pluginArchitectures(folder.path() / "missing.clap").empty());
	CHECK(plugins::bridgeFor(folder.path() / "missing.clap").empty());
	CHECK(plugins::bridgeFor({}).empty());

	// A bundle has a library for each architecture in a folder of its own; its resources don't count.
	const std::filesystem::path bundle = folder.path() / "bundle.vst3";
	writeFile(bundle / "Contents" / "x86-win" / "bundle.vst3", windowsLibrary(0x014C));
	writeFile(bundle / "Contents" / "Resources" / "helper.exe", windowsLibrary(0xAA64));
	CHECK(plugins::pluginArchitectures(bundle) == Architectures{"x86"});
	writeFile(bundle / "Contents" / "x86_64-win" / "bundle.vst3", windowsLibrary(0x8664));
	CHECK(plugins::pluginArchitectures(bundle) == Architectures{"x64", "x86"});

	const std::filesystem::path lv2 = folder.path() / "bundle.lv2";
	writeFile(lv2 / "manifest.ttl", {'@', 'p'});
	writeFile(lv2 / "plugin.so", linuxLibrary(3));
	CHECK(plugins::pluginArchitectures(lv2) == Architectures{"x86"});
}

TEST_CASE("GNUbase's own plugin host runs a plugin that has a library for it", "[integration][bridge]")
{
	for (const std::string format : {"clap", "fst", "vst3"})
	{
		CAPTURE(format);
		CHECK(plugins::bridgeFor(std::filesystem::u8path(testPlugin(format, "gain"))).empty());
	}
}

TEST_CASE(
	"a plugin whose bridge is not installed says so and leaves the file for the next scan", "[integration][bridge]")
{
	const std::filesystem::path host = GNUBASE_SHIPPED_PLUGINHOST;
	CHECK(plugins::hostExecutable(host, "") == host);
	CHECK_THROWS_AS(plugins::hostExecutable(host, "m68k"), plugin::remote::LaunchError);

	const test::TempDir folder;
	const std::filesystem::path file = folder.path() / "old.clap";
	writeFile(file, windowsLibrary(0x014C));
	if (plugins::bridgeFor(file).empty())
		SKIP("no bridges on this system");
	const plugins::PluginScanner::Result scanned =
		plugins::PluginScanner(folder.path() / "gnubase-pluginhost").scan(file.u8string(), test::g_waitTimeout);
	CHECK(!scanned.ok());
	CHECK(scanned.hostFailed);
	CHECK(scanned.error.find("gnubase-pluginhost-x86") != std::string::npos);
}

TEST_CASE("a plugin for another architecture processes audio through its bridge as its native build does",
	"[integration][bridge]")
{
	if (bridges().empty())
		SKIP("this build has no bridges");
	for (const std::string& bridge : bridges())
	{
		for (const std::string format : {"clap", "fst", "vst3"})
		{
			CAPTURE(bridge, format);
			const std::string bridgedPath = testPlugin(format, "gain", bridge);
			REQUIRE(plugins::bridgeFor(std::filesystem::u8path(bridgedPath)) == bridge);
			const std::string id = scannedId(bridgedPath);
			CHECK(id == scannedId(testPlugin(format, "gain")));

			plugins::HostManager manager(shippedHost());
			const auto native = load(manager, {id, testPlugin(format, "gain"), "GNUbase"});
			const auto bridged = load(manager, {id, bridgedPath, "GNUbase"});
			// The same vendor, but never one process.
			const std::vector<plugins::HostManager::HostStatus> hosts = manager.hosts();
			REQUIRE(hosts.size() == 2);
			CHECK(hosts[0].group != hosts[1].group);
			CHECK((hosts[0].group == "vendor:GNUbase (" + bridge + ")" ||
				hosts[1].group == "vendor:GNUbase (" + bridge + ")"));

			setParam(*native, firstParam(format), format == "clap" ? -12.0 : 0.5);
			setParam(*bridged, firstParam(format), format == "clap" ? -12.0 : 0.5);
			const std::vector<float> expected = render(*native);
			const std::vector<float> actual = render(*bridged);
			REQUIRE(actual.size() == expected.size());
			float largest = 0.0f;
			float difference = 0.0f;
			for (size_t i = 0; i < expected.size(); ++i)
			{
				largest = std::max(largest, std::abs(actual[i]));
				difference = std::max(difference, std::abs(actual[i] - expected[i]));
			}
			CHECK(largest > 0.01f);
			// The C library's math functions may round differently for another architecture.
			CHECK(difference < 1e-6f);
			CHECK(bridged->failure() == plugin::remote::Failure::None);
		}
	}
}

TEST_CASE("a bridged plugin's state is that of its native build, and it moves with it", "[integration][bridge]")
{
	if (bridges().empty())
		SKIP("this build has no bridges");
	for (const std::string& bridge : bridges())
	{
		for (const std::string format : {"clap", "fst", "vst3"})
		{
			CAPTURE(bridge, format);
			const std::string id = scannedId(testPlugin(format, "stateblob", bridge));
			plugins::HostManager manager(shippedHost());
			const auto bridged = load(manager, {id, testPlugin(format, "stateblob", bridge), "GNUbase"});
			const std::vector<uint8_t> before = stateOf(*bridged);
			setParam(*bridged, firstParam(format), format == "clap" ? 77.0 : 0.25);
			const std::vector<uint8_t> state = stateOf(*bridged);
			CHECK(state != before);

			const auto native = load(manager, {id, testPlugin(format, "stateblob"), "GNUbase"});
			REQUIRE(plugin::extension<plugin::State>(*native)->loadState(
				state.data(), state.size(), plugin::StateContext::Project));
			CHECK(stateOf(*native) == state);

			// Another hosting mode moves it to another process of the bridge, with its state.
			CHECK(manager.setMode(plugins::HostingMode::Shared).get().empty());
			CHECK(stateOf(*bridged) == state);
			bool shared = false;
			for (const plugins::HostManager::HostStatus& host : manager.hosts())
				shared = shared || host.group == "shared (" + bridge + ")";
			CHECK(shared);
		}
	}
}

TEST_CASE(
	"a plugin's native file replaces what the plugin manager knows of its file for a bridge", "[integration][bridge]")
{
	const test::TempDir folder;
	const std::filesystem::path oldFile = folder.path() / "plugins" / "old.clap";
	writeFile(oldFile, windowsLibrary(0x014C));
	if (plugins::bridgeFor(oldFile).empty())
		SKIP("no bridges on this system");
	const std::string native = (folder.path() / "new.clap").u8string();
	writeFile(std::filesystem::u8path(native), {'n', 'o', 'n', 'e'}); // no bridge's

	plugin::Descriptor descriptor;
	descriptor.id = "clap:acme";
	descriptor.format = "clap";
	descriptor.formatId = "acme";
	descriptor.name = "Acme (32 bit)";
	descriptor.version = "1.0";
	plugin::Descriptor newer = descriptor;
	newer.name = "Acme";
	newer.version = "2.0";
	const auto check = [&](Engine& engine)
	{
		Client client(engine);
		plugins::PluginManager& manager = engine.pluginManager();
		CHECK(!manager.noteLoaded({newer.id, native, ""}, newer));
		CHECK(!manager.noteLoaded({descriptor.id, oldFile.u8string(), ""}, descriptor)); // the native one stays
		const Json info = client.call("plugins.info", {{"plugin", descriptor.id}}).value;
		CHECK(info.at("path") == native);
		CHECK(info.at("name") == "Acme");
		CHECK(info.at("version") == "2.0");
	};
	{
		Engine engine;
		CHECK(engine.pluginManager().noteLoaded({descriptor.id, oldFile.u8string(), ""}, descriptor));
		check(engine);
	}
	// The same when the scan cache knows the bridge's file.
	const std::filesystem::path settingsFolder = folder.path() / "settings";
	{
		settings::Store store(settings::userFormat(), settingsFolder);
		REQUIRE(store.set("plugins.folders", Json::array({oldFile.parent_path().u8string()})));
		REQUIRE(store.set("plugins.scanCache",
			Json::array({{{"path", oldFile.u8string()},
				{"modified",
					static_cast<int64_t>(std::filesystem::last_write_time(oldFile).time_since_epoch().count())},
				{"size", static_cast<uint64_t>(std::filesystem::file_size(oldFile))}, {"format", "clap"},
				{"bridged", true},
				{"plugins",
					Json::array({{{"id", descriptor.id}, {"format", "clap"}, {"formatId", "acme"},
						{"name", descriptor.name}, {"vendor", ""}, {"version", "1.0"}}})}}})));
	}
	Engine engine(audio::makeBackends(), settingsFolder);
	REQUIRE(engine.pluginManager().ref(descriptor.id).has_value());
	check(engine);
}

TEST_CASE("the plugin manager prefers a plugin's native file to its file for a bridge", "[integration][bridge]")
{
	if (bridges().empty())
		SKIP("this build has no bridges");
	const std::string bridge = bridges().front();
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_SHIPPED_PLUGINHOST);
	const auto pathAfterScan = [&client](const std::string& path)
	{
		REQUIRE(client.call("plugins.scan", {{"paths", Json::array({path})}}).ok());
		REQUIRE(test::waitForEvent(client, "plugins.scanned").has_value());
		const Result info = client.call("plugins.info", {{"plugin", "clap:org.gnubase.test.gain"}});
		REQUIRE(info.ok());
		return info.value.at("path").get<std::string>();
	};
	const std::string bridged = testPlugin("clap", "gain", bridge);
	const std::string native = testPlugin("clap", "gain");
	CHECK(pathAfterScan(bridged) == bridged);
	CHECK(client.call("settings.get", {{"key", "plugins.scanCache"}}).value.at("value").at(0).value("bridged", false));
	CHECK(pathAfterScan(native) == native);
	CHECK(pathAfterScan(bridged) == native);
}
