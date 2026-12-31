// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin scan (#66): it finds plugins in plugin host processes, blocklists the files whose plugins crash or hang
// so the scan always finishes, caches what it found by the file's path, size and modification time, rescans the files
// whose plugins were reactivated from the blocklist, and keeps the blocklist across restarts and rescans (#2946).
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/settings/usersettings.h"
#include "testutils/commandholds.h"
#include "testutils/heldjob.h"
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
#include <string_view>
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
	// The engine starts the tests' plugin host, however long a loaded machine takes for it.
	void useTestHost(Engine& engine)
	{
		engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
		engine.pluginHosts().setLaunchTimeout(test::g_waitTimeout);
	}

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

	// What the next startup scan reports. The engine keeps its settings in memory, so it ran none of its own.
	Json startupScanAndWait(Engine& engine, Client& client)
	{
		engine.pluginManager().startStartupScan();
		const std::optional<Json> scanned = test::waitForEvent(client, "plugins.scanned");
		INFO("plugins.scanned did not arrive");
		REQUIRE(scanned.has_value());
		return scanned.value_or(Json::object());
	}

	// The paths that plugins.scanFailures holds: the files the startup scan leaves out.
	std::vector<std::string> failedFiles(Client& client)
	{
		std::vector<std::string> paths;
		const Json setting = run(client, "settings.get", {{"key", "plugins.scanFailures"}});
		for (const Json& failure : setting.at("value"))
			paths.push_back(failure.at("path").get<std::string>());
		return paths;
	}

	// What plugins.changed says about the blocklist up to the next plugins.scanned, which follows it: each plugin's id
	// and whether it is on the list.
	std::vector<std::pair<std::string, bool>> blocklistChangesUntilScanned(Client& client)
	{
		std::vector<std::pair<std::string, bool>> changes;
		for (;;)
		{
			const std::optional<Message> message = client.wait(test::g_waitTimeout);
			INFO("plugins.scanned did not arrive");
			REQUIRE(message.has_value());
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event == nullptr)
				continue;
			if (event->name == "plugins.scanned")
				return changes;
			if (event->name == "plugins.changed")
				for (const Json& plugin : event->data.value("plugins", Json::array()))
					changes.emplace_back(plugin.at("id").get<std::string>(), plugin.at("blocklisted").get<bool>());
		}
	}

	// Whether a scan put an entry with this path on the blocklist.
	bool scanBlocked(const Json& scan, const std::string& path)
	{
		const Json& blocked = scan.at("blocklisted");
		return std::any_of(
			blocked.begin(), blocked.end(), [&path](const Json& entry) { return entry.at("path") == path; });
	}

	// plugins.get's result once the engine knows the plugin, which a scan at startup finds.
	Json waitUntilKnown(Client& client, const std::string& id)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		Json state = run(client, "plugins.get");
		while (findPlugin(state, id).is_null() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			state = run(client, "plugins.get");
		}
		REQUIRE(!findPlugin(state, id).is_null());
		return state;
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

	// Copies the CLAP gain test plugin into a folder and returns its path.
	std::string copyGain(const std::filesystem::path& folder)
	{
		std::filesystem::create_directories(folder);
		const std::filesystem::path source =
			std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-gain.clap";
		const std::filesystem::path file = folder / source.filename();
		copyRecursive(source, file);
		return file.u8string();
	}

	constexpr const char* g_clapGain = "clap:org.gnubase.test.gain";

	// The files in the plugins.scanCache setting of a settings folder.
	std::vector<std::string> cachedFiles(const std::filesystem::path& settingsDirectory)
	{
		const Json cache = settings::Store(settings::userFormat(), settingsDirectory).value("plugins.scanCache");
		std::vector<std::string> paths;
		for (const Json& entry : cache)
			paths.push_back(entry.at("path").get<std::string>());
		return paths;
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
	useTestHost(engine);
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
	// Only the crash is held against the file at the next start: the other one hung within less than the default
	// timeout, which a slow plugin may do too.
	CHECK(failedFiles(client) == std::vector<std::string>{crash});
}

TEST_CASE("plugins.scan caches a file's plugins by its path, size and modification time", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "one");
	const std::string path = file.string();

	Engine engine;
	useTestHost(engine);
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
	useTestHost(engine);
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
	useTestHost(engine);
	REQUIRE(findFile(scanAndWait(client, {path}, 1000), path).at("cached") == false);
	const Json again = scanAndWait(client, {path}, 1000);
	REQUIRE(findFile(again, path).at("cached") == true);
}

TEST_CASE("plugins.scan scans a file again that an older version of the scan cached", "[integration]")
{
	const std::string file =
		(std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "vst3" / "gnubase-test-ara.vst3").u8string();
	const auto withAra = [&file](Client& client)
	{
		const Json known = run(client, "plugins.get");
		for (const Json& plugin : known.at("plugins"))
			if (plugin.at("path") == file)
				return plugin.at("features").dump().find("ara:supported") != std::string::npos;
		return false;
	};
	Json cache;
	{
		Engine engine;
		useTestHost(engine);
		Client client(engine);
		scanAndWait(client, std::vector<std::string>{file});
		CHECK(withAra(client));
		cache = run(client, "settings.get", {{"key", "plugins.scanCache"}}).at("value");
	}
	// An entry from before scans looked for ARA in VST3 plugins (#185).
	REQUIRE(cache.size() == 1);
	REQUIRE(cache.at(0).erase("version") == 1);
	cache.at(0).at("plugins").at(0).at("features") = Json::array();

	Engine engine;
	useTestHost(engine);
	Client client(engine);
	run(client, "settings.set", {{"key", "plugins.scanCache"}, {"value", cache}});
	CHECK(findFile(scanAndWait(client, std::vector<std::string>{file}), file).at("cached") == false);
	CHECK(withAra(client));
	CHECK(findFile(scanAndWait(client, std::vector<std::string>{file}), file).at("cached") == true);
}

TEST_CASE(
	"a scan asks whether plugins support 64-bit float processing, also of files cached before it did", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "gain");
	const std::string path = file.string();
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);
	const auto cachedPrecision = [&client]
	{
		return run(client, "settings.get", {{"key", "plugins.scanCache"}})
			.at("value")
			.at(0)
			.at("plugins")
			.at(0)
			.at("doublePrecision");
	};

	scanAndWait(client, {path}, 30000);
	CHECK(findPlugin(run(client, "plugins.get"), "test:gain").at("doublePrecision") == true);
	CHECK(cachedPrecision() == true);

	// An entry that doesn't say it, as an older GNUbase wrote them, doesn't answer: the file is scanned once more.
	Json cache = run(client, "settings.get", {{"key", "plugins.scanCache"}}).at("value");
	cache.at(0).at("plugins").at(0).erase("doublePrecision");
	run(client, "settings.set", {{"key", "plugins.scanCache"}, {"value", cache}});
	CHECK(findFile(scanAndWait(client, {path}, 30000), path).at("cached") == false);
	CHECK(cachedPrecision() == true);
	CHECK(findFile(scanAndWait(client, {path}, 30000), path).at("cached") == true);
}

TEST_CASE("plugins.reactivate rescans the plugins it takes off the blocklist", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "gain.test";
	writeFile(file, "gain");
	const std::string path = file.string();

	Engine engine;
	useTestHost(engine);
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
	useTestHost(engine);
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

TEST_CASE("Remove Unavailable Plug-ins is refused while a scan runs", "[integration]")
{
	const test::TempDir dir;
	const std::string gain = scanPath(dir.path(), "gain.test");
	test::CommandHolds holds; // declared before the engine: its command thread waits in hold()
	Engine engine;
	const test::ReleaseHolds releaseHolds{holds};
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	engine.registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
		[&holds](CommandContext&) { return holds.hold(); });
	Client client(engine);
	run(client, "plugins.collectionAdd", {{"kind", "effect"}, {"name", "Mine"}});
	run(client, "plugins.collectionSetEntries",
		{{"kind", "effect"}, {"name", "Mine"}, {"entries", Json::array({{{"type", "plugin"}, {"id", "test:gone"}}})}});

	// The command comes right after the scan started: what the scan finds is applied by a later command.
	client.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	client.send("plugins.scan", {{"paths", {gain}}});
	const RequestId removal = client.send("plugins.removeUnavailable");
	holds.release(1);
	std::string refused;
	bool scanned = false;
	while (refused.empty() || !scanned)
	{
		const std::optional<Message> message = client.wait(test::g_waitTimeout);
		REQUIRE(message.has_value());
		if (const auto* result = message ? std::get_if<Result>(&*message) : nullptr;
			result != nullptr && result->request == removal)
			refused = result->error;
		if (const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			event != nullptr && event->name == "plugins.scanned")
			scanned = true;
	}
	CHECK(refused == "a plugin scan runs, which may still find plugins");

	// Once it is done, the plugin that it didn't find goes.
	CHECK(run(client, "plugins.removeUnavailable").at("removed") == Json::array({"test:gone"}));
}

TEST_CASE("a scan's timeout is for its plugin and not for starting its host", "[integration]")
{
	const test::TempDir dir;
	const std::string hang = scanPath(dir.path(), "hang.test");

	Engine engine;
	useTestHost(engine);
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
	useTestHost(engine);
	Client client(engine);
	run(client, "settings.set", {{"key", "plugins.folders"}, {"value", Json::array({folder.string()})}});

	engine.pluginManager().startStartupScan();
	auto loading = engine.pluginHosts().load({"test:gain", "", "GNUbase"});
	// The scan gives the file 30 s. A plugin that waited for it would take longer than this, and a busy machine may
	// need most of it to start the host.
	REQUIRE(loading.wait_for(std::chrono::seconds(25)) == std::future_status::ready);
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
			{"COMMONPROGRAMFILES(X86)", R"(C:\Program Files (x86)\Common Files)"},
			{"LOCALAPPDATA", R"(C:\Users\ann\AppData\Local)"}, {"CLAP_PATH", R"(C:\Clap\One;C:\Clap\Two)"}}),
		Json::array({R"(D:\My Plugins)"}));
	CHECK(has(windows, std::filesystem::path(R"(C:\Program Files\Common Files)") / "CLAP"));
	CHECK(has(windows, std::filesystem::path(R"(C:\Program Files\Common Files)") / "VST3"));
	CHECK(has(windows, std::filesystem::path(R"(C:\Program Files (x86)\Common Files)") / "CLAP"));
	CHECK(has(windows, std::filesystem::path(R"(C:\Program Files (x86)\Common Files)") / "VST3"));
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
	CHECK(has(macos, std::filesystem::path("/Library/Audio/Plug-Ins/Components")));
	CHECK(has(macos, std::filesystem::path("/System/Library/Components")));
	CHECK(has(macos, std::filesystem::path("/Users/ann/Library/Audio/Plug-Ins/Components")));
	CHECK(has(macos, std::filesystem::path("/opt/clap")));
	CHECK(has(macos, std::filesystem::path("/opt/mine")));

	const std::vector<std::filesystem::path> linux = plugins::pluginFolders(Os::Linux,
		environment({{"HOME", "/home/ann"}, {"CLAP_PATH", "/opt/clap"}, {"LV2_PATH", "/opt/a:/opt/b"}}),
		Json::array({"/opt/mine"}));
	CHECK(has(linux, std::filesystem::path("/usr/lib/lv2")));
	CHECK(has(linux, std::filesystem::path("/home/ann/.lv2")));
	CHECK(has(linux, std::filesystem::path("/opt/a")));
	CHECK(has(linux, std::filesystem::path("/opt/b")));
	CHECK(has(linux, std::filesystem::path("/home/ann/.clap")));
	CHECK(has(linux, std::filesystem::path("/home/ann/.vst3")));
	CHECK(has(linux, std::filesystem::path("/usr/lib/clap")));
	CHECK(has(linux, std::filesystem::path("/usr/lib/vst3")));
	CHECK(has(linux, std::filesystem::path("/usr/lib32/vst3")));
	CHECK(has(linux, std::filesystem::path("/opt/clap")));
	CHECK(has(linux, std::filesystem::path("/opt/mine")));

	// The switch tests set leaves out the OS's standard folders and CLAP_PATH, keeping only plugins.folders.
	const std::vector<std::filesystem::path> isolated = plugins::pluginFolders(Os::Linux,
		environment(
			{{plugins::g_noStandardPluginFoldersVariable, "1"}, {"HOME", "/home/ann"}, {"CLAP_PATH", "/opt/clap"}}),
		Json::array({"/opt/mine"}));
	CHECK(isolated == std::vector<std::filesystem::path>{std::filesystem::path("/opt/mine")});
}

TEST_CASE("a plugin folder that is a link to another one is not scanned again", "[unit]")
{
	const test::TempDir dir;
	const std::filesystem::path folder = dir.path() / "lib";
	const std::filesystem::path link = dir.path() / "lib64"; // as Arch Linux's /usr/lib64
	std::filesystem::create_directories(folder / "lv2");
	std::filesystem::create_directories(dir.path() / "other");
	std::error_code error;
	std::filesystem::create_directory_symlink(folder, link, error);
	if (error)
		SKIP("this account can't make symbolic links: " + error.message()); // Windows without developer mode
	const auto none = [](const char* name) -> std::optional<std::filesystem::path>
	{
		if (std::string_view(name) != plugins::g_noStandardPluginFoldersVariable)
			return std::nullopt;
		return std::filesystem::path("1");
	};
	const std::vector<std::filesystem::path> folders = plugins::pluginFolders(files::Os::Linux, none,
		Json::array({(folder / "lv2").u8string(), (link / "lv2").u8string(), (dir.path() / "other").u8string(),
			(dir.path() / "missing").u8string()}));
	CHECK(folders == std::vector<std::filesystem::path>{folder / "lv2", dir.path() / "other", dir.path() / "missing"});
}

TEST_CASE("FST plugin folders are the OS standard folders, VST_PATH and plugins.fstFolders", "[unit]")
{
	using files::Os;
	using Paths = std::vector<std::filesystem::path>;
	const auto environment = [](const std::map<std::string, std::string>& variables)
	{
		return [variables](const char* name) -> std::optional<std::filesystem::path>
		{
			const auto found = variables.find(name);
			return found == variables.end() ? std::nullopt : std::optional(std::filesystem::u8path(found->second));
		};
	};
	const std::filesystem::path programs = R"(C:\Program Files)";
	CHECK(plugins::fstPluginFolders(Os::Windows,
			  environment({{"PROGRAMFILES", programs.u8string()}, {"VST_PATH", R"(C:\One;C:\Two)"}}),
			  Json::array({R"(D:\Mine)"})) ==
		Paths{programs / "VSTPlugins", programs / "Common Files" / "VST2", R"(C:\One)", R"(C:\Two)", R"(D:\Mine)"});
	CHECK(plugins::fstPluginFolders(Os::MacOs, environment({{"HOME", "/Users/ann"}}), Json::array()) ==
		Paths{"/Library/Audio/Plug-Ins/VST", std::filesystem::path("/Users/ann") / "Library/Audio/Plug-Ins/VST"});
	CHECK(plugins::fstPluginFolders(
			  Os::Linux, environment({{"HOME", "/home/ann"}, {"VST_PATH", "/a:/b"}}), Json::array({"/c"})) ==
		Paths{"/usr/lib/vst", "/usr/local/lib/vst", std::filesystem::path("/home/ann") / ".vst", "/a", "/b", "/c"});
	CHECK(
		plugins::fstPluginFolders(Os::Linux,
			environment({{plugins::g_noStandardPluginFoldersVariable, "1"}, {"HOME", "/home/ann"}, {"VST_PATH", "/a"}}),
			Json::array({"/c"})) == Paths{"/c"});

	// An empty variable is as good as none, for these folders and the others.
	const files::Environment empty = environment(
		{{plugins::g_noStandardPluginFoldersVariable, ""}, {"HOME", ""}, {"PROGRAMFILES", ""}, {"VST_PATH", ""}});
	CHECK(plugins::fstPluginFolders(Os::Windows, empty, Json::array()).empty());
	CHECK(plugins::fstPluginFolders(Os::MacOs, empty, Json::array()) == Paths{"/Library/Audio/Plug-Ins/VST"});
	CHECK(plugins::fstPluginFolders(Os::Linux, empty, Json::array()) == Paths{"/usr/lib/vst", "/usr/local/lib/vst"});
	CHECK(plugins::pluginFolders(Os::Linux, empty, Json::array()) ==
		Paths{"/usr/lib/clap", "/usr/local/lib/clap", "/usr/lib/vst3", "/usr/lib32/clap", "/usr/lib32/vst3",
			"/usr/lib/lv2", "/usr/lib64/lv2", "/usr/lib32/lv2", "/usr/local/lib/lv2", "/usr/local/lib/vst3"});
}

TEST_CASE("plugins.scan finds FST plugins in their own folders and passes over other libraries", "[integration]")
{
#ifdef _WIN32
	const std::string extension = ".dll";
#elif defined(__APPLE__)
	const std::string extension = ".vst";
#else
	const std::string extension = ".so";
#endif
	const test::TempDir dir;
	const std::filesystem::path testPlugins = GNUBASE_TEST_PLUGINS_DIR;
	const std::filesystem::path fst = testPlugins / "fst" / ("gnubase-test-gain" + extension);
	std::filesystem::create_directories(dir.path() / "fst" / "nested");
	std::filesystem::create_directories(dir.path() / "other");
	const std::filesystem::path plugin = dir.path() / "fst" / "nested" / fst.filename();
	copyRecursive(fst, plugin);
	copyRecursive(fst, dir.path() / "other" / fst.filename());
	// A library that is no FST plugin; on macOS a bundle's executable has the bundle's name.
	const std::filesystem::path library = dir.path() / "fst" / ("gnubase-test-gain" + extension);
	copyRecursive(testPlugins / "clap" / "gnubase-test-gain.clap", library);

	Engine engine;
	Client client(engine);
	run(client, "settings.set",
		{{"key", "plugins.folders"}, {"value", Json::array({(dir.path() / "other").u8string()})}});
	run(client, "settings.set",
		{{"key", "plugins.fstFolders"}, {"value", Json::array({(dir.path() / "fst").u8string()})}});
	const Json scan = scanAndWait(client, Json::object());
	CHECK(scan.at("plugins").size() == 2);
	CHECK(scan.at("blocklisted").empty());
	const Json found = findFile(scan, plugin.u8string());
	REQUIRE(!found.is_null());
	CHECK(found.at("format") == "fst");
	REQUIRE(found.at("plugins").size() == 1);
	const Json known = findPlugin(run(client, "plugins.get"), found.at("plugins").at(0).get<std::string>());
	REQUIRE(!known.is_null());
	CHECK(known.at("name") == "GNUbase Test Gain");
	CHECK(known.at("kind") == "effect");
	const Json passed = findFile(scan, library.u8string());
	REQUIRE(!passed.is_null());
	CHECK(passed.at("plugins").empty());

	// The empty result is cached too, so the library loads once.
	CHECK(findFile(scanAndWait(client, Json::object()), library.u8string()).at("cached") == true);
}

TEST_CASE("plugins.scan finds a plugin file whose path has letters beyond ASCII", "[integration]")
{
	const test::TempDir dir;
	// "Gerät 音": the last letter is in no Western code page.
	const std::string gain = copyGain(dir.path() / std::filesystem::u8path("Ger\xC3\xA4t \xE9\x9F\xB3"));
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);

	const Json scan = scanAndWait(client, std::vector<std::string>{gain});
	INFO(scan.dump());
	const Json file = findFile(scan, gain);
	REQUIRE(!file.is_null());
	CHECK(file.at("plugins") == Json::array({g_clapGain}));
}

TEST_CASE("plugins.scan finds, lists and saves a plugin whose name and vendor aren't UTF-8", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path settingsDir = dir.path() / "settings";
	const std::string file = scanPath(dir.path(), "notutf8.test");
	{
		Engine engine(audio::makeBackends(), settingsDir);
		useTestHost(engine);
		Client client(engine);
		const Json scan = scanAndWait(client, std::vector<std::string>{file});
		CHECK(findFile(scan, file).at("plugins") == Json::array({"test:notutf8"}));

		const Json plugin = findPlugin(run(client, "plugins.get"), "test:notutf8");
		REQUIRE(!plugin.is_null());
		CHECK(plugin.at("name") == "GNUbase Test Fl\xEF\xBF\xBDgel");
		CHECK(plugin.at("vendor") == "Kl\xEF\xBF\xBDnge");
	}
	const Json cache = settings::Store(settings::userFormat(), settingsDir).value("plugins.scanCache");
	REQUIRE(cache.size() == 1);
	const Json& saved = cache.at(0).at("plugins").at(0);
	CHECK(saved.at("name") == "GNUbase Test Fl\xEF\xBF\xBDgel");
	CHECK(saved.at("vendor") == "Kl\xEF\xBF\xBDnge");
	CHECK(saved.at("version") == "1\xEF\xBF\xBD");
	CHECK(saved.at("features") == Json::array({"instrument", "fl\xEF\xBF\xBDgel"}));
}

TEST_CASE("plugins.scan applies what it finds when the settings can't be written (#3311)", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path settingsDir = dir.path() / "settings";
	std::filesystem::create_directories(settingsDir);
	const std::string gain = scanPath(dir.path(), "gain.test");
	// A file that hangs after it, so that the scan is still going when what the gain brought has been applied.
	const std::string hang = scanPath(dir.path(), "hang.test");
	Engine engine(audio::makeBackends(), settingsDir);
	useTestHost(engine);
	Client client(engine);
	// A file in the place of the settings folder: nothing can be written any more, as on a full disk or while another
	// GNUbase holds the settings' lock.
	std::filesystem::remove_all(settingsDir);
	writeFile(settingsDir, "no folder");

	// The scan goes on: the plugin it finds is known and works in this run, and the file that fails is reported. The
	// gain comes first, in a call of its own whose only failing write is the cache, so what it couldn't save stays
	// with the scan until the scan's end reports it.
	const Json started = run(client, "plugins.scan", Json{{"paths", Json::array({gain, hang})}, {"timeout", 2000}});
	CHECK(started.at("started") == true);
	std::optional<Json> reported;
	bool applied = false; // the gain became known before the scan was done with all files
	while (!reported)
	{
		const std::optional<Message> message = client.wait(test::g_waitTimeout);
		INFO("plugins.scanned did not arrive");
		REQUIRE(message.has_value());
		const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
		if (event == nullptr)
			continue;
		if (event->name == "plugins.scanned")
			reported = event->data;
		else if (event->name == "plugins.changed")
			for (const Json& id : event->data.value("added", Json::array()))
				applied = applied || id == "test:gain";
	}
	REQUIRE(applied);
	const Json scan = *reported;
	REQUIRE(!findFile(scan, gain).is_null());
	CHECK(findFile(scan, gain).at("plugins") == Json::array({"test:gain"}));
	CHECK(scanBlocked(scan, hang));
	const Json known = findPlugin(run(client, "plugins.get"), "test:gain");
	REQUIRE(!known.is_null());
	CHECK(known.at("path") == gain);
	// What couldn't be saved is in the report, and the log: the cache that the file before the hanging one couldn't
	// have saved when the scan was not done yet.
	REQUIRE(scan.contains("warnings"));
	const Json& warnings = scan.at("warnings");
	CHECK(std::any_of(warnings.begin(), warnings.end(),
		[](const Json& warning) { return warning.get<std::string>().find("the scan cache") != std::string::npos; }));
	CHECK(run(client, "settings.get", {{"key", "plugins.scanCache"}}).at("value") == Json::array());

	// Once the settings can be written again, the next scan saves what it finds.
	std::filesystem::remove(settingsDir);
	std::filesystem::create_directories(settingsDir);
	const Json saved = scanAndWait(client, Json{{"paths", Json::array({gain})}, {"timeout", 30000}},
		[&gain](const Json& data) { return !findFile(data, gain).is_null(); });
	CHECK(!saved.contains("warnings"));
	CHECK(cachedFiles(settingsDir) == std::vector<std::string>{gain});
}

#ifdef __linux__
TEST_CASE("a plugin file whose name isn't UTF-8 stays out of a scan of folders (#3311)", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path folder = dir.path() / "plugins";
	const std::string gain = copyGain(folder);
	// Linux allows any bytes in a file name, and a plugin's file may have one that no UTF-8 text has.
	const std::string name = std::string("b\xE4") + "d.clap";
	writeFile(folder / name, "plugin");
	const std::filesystem::path settingsDir = dir.path() / "settings";
	std::filesystem::create_directories(settingsDir);
	{
		settings::Store store(settings::userFormat(), settingsDir);
		REQUIRE(store.set("plugins.folders", Json::array({folder.u8string()})));
	}

	Engine engine(audio::makeBackends(), settingsDir);
	useTestHost(engine);
	Client client(engine);
	// The file that loads is found and saved: the odd name keeps neither the scan nor its results from being saved.
	const Json scan = scanAndWait(
		client, Json{{"timeout", 30000}}, [&gain](const Json& data) { return !findFile(data, gain).is_null(); });
	CHECK(findFile(scan, gain).at("plugins") == Json::array({g_clapGain}));
	CHECK(cachedFiles(settingsDir) == std::vector<std::string>{gain});
	CHECK(failedFiles(client).empty());
}
#endif

TEST_CASE("plugins.scan works when GNUbase's folder has letters beyond ASCII", "[integration]")
{
	const test::TempDir dir;
	std::filesystem::path folder;
	SECTION("letters of a Western code page")
	{
		folder = dir.path() / std::filesystem::u8path("Ger\xC3\xA4t");
	}
	SECTION("a letter in no Western code page")
	{
		folder = dir.path() / std::filesystem::u8path("Ger\xC3\xA4t \xE9\x9F\xB3");
	}
	std::filesystem::create_directories(folder);
	const std::filesystem::path original = std::filesystem::u8path(GNUBASE_PLUGINHOST);
	const std::filesystem::path host = folder / original.filename();
	std::filesystem::copy_file(original, host);
	const std::string gain = scanPath(dir.path(), "gain.test");

	Engine engine;
	engine.pluginHosts().setExecutable(host);
	Client client(engine);
	const Json scan = scanAndWait(client, std::vector<std::string>{gain});
	INFO(scan.dump());
	const Json file = findFile(scan, gain);
	REQUIRE(!file.is_null());
	CHECK(file.at("plugins").size() == 1);
	CHECK(scan.at("blocklisted") == Json::array());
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
	const Json plugin = findPlugin(waitUntilKnown(client, "clap:org.gnubase.test.gain"), "clap:org.gnubase.test.gain");
	CHECK(plugin.at("path") == pluginFile.u8string());
	CHECK(std::find(plugin.at("collections").begin(), plugin.at("collections").end(), "Default") !=
		plugin.at("collections").end());
}

TEST_CASE("a plugin blocklisted for crashing twice stays on the blocklist after a restart", "[integration]")
{
	const test::TempDir dir;
	const std::string id = "clap:org.gnubase.test.gain";
	const std::string path = copyGain(dir.path() / "plugins");
	const std::filesystem::path settingsDir = dir.path() / "settings";
	std::filesystem::create_directories(settingsDir);
	{
		settings::Store store(settings::userFormat(), settingsDir);
		REQUIRE(store.set("plugins.folders", Json::array({(dir.path() / "plugins").u8string()})));
	}

	{
		Engine engine(audio::makeBackends(), settingsDir);
		Client client(engine);
		waitUntilKnown(client, id);
		plugins::HostManager& hosts = engine.pluginHosts();
		const std::unique_ptr<plugin::remote::RemotePlugin> remote = hosts.create({id, path, "GNUbase"});
		REQUIRE(remote->init());
		const uint64_t instance = hosts.instanceOf(*remote);
		for (const int repeat : {1, 2})
		{
			REQUIRE(hosts.kill(remote->host()->processId()));
			const std::optional<Json> failed = test::waitForEvent(
				client, "plugin.failed", [repeat](const Json& data) { return data.at("repeat") == repeat; });
			REQUIRE(failed.has_value());
			CHECK(failed.value_or(Json::object()).at("blocklisted") == (repeat == 2));
			if (repeat == 2)
				break;
			run(client, "pluginhost.reload", {{"instance", instance}});
			REQUIRE(test::waitForEvent(client, "plugin.recovered").has_value());
		}
		CHECK(findPlugin(run(client, "plugins.get"), id).at("blocklisted") == true);
	}

	// The scan at the next start finds the plugin in its cache, which says nothing about how it runs.
	Engine engine(audio::makeBackends(), settingsDir);
	Client client(engine);
	const Json restarted = waitUntilKnown(client, id);
	CHECK(findPlugin(restarted, id).at("blocklisted") == true);
	CHECK(findPlugin(restarted, id).at("collections") == Json::array());
	const Json entry = findBlocked(restarted, path);
	REQUIRE(!entry.is_null());
	CHECK(entry.at("id") == id);
	CHECK(entry.at("reason") == "crashed");

	// Neither does a scan the user asks for take it off; plugins.reactivate does, and the rescan it starts finds it.
	// The startup scan may still run, as the cache's plugins are known before it. Scans run one after the other, so
	// once the one with the other file, which the startup scan doesn't look at, is done, the next is the rescan.
	const std::string other = copyGain(dir.path() / "other");
	const Json scanned = scanAndWait(client, {{"paths", {path, other}}, {"timeout", 30000}},
		[&other](const Json& data) { return !findFile(data, other).is_null(); });
	REQUIRE(!findFile(scanned, path).is_null());
	CHECK(findPlugin(run(client, "plugins.get"), id).at("blocklisted") == true);
	run(client, "plugins.reactivate", {{"plugins", Json::array({id})}});
	// The startup scan may report only now, as the plugin was known from the cache before: a rescan doesn't take it.
	const std::optional<Json> rescanned = test::waitForEvent(client, "plugins.scanned",
		[&path](const Json& scan)
		{
			const Json file = findFile(scan, path);
			return !file.is_null() && file.at("cached") == false;
		});
	REQUIRE(rescanned.has_value());
	const Json reactivated = run(client, "plugins.get");
	CHECK(reactivated.at("blocklist") == Json::array());
	CHECK(findPlugin(reactivated, id).at("blocklisted") == false);
}

TEST_CASE("a scan takes only its own entry for a file off the blocklist", "[integration]")
{
	const test::TempDir dir;
	const std::string path = scanPath(dir.path(), "gain.test");

	Engine engine;
	useTestHost(engine);
	Client client(engine);
	// The file failed a scan, and two of its plugins failed while they ran.
	const Json gain = {{"id", "test:gain"}, {"path", path}, {"reason", "crashed"}};
	const Json other = {{"id", "test:other"}, {"path", path}, {"reason", "hung"}};
	run(client, "settings.set",
		{{"key", "plugins.blocklist"},
			{"value", Json::array({gain, {{"id", path}, {"path", path}, {"reason", "crashed"}}, other})}});

	run(client, "plugins.scan", {{"paths", Json::array({path})}, {"timeout", 30000}});
	const std::vector<std::pair<std::string, bool>> changes = blocklistChangesUntilScanned(client);
	CHECK(run(client, "plugins.get").at("blocklist") == Json::array({gain, other}));
	// The events say the same: the file's entry is off the list, and neither of the runtime entries.
	CHECK(std::count(changes.begin(), changes.end(), std::pair<std::string, bool>{path, false}) == 1);
	for (const auto& [id, blocklisted] : changes)
		CHECK((blocklisted || id == path));

	// Reactivating one plugin of the file leaves the other's entry alone, also after the rescan.
	run(client, "plugins.reactivate", {{"plugins", Json::array({"test:gain"})}});
	REQUIRE(test::waitForEvent(client, "plugins.scanned").has_value());
	const Json state = run(client, "plugins.get");
	CHECK(state.at("blocklist") == Json::array({other}));
	CHECK(findPlugin(state, "test:gain").at("blocklisted") == false);
}

TEST_CASE("the startup scan does not load an unchanged file that failed a scan again", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path folder = dir.path() / "plugins";
	const std::string gain = copyGain(folder);
	const std::filesystem::path brokenFile = folder / "broken.clap";
	writeFile(brokenFile, "no plugin");
	const std::string broken = brokenFile.u8string();

	Engine engine;
	useTestHost(engine);
	Client client(engine);
	run(client, "settings.set", {{"key", "plugins.folders"}, {"value", Json::array({folder.u8string()})}});
	// Entries from before the scan kept a failed file's modification time and size: each is tried once more.
	run(client, "settings.set",
		{{"key", "plugins.blocklist"},
			{"value",
				Json::array({{{"id", broken}, {"path", broken}, {"reason", "hung"}},
					{{"id", gain}, {"path", gain}, {"reason", "hung"}}})}});

	const Json first = startupScanAndWait(engine, client);
	CHECK(scanBlocked(first, broken));
	CHECK(!findFile(first, gain).is_null());
	CHECK(!findBlocked(run(client, "plugins.get"), broken).is_null());
	CHECK(findBlocked(run(client, "plugins.get"), gain).is_null());

	// Unchanged: not tried again, and still listed.
	const Json second = startupScanAndWait(engine, client);
	CHECK(!scanBlocked(second, broken));
	CHECK(!findFile(second, gain).is_null());
	CHECK(!findBlocked(run(client, "plugins.get"), broken).is_null());

	// A scan the user asks for tries it again.
	CHECK(scanBlocked(scanAndWait(client, Json::object()), broken));

	// So does the startup scan once the file changed.
	writeFile(brokenFile, "still no plugin");
	CHECK(scanBlocked(startupScanAndWait(engine, client), broken));
	CHECK(!scanBlocked(startupScanAndWait(engine, client), broken));

	// Reactivating tries it at once, and it fails again.
	run(client, "plugins.reactivate", {{"plugins", Json::array({broken})}});
	const std::optional<Json> rescanned = test::waitForEvent(client, "plugins.scanned");
	REQUIRE(rescanned.has_value());
	CHECK(scanBlocked(rescanned.value_or(Json::object()), broken));
	CHECK(!scanBlocked(startupScanAndWait(engine, client), broken));

	// An entry that is gone from the list, as a settings file edited by hand leaves it, holds nothing back.
	run(client, "settings.set", {{"key", "plugins.blocklist"}, {"value", Json::array()}});
	CHECK(scanBlocked(startupScanAndWait(engine, client), broken));

	// A deleted file stays listed until it is reactivated, which has nothing to scan then.
	std::filesystem::remove(brokenFile);
	CHECK(!scanBlocked(startupScanAndWait(engine, client), broken));
	CHECK(!findBlocked(run(client, "plugins.get"), broken).is_null());
	CHECK(failedFiles(client) == std::vector<std::string>{broken});
	run(client, "plugins.reactivate", {{"plugins", Json::array({broken})}});
	CHECK(run(client, "plugins.get").at("blocklist") == Json::array());
	// Nothing is kept of a file that is off the list.
	CHECK(failedFiles(client).empty());
}

TEST_CASE("a cached answer from before a file failed does not take it off the blocklist", "[integration]")
{
	const test::TempDir dir;
	const std::string gain = scanPath(dir.path(), "gain.test");
	const std::string crash = scanPath(dir.path(), "crash.test");

	Engine engine;
	useTestHost(engine);
	Client client(engine);
	scanAndWait(client, {gain, crash}, 30000);

	// A scan queued while another one runs takes its copy of the cache then, so it still answers for a file that the
	// running one finds failing. Such an answer is put together here: an entry for the file with the stamp it failed
	// with.
	const Json failures = run(client, "settings.get", {{"key", "plugins.scanFailures"}}).at("value");
	REQUIRE(failures.size() == 1);
	Json stale = run(client, "settings.get", {{"key", "plugins.scanCache"}}).at("value").at(0);
	for (const char* key : {"path", "modified", "size"})
		stale[key] = failures.at(0).at(key);
	run(client, "settings.set", {{"key", "plugins.scanCache"}, {"value", Json::array({stale})}});

	const Json scan = scanAndWait(client, {crash}, 30000);
	CHECK(findFile(scan, crash).is_null());
	CHECK(!findBlocked(run(client, "plugins.get"), crash).is_null());
	CHECK(failedFiles(client) == std::vector<std::string>{crash});
}

TEST_CASE("the startup scan tries files again whose plugin host could not start", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path folder = dir.path() / "plugins";
	const std::string gain = copyGain(folder);

	Engine engine;
	engine.pluginHosts().setExecutable(dir.path() / "no-such-pluginhost");
	Client client(engine);
	run(client, "settings.set", {{"key", "plugins.folders"}, {"value", Json::array({folder.u8string()})}});
	CHECK(scanBlocked(startupScanAndWait(engine, client), gain));

	// That was not the file's fault, so the next start finds its plugin.
	useTestHost(engine);
	CHECK(!findFile(startupScanAndWait(engine, client), gain).is_null());
	CHECK(run(client, "plugins.get").at("blocklist") == Json::array());

	// The same after a real failure, once the user reactivated the file while no host could start.
	const std::filesystem::path brokenFile = folder / "broken.clap";
	writeFile(brokenFile, "no plugin");
	const std::string broken = brokenFile.u8string();
	CHECK(scanBlocked(startupScanAndWait(engine, client), broken));
	engine.pluginHosts().setExecutable(dir.path() / "no-such-pluginhost");
	run(client, "plugins.reactivate", {{"plugins", Json::array({broken})}});
	REQUIRE(test::waitForEvent(client, "plugins.scanned").has_value());
	const Json noHost = findBlocked(run(client, "plugins.get"), broken);
	REQUIRE(!noHost.is_null());
	useTestHost(engine);

	// It is tried again, and the entry then says why the file fails and no longer that no host could start.
	engine.pluginManager().startStartupScan();
	const std::vector<std::pair<std::string, bool>> changes = blocklistChangesUntilScanned(client);
	const Json entry = findBlocked(run(client, "plugins.get"), broken);
	REQUIRE(!entry.is_null());
	CHECK(entry.at("reason") != noHost.at("reason"));
	CHECK(std::count(changes.begin(), changes.end(), std::pair<std::string, bool>{broken, true}) == 1);
}

TEST_CASE("a project opened before the scan is done gets its plugins once their files are scanned", "[integration]")
{
	const test::TempDir dir;
	const std::string gain = copyGain(dir.path() / "plugins");
	const std::string hang = scanPath(dir.path(), "hang.test");
	const std::string project = (dir.path() / "song.dawproject").u8string();
	const auto target = [](uint64_t slot) { return Json{{"type", "plugin"}, {"slot", slot}, {"parameter", 1}}; };
	uint64_t channel = 0;
	uint64_t slot = 0;
	{
		Engine engine;
		useTestHost(engine);
		Client client(engine);
		run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
		scanAndWait(client, std::vector<std::string>{gain});
		channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<uint64_t>();
		slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", g_clapGain}})
				   .at("slot")
				   .at("id")
				   .get<uint64_t>();
		test::waitForPlugin(client, slot);
		run(client, "parameter.set", {{"channel", channel}, {"target", target(slot)}, {"value", -6.0}});
		run(client, "project.save", {{"path", project}});
	}

	Engine engine;
	useTestHost(engine);
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "project.load", {{"path", project}});
	const auto status = [&client, slot]
	{ return run(client, "plugin.get", {{"slot", slot}}).at("slot").at("status").get<std::string>(); };
	const auto waitForStatus = [&status](const std::string& wanted)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (status() != wanted && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return status() == wanted;
	};
	REQUIRE(waitForStatus("failed")); // nothing knows the plugin yet

	// The scan finds it in the first file and then hangs in the second one, longer than this test takes.
	run(client, "plugins.scan", {{"paths", {gain, hang}}, {"timeout", 600000}});
	REQUIRE(waitForStatus("active"));
	test::waitForPlugin(client, slot); // the project knows its parameters only once the graph has it
	const Json parameter =
		run(client, "parameter.get", {{"channel", channel}, {"target", target(slot)}}).at("parameter");
	CHECK(parameter.at("value") == -6.0);
	while (const std::optional<Message> message = client.poll())
		if (const auto* event = std::get_if<Event>(&*message))
			CHECK(event->name != "plugins.scanned");
}

TEST_CASE("a slot gets its plugin from a scan whose last file and end are applied together", "[integration]")
{
	const test::TempDir dir;
	const std::string gain = copyGain(dir.path() / "plugins");
	test::CommandHolds holds; // declared before the engine: its command thread waits in hold()
	Engine engine;
	const test::ReleaseHolds releaseHolds{holds};
	useTestHost(engine);
	engine.registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
		[&holds](CommandContext&) { return holds.hold(); });
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	// The project of an engine that knew the plugin.
	const std::string project = (dir.path() / "song.dawproject").u8string();
	Json cache;
	uint64_t slot = 0;
	{
		Engine before;
		useTestHost(before);
		Client other(before);
		run(other, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
		scanAndWait(other, std::vector<std::string>{gain});
		const Json channel = run(other, "track.add", {{"type", "audio"}}).at("channel").at("id");
		slot = run(other, "plugin.insert", {{"channel", channel}, {"plugin", g_clapGain}})
				   .at("slot")
				   .at("id")
				   .get<uint64_t>();
		run(other, "project.save", {{"path", project}});
		cache = run(other, "settings.get", {{"key", "plugins.scanCache"}}).at("value");
	}
	run(client, "project.load", {{"path", project}});
	test::waitForPlugin(client, slot, "failed"); // nothing knows the plugin yet

	// The command thread is held right after it started the scan. The cache answers for the file, so the scan is done
	// long before the hold ends, and one plugins.check applies all of it. Were it slower, the test would only show
	// less.
	run(client, "settings.set", {{"key", "plugins.scanCache"}, {"value", cache}});
	client.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	client.send("plugins.scan", {{"paths", {gain}}});
	client.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	holds.release(2);
	const auto status = [&client, slot]
	{ return run(client, "plugin.get", {{"slot", slot}}).at("slot").at("status").get<std::string>(); };
	const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (status() != "active" && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	CHECK(status() == "active");
}

TEST_CASE("a scan that GNUbase's end interrupts keeps the files it was done with", "[integration]")
{
	const test::TempDir dir;
	const std::string gain = copyGain(dir.path() / "plugins");
	const std::string hang = scanPath(dir.path(), "hang.test");
	const std::filesystem::path settingsDir = dir.path() / "settings";
	{
		Engine engine(audio::makeBackends(), settingsDir);
		useTestHost(engine);
		Client client(engine);
		run(client, "plugins.scan", {{"paths", {gain, hang}}, {"timeout", 600000}});
		REQUIRE(test::waitForEvent(client, "plugins.changed", [](const Json& data) { return data.contains("added"); }));
	}
	CHECK(cachedFiles(settingsDir) == std::vector<std::string>{gain});
}

TEST_CASE("the plugins of the scan cache are known from the start, until a scan finds them gone", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path pluginFolder = dir.path() / "plugins";
	const std::string gain = copyGain(pluginFolder);
	const std::filesystem::path settingsDir = dir.path() / "settings";
	std::filesystem::create_directories(settingsDir);
	{
		settings::Store store(settings::userFormat(), settingsDir);
		REQUIRE(store.set("plugins.folders", Json::array({pluginFolder.string()})));
	}
	{
		Engine engine(audio::makeBackends(), settingsDir);
		Client client(engine);
		waitUntilKnown(client, g_clapGain);
	}
	REQUIRE(cachedFiles(settingsDir) == std::vector<std::string>{gain});

	// Not the scan's answer: the file isn't a plugin any more, so the scan can't find it.
	std::filesystem::remove_all(std::filesystem::u8path(gain));
	writeFile(std::filesystem::u8path(gain), "not a plugin");
	{
		// An engine that starts the scan only once a client listens: the event names the plugin.
		const settings::Store store(settings::userFormat(), settingsDir);
		Engine engine;
		Client client(engine);
		for (const char* key : {"plugins.folders", "plugins.scanCache"})
			run(client, "settings.set", {{"key", key}, {"value", store.value(key)}});
		engine.pluginManager().startStartupScan();
		const std::optional<Json> changed =
			test::waitForEvent(client, "plugins.changed", [](const Json& data) { return data.contains("removed"); });
		REQUIRE(changed.has_value());
		CHECK(changed.value_or(Json::object()).at("removed") == Json::array({g_clapGain}));
	}
	{
		Engine engine(audio::makeBackends(), settingsDir);
		CHECK(engine.pluginManager().ref(g_clapGain).has_value());
		Client client(engine);
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (engine.pluginManager().ref(g_clapGain) && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		const Json state = run(client, "plugins.get");
		CHECK(findPlugin(state, g_clapGain).is_null());
		CHECK(!findBlocked(state, gain).is_null());
	}
	CHECK(cachedFiles(settingsDir).empty());

	// A file that was removed since, or whose folder isn't scanned any more, brings nothing.
	{
		settings::Store store(settings::userFormat(), settingsDir);
		REQUIRE(store.set("plugins.scanCache",
			Json::array({{{"path", (pluginFolder / "gone.clap").u8string()}, {"modified", 1}, {"size", 1},
							 {"format", "clap"},
							 {"plugins",
								 Json::array({{{"id", "clap:gone"}, {"format", "clap"}, {"formatId", "gone"},
									 {"name", "Gone"}, {"vendor", ""}, {"version", ""}}})}},
				{{"path", (dir.path() / "elsewhere.test").u8string()}, {"modified", 1}, {"size", 1}, {"format", "clap"},
					{"plugins",
						Json::array({{{"id", "clap:elsewhere"}, {"format", "clap"}, {"formatId", "elsewhere"},
							{"name", "Elsewhere"}, {"vendor", ""}, {"version", ""}}})}}})));
	}
	writeFile(dir.path() / "elsewhere.test", "plugin");
	Engine engine(audio::makeBackends(), settingsDir);
	CHECK(!engine.pluginManager().ref("clap:gone").has_value());
	CHECK(!engine.pluginManager().ref("clap:elsewhere").has_value());
}
