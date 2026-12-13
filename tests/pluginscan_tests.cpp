// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin scan (#66): it finds plugins in plugin host processes and blocklists the files whose plugins crash or
// hang, so the scan always finishes.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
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
}

TEST_CASE("plugins.scan blocklists plugins that crash or hang and finishes the scan", "[integration]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);

	const Json scan = run(
		client, "plugins.scan", {{"paths", Json::array({"crash.test", "hang.test", "gain.test"})}, {"timeout", 1000}});
	INFO(scan.dump());
	CHECK(scan.at("blocklisted").size() == 2);

	const Json state = run(client, "plugins.get");
	const Json gain = findPlugin(state, "test:gain");
	REQUIRE(!gain.is_null());
	CHECK(gain.at("path") == "gain.test");
	CHECK(gain.at("blocklisted") == false);
	const Json crashed = findBlocked(state, "crash.test");
	REQUIRE(!crashed.is_null());
	CHECK(crashed.at("reason") == "crashed");
	const Json hung = findBlocked(state, "hang.test");
	REQUIRE(!hung.is_null());
	CHECK(hung.at("reason") == "hung");
}
