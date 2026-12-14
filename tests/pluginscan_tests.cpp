// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin scan (#66): it finds plugins in plugin host processes, blocklists the files whose plugins crash or hang
// so the scan always finishes, caches what it found by the file's path, modification time and hash, and rescans the
// files whose plugins were reactivated from the blocklist.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <variant>
#include <vector>

// CMake passes the tests' host's full path (tests/pluginhost); the fallback only serves tools that compile this file
// on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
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
	Json scanAndWait(Client& client, const std::vector<std::string>& paths, int timeout = 30000)
	{
		const Json started = run(client, "plugins.scan", {{"paths", paths}, {"timeout", timeout}});
		CHECK(started.at("started") == true);
		const std::optional<Json> scanned = test::waitForEvent(client, "plugins.scanned");
		INFO("plugins.scanned did not arrive");
		REQUIRE(scanned.has_value());
		return scanned.value_or(Json::object());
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

TEST_CASE("plugins.scan caches a file's plugins by its path, modification time and hash", "[integration]")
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

	// The unchanged file comes from the cache, so no host process is needed for it.
	engine.pluginHosts().setExecutable(dir.path() / "no-such-pluginhost");
	const Json cached = scanAndWait(client, {path}, 1000);
	const Json fromCache = findFile(cached, path);
	REQUIRE(!fromCache.is_null());
	CHECK(fromCache.at("cached") == true);
	CHECK(fromCache.at("plugins") == scanned.at("plugins"));
	CHECK(cached.at("blocklisted") == Json::array());

	// Another modification time is a change: the file is scanned again, and without a host that fails.
	std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(2));
	const Json touched = scanAndWait(client, {path}, 1000);
	CHECK(findFile(touched, path).is_null());
	REQUIRE(!findBlocked(run(client, "plugins.get"), path).is_null());

	// Other content at the same modification time is a change too, through the hash. The file loads again, so the
	// scan takes it off the blocklist, as the scan of new and blocked plug-ins does.
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const std::filesystem::file_time_type written = std::filesystem::last_write_time(file);
	writeFile(file, "two");
	std::filesystem::last_write_time(file, written);
	const Json changed = scanAndWait(client, {path}, 1000);
	const Json rescanned = findFile(changed, path);
	REQUIRE(!rescanned.is_null());
	CHECK(rescanned.at("cached") == false);
	CHECK(run(client, "plugins.get").at("blocklist") == Json::array());

	// Unchanged again: the cache holds the new entry.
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
