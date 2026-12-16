// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin scan (#66): it finds plugins in plugin host processes, blocklists the files whose plugins crash or hang
// so the scan always finishes, caches what it found by the file's path, size and modification time, and rescans the
// files whose plugins were reactivated from the blocklist.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/settings/usersettings.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

// CMake passes the tests' host's full path (tests/pluginhost); the fallback only serves tools that compile this file
// on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

using namespace gnubase;
using namespace gnubase::engine;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// The plugin with this id in a plugins.get result, or null.
	Json findPlugin(const Json& state, const std::string& id)
	{
		for (const Json& plugin : state.at("plugins"))
			if (plugin.at("id") == id)
				return plugin;
		return nullptr;
	}

	// A blocklist entry with this path, or null.
	Json findBlocked(const Json& state, const std::string& path)
	{
		for (const Json& entry : state.at("blocklist"))
			if (entry.at("path") == path)
				return entry;
		return nullptr;
	}

	// A scan's result for one file, or null.
	Json findFile(const Json& scan, const std::string& path)
	{
		for (const Json& file : scan.at("plugins"))
			if (file.at("path") == path)
				return file;
		return nullptr;
	}

	// Starts a scan and returns what plugins.scanned reports when it is done: plugins.scan returns at once, and the
	// scan runs on the plugin job thread.
	Json scanAndWait(Client& client, Json parameters, const std::function<bool(const Json&)>& match = {})
	{
		const Json started = run(client, "plugins.scan", std::move(parameters));
		CHECK(started.at("started") == true);
		const std::optional<Json> scanned = test::waitForEvent(client, "plugins.scanned", match);
		INFO("plugins.scanned did not arrive");
		REQUIRE(scanned.has_value());
		return scanned.value_or(Json::object());
	}

	Json scanAndWait(Client& client, const std::vector<std::string>& paths, int timeout = 30000)
	{
		return scanAndWait(client, {{"paths", paths}, {"timeout", timeout}});
	}

	void copyRecursive(const std::filesystem::path& from, const std::filesystem::path& to)
	{
		std::error_code error;
		if (std::filesystem::is_directory(from, error))
		{
			std::filesystem::create_directories(to);
			for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(from))
				copyRecursive(entry.path(), to / entry.path().filename());
		}
		else
		{
			std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing);
		}
	}

	void writeFile(const std::filesystem::path& path, const std::string& content)
	{
		std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
	}

	// The tests' plugin format names a plugin by its file's stem: "crash.test" is the crash plugin, "gain.test" the
	// gain plugin.
	std::string scanPath(
		const std::filesystem::path& directory, const std::string& name, const std::string& content = "plugin")
	{
		const std::filesystem::path file = directory / name;
		writeFile(file, content);
		return file.string();
	}
}

TEST_CASE("plugins.scan blocklists plugins that crash or hang and finishes the scan", "[integration]")
{
	const test::TempDir dir;
	const std::string crash = scanPath(dir.path(), "crash.test");
	const std::string hang = scanPath(dir.path(), "hang.test");
	const std::string gain = scanPath(dir.path(), "gain.test");

	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);

	const Json scan = scanAndWait(client, {crash, hang, gain}, 1000);
	CHECK(scan.at("blocklisted").size() == 2);

	const Json state = run(client, "plugins.get");
	const Json known = findPlugin(state, "test:gain");
	REQUIRE(!known.is_null());
	CHECK(known.at("path") == gain);
	CHECK(known.at("blocklisted") == false);
	const Json crashed = findBlocked(state, crash);
	REQUIRE(!crashed.is_null());
	CHECK(crashed.at("reason") == "crashed");
	const Json hung = findBlocked(state, hang);
	REQUIRE(!hung.is_null());
	CHECK(hung.at("reason") == "hung");
}

TEST_CASE("plugins.scan caches a file's plugins by its path, size and modification time", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "one");
	const std::string path = file.string();

	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);

	const Json first = scanAndWait(client, {path}, 1000);
	const Json scanned = findFile(first, path);
	REQUIRE(!scanned.is_null());
	CHECK(scanned.at("cached") == false);
	CHECK(scanned.at("plugins") == Json::array({"test:gain"}));

	// The cache stores the file's path, size, modification time, format and plugins, without a content hash.
	const Json cache = run(client, "settings.get", {{"key", "plugins.scanCache"}}).at("value");
	REQUIRE(cache.is_array());
	REQUIRE(cache.size() == 1);
	CHECK(cache.at(0).at("path") == path);
	CHECK(cache.at(0).contains("modified"));
	CHECK(cache.at(0).contains("size"));
	CHECK(!cache.at(0).contains("hash"));

	// The unchanged file comes from the cache, so no host process is needed for it.
	engine.pluginHosts().setExecutable(dir.path() / "no-such-pluginhost");
	const Json cached = scanAndWait(client, {path}, 1000);
	const Json fromCache = findFile(cached, path);
	REQUIRE(!fromCache.is_null());
	CHECK(fromCache.at("cached") == true);
	CHECK(fromCache.at("plugins") == scanned.at("plugins"));
	CHECK(cached.at("blocklisted") == Json::array());

	// The same size and modification time are unchanged: the contents aren't read, so even other bytes come from
	// the cache without a host.
	const std::filesystem::file_time_type written = std::filesystem::last_write_time(file);
	writeFile(file, "two");
	std::filesystem::last_write_time(file, written);
	const Json sameStamp = scanAndWait(client, {path}, 1000);
	const Json fromStamp = findFile(sameStamp, path);
	REQUIRE(!fromStamp.is_null());
	CHECK(fromStamp.at("cached") == true);
	CHECK(fromStamp.at("plugins") == scanned.at("plugins"));
	CHECK(sameStamp.at("blocklisted") == Json::array());

	// Another size is a change: the file is scanned again, and without a host that fails.
	writeFile(file, "three");
	const Json resized = scanAndWait(client, {path}, 1000);
	CHECK(findFile(resized, path).is_null());
	REQUIRE(!findBlocked(run(client, "plugins.get"), path).is_null());

	// The file loads again, so the scan takes it off the blocklist and puts the new entry in the cache.
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const Json changed = scanAndWait(client, {path}, 1000);
	const Json rescanned = findFile(changed, path);
	REQUIRE(!rescanned.is_null());
	CHECK(rescanned.at("cached") == false);
	CHECK(run(client, "plugins.get").at("blocklist") == Json::array());

	// Another modification time is a change too, even with the same size: without a host that fails.
	engine.pluginHosts().setExecutable(dir.path() / "no-such-pluginhost");
	std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(2));
	const Json touched = scanAndWait(client, {path}, 1000);
	CHECK(findFile(touched, path).is_null());
	REQUIRE(!findBlocked(run(client, "plugins.get"), path).is_null());

	// Unchanged again: the cache holds the new entry.
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	REQUIRE(findFile(scanAndWait(client, {path}, 1000), path).at("cached") == false);
	const Json again = scanAndWait(client, {path}, 1000);
	REQUIRE(findFile(again, path).at("cached") == true);
}

TEST_CASE("plugins.reactivate rescans the plugins it takes off the blocklist", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "gain");
	const std::string path = file.string();

	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);

	// A first scan caches the file.
	REQUIRE(findFile(scanAndWait(client, {path}, 1000), path).at("cached") == false);

	// Its plugin goes on the blocklist, as a crash would put it there.
	run(client, "settings.set",
		{{"key", "plugins.blocklist"},
			{"value", Json::array({{{"id", "test:gain"}, {"path", path}, {"reason", "crashed"}}})}});

	// Reactivating rescans the file in the background. The cache must not hide it, so a missing host makes the rescan
	// fail and the file goes back on the blocklist by its path.
	engine.pluginHosts().setExecutable(dir.path() / "no-such-pluginhost");
	const Json reactivated = run(client, "plugins.reactivate", {{"plugins", Json::array({"test:gain"})}});
	CHECK(reactivated.at("reactivated") == Json::array({"test:gain"}));
	const std::optional<Json> scanned = test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	CHECK(scanned.value_or(Json::object()).at("blocklisted").size() == 1);
	const Json state = run(client, "plugins.get");
	CHECK(findPlugin(state, "test:gain").at("blocklisted") == false);
	REQUIRE(!findBlocked(state, path).is_null());
}

TEST_CASE("plugins.scan scans in the background so the engine stays responsive", "[integration]")
{
	const test::TempDir dir;
	const std::string hang = scanPath(dir.path(), "hang.test");

	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);

	// The scan of the hanging plugin keeps waiting on the plugin job thread for its timeout.
	const RequestId request = client.send("plugins.scan", {{"paths", Json::array({hang})}, {"timeout", 2000}});
	const Json state = run(client, "plugins.get");
	CHECK(findBlocked(state, hang).is_null());

	// No outcome arrived yet: the command thread ran plugins.get while the scan still waited. Only then does the scan
	// report through plugins.scanned.
	std::optional<Message> message = client.poll();
	while (message)
	{
		if (const auto* event = std::get_if<Event>(&*message))
			CHECK(event->name != "plugins.scanned");
		else if (const auto* result = std::get_if<Result>(&*message))
			if (result->request == request)
				CHECK(result->value.at("started") == true);
		message = client.poll();
	}
	const std::optional<Json> scanned = test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	REQUIRE(scanned.value_or(Json::object()).at("blocklisted").size() == 1);
	CHECK(scanned.value_or(Json::object()).at("blocklisted").at(0).at("reason") == "hung");
	const Json blocked = findBlocked(run(client, "plugins.get"), hang);
	REQUIRE(!blocked.is_null());
	CHECK(blocked.at("reason") == "hung");
}

TEST_CASE("a scan's timeout is for its plugin and not for starting its host", "[integration]")
{
	const test::TempDir dir;
	const std::string hang = scanPath(dir.path(), "hang.test");

	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);

	// No host process starts in 1 ms, yet it gets the time any host has to start: only the plugin then runs out of
	// time, so it hung.
	const Json scan = scanAndWait(client, {hang}, 1);
	REQUIRE(scan.at("blocklisted").size() == 1);
	CHECK(scan.at("blocklisted").at(0).at("reason") == "hung");
}

TEST_CASE("a plugin loads while the startup scan of a hanging file is still running", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path folder = dir.path() / "plugins";
	std::filesystem::create_directories(folder);
	writeFile(folder / "hang.test", "plugin");

	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);
	run(client, "settings.set", {{"key", "plugins.folders"}, {"value", Json::array({folder.string()})}});

	engine.pluginManager().startStartupScan();
	auto loading = engine.pluginHosts().load({"test:gain", "", "GNUbase"});
	REQUIRE(loading.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
	CHECK(loading.get() != nullptr);
	CHECK(findBlocked(run(client, "plugins.get"), (folder / "hang.test").u8string()).is_null());
}

TEST_CASE("safe mode skips the startup plugin scan", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path pluginFolder = dir.path() / "plugins";
	std::filesystem::create_directories(pluginFolder);
	const std::filesystem::path source =
		std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-gain.clap";
	copyRecursive(source, pluginFolder / source.filename());

	const std::filesystem::path settingsDir = dir.path() / "settings";
	std::filesystem::create_directories(settingsDir);
	{
		settings::Store store(settings::userFormat(), settingsDir);
		REQUIRE(store.set("plugins.folders", Json::array({pluginFolder.string()})));
	}

	Engine engine(audio::makeBackends(), settingsDir, gnubase::midi::makeBackends(), false, true);
	Client client(engine);
	CHECK(run(client, "pluginhost.get").at("deactivated") == true);
	const std::optional<Json> scanned =
		test::waitForEvent(client, "plugins.scanned", nullptr, std::chrono::milliseconds(2000));
	CHECK(!scanned.has_value());
	CHECK(findPlugin(run(client, "plugins.get"), "clap:org.gnubase.test.gain").is_null());
}

TEST_CASE("plugin folders include the OS standard folders, CLAP_PATH and plugins.folders", "[unit]")
{
	using files::Os;
	const auto environment = [](const std::map<std::string, std::string>& variables)
	{
		return [variables](const char* name) -> std::optional<std::filesystem::path>
		{
			const auto found = variables.find(name);
			if (found == variables.end() || found->second.empty())
				return std::nullopt;
			return std::filesystem::u8path(found->second);
		};
	};
	const auto has = [](const std::vector<std::filesystem::path>& folders, const std::filesystem::path& folder)
	{ return std::find(folders.begin(), folders.end(), folder) != folders.end(); };

	const std::vector<std::filesystem::path> windows = plugins::pluginFolders(Os::Windows,
		environment({{"COMMONPROGRAMFILES", R"(C:\Program Files\Common Files)"},
			{"LOCALAPPDATA", R"(C:\Users\ann\AppData\Local)"}, {"CLAP_PATH", R"(C:\Clap\One;C:\Clap\Two)"}}),
		Json::array({R"(D:\My Plugins)"}));
	CHECK(has(windows, std::filesystem::path(R"(C:\Program Files\Common Files)") / "CLAP"));
	CHECK(has(windows, std::filesystem::path(R"(C:\Program Files\Common Files)") / "VST3"));
	CHECK(has(windows, std::filesystem::path(R"(C:\Users\ann\AppData\Local)") / "Programs" / "Common" / "CLAP"));
	CHECK(has(windows, std::filesystem::path(R"(C:\Users\ann\AppData\Local)") / "Programs" / "Common" / "VST3"));
	CHECK(has(windows, std::filesystem::path(R"(C:\Clap\One)")));
	CHECK(has(windows, std::filesystem::path(R"(C:\Clap\Two)")));
	CHECK(has(windows, std::filesystem::path(R"(D:\My Plugins)")));

	const std::vector<std::filesystem::path> macos = plugins::pluginFolders(Os::MacOs,
		environment({{"HOME", "/Users/ann"}, {"CLAP_PATH", "/opt/clap:/opt/clap2"}}), Json::array({"/opt/mine"}));
	CHECK(has(macos, std::filesystem::path("/Library/Audio/Plug-Ins/CLAP")));
	CHECK(has(macos, std::filesystem::path("/Library/Audio/Plug-Ins/VST3")));
	CHECK(has(macos, std::filesystem::path("/Users/ann/Library/Audio/Plug-Ins/CLAP")));
	CHECK(has(macos, std::filesystem::path("/opt/clap")));
	CHECK(has(macos, std::filesystem::path("/opt/mine")));

	const std::vector<std::filesystem::path> linux = plugins::pluginFolders(
		Os::Linux, environment({{"HOME", "/home/ann"}, {"CLAP_PATH", "/opt/clap"}}), Json::array({"/opt/mine"}));
	CHECK(has(linux, std::filesystem::path("/home/ann/.clap")));
	CHECK(has(linux, std::filesystem::path("/home/ann/.vst3")));
	CHECK(has(linux, std::filesystem::path("/usr/lib/clap")));
	CHECK(has(linux, std::filesystem::path("/usr/lib/vst3")));
	CHECK(has(linux, std::filesystem::path("/opt/clap")));
	CHECK(has(linux, std::filesystem::path("/opt/mine")));

	// The switch tests set leaves out the OS's standard folders and CLAP_PATH, keeping only plugins.folders.
	const std::vector<std::filesystem::path> isolated = plugins::pluginFolders(Os::Linux,
		environment(
			{{plugins::g_noStandardPluginFoldersVariable, "1"}, {"HOME", "/home/ann"}, {"CLAP_PATH", "/opt/clap"}}),
		Json::array({"/opt/mine"}));
	CHECK(isolated == std::vector<std::filesystem::path>{std::filesystem::path("/opt/mine")});
}

TEST_CASE("plugins.scan without paths scans the folders of the plugins.folders setting", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path folder = dir.path() / "plugins";
	const std::filesystem::path nested = folder / "nested";
	std::filesystem::create_directories(nested);
	const std::filesystem::path source =
		std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-gain.clap";
	const std::filesystem::path pluginFile = nested / source.filename();
	copyRecursive(source, pluginFile);
	const std::string gain = pluginFile.u8string();

	Engine engine;
	Client client(engine);
	run(client, "settings.set", {{"key", "plugins.folders"}, {"value", Json::array({folder.string()})}});

	const Json scan =
		scanAndWait(client, {{"timeout", 1000}}, [&gain](const Json& data) { return !findFile(data, gain).is_null(); });
	const Json file = findFile(scan, gain);
	REQUIRE(!file.is_null());
	CHECK(file.at("format") == "clap");
	CHECK(file.at("plugins") == Json::array({"clap:org.gnubase.test.gain"}));
	CHECK(file.at("cached") == false);
	CHECK(!findPlugin(run(client, "plugins.get"), "clap:org.gnubase.test.gain").is_null());
}

TEST_CASE("a plugin scan runs at startup and scans the folders of the plugins.folders setting", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path pluginFolder = dir.path() / "plugins";
	const std::filesystem::path vendorFolder = pluginFolder / "vendor";
	std::filesystem::create_directories(vendorFolder);
	const std::filesystem::path source =
		std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-gain.clap";
	const std::filesystem::path pluginFile = vendorFolder / source.filename();
	copyRecursive(source, pluginFile);

	const std::filesystem::path settingsDir = dir.path() / "settings";
	std::filesystem::create_directories(settingsDir);
	{
		settings::Store store(settings::userFormat(), settingsDir);
		REQUIRE(store.set("plugins.folders", Json::array({pluginFolder.string()})));
	}

	Engine engine(audio::makeBackends(), settingsDir);
	Client client(engine);
	Json state;
	const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (std::chrono::steady_clock::now() < deadline)
	{
		state = run(client, "plugins.get");
		if (!findPlugin(state, "clap:org.gnubase.test.gain").is_null())
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	const Json plugin = findPlugin(state, "clap:org.gnubase.test.gain");
	REQUIRE(!plugin.is_null());
	CHECK(plugin.at("path") == pluginFile.u8string());
	CHECK(std::find(plugin.at("collections").begin(), plugin.at("collections").end(), "Default") !=
		plugin.at("collections").end());
}
