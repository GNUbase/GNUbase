// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin manager window's engine commands (#117): plugins.get, plugins.info, plugins.setHidden,
// plugins.reactivate and the plugins.collection* commands, with the built-in plugins and, through the tests' plugin
// host, the test plugins.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "plugin/remote/proxy.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// CMake passes the tests' host's full path (tests/pluginhost); the fallback only serves tools that compile this file
// on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;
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

	// The data of the events since the last call, by name.
	std::map<std::string, std::vector<Json>> events(Client& client)
	{
		std::map<std::string, std::vector<Json>> found;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				found[event->name].push_back(event->data);
		return found;
	}

	// The plugin with this id in a plugins.get result, or null.
	Json findPlugin(const Json& state, const std::string& id)
	{
		for (const Json& plugin : state.at("plugins"))
			if (plugin.at("id") == id)
				return plugin;
		return nullptr;
	}

	// The collection with this name in a plugins.get result, or null.
	Json findCollection(const Json& state, const std::string& name)
	{
		for (const Json& collection : state.at("collections"))
			if (collection.at("name") == name)
				return collection;
		return nullptr;
	}

	// The ids of a collection's entries, folders' included.
	std::vector<std::string> entryIds(const Json& collection)
	{
		std::vector<std::string> ids;
		for (const Json& entry : collection.at("entries"))
		{
			if (entry.at("type") == "plugin")
				ids.push_back(entry.at("id").get<std::string>());
			else if (entry.at("type") == "folder")
				for (const Json& id : entry.at("plugins"))
					ids.push_back(id.get<std::string>());
		}
		return ids;
	}

	bool hasId(const std::vector<std::string>& ids, const std::string& id)
	{
		return std::find(ids.begin(), ids.end(), id) != ids.end();
	}
}

TEST_CASE("plugins.get lists the built-in plugins per format, with the Default collection active", "[unit]")
{
	Engine engine;
	Client client(engine);

	const Json state = run(client, "plugins.get");
	CHECK(state.at("formats") == Json::array({"builtin"}));
	CHECK(state.at("activeCollection") == "Default");
	CHECK(state.at("blocklist") == Json::array());

	const Json eq = findPlugin(state, "builtin:eq");
	REQUIRE(!eq.is_null());
	CHECK(eq.at("format") == "builtin");
	CHECK(eq.at("formatId") == "eq");
	CHECK(eq.at("name") == "Parametric EQ");
	CHECK(eq.at("vendor") == "GNUbase");
	CHECK(eq.at("kind") == "effect");
	CHECK(eq.at("features") == Json::array({"audio-effect"}));
	CHECK(eq.at("hidden") == false);
	CHECK(eq.at("blocklisted") == false);
	CHECK(eq.at("collections") == Json::array({"Default"}));

	const Json synth = findPlugin(state, "builtin:testSynth");
	REQUIRE(!synth.is_null());
	CHECK(synth.at("kind") == "instrument");

	// The Default collection holds every known plugin, and only it is there at first.
	const Json defaultCollection = findCollection(state, "Default");
	REQUIRE(!defaultCollection.is_null());
	CHECK(defaultCollection.at("default") == true);
	CHECK(state.at("collections").size() == 1);
	const std::vector<std::string> ids = entryIds(defaultCollection);
	CHECK(ids.size() == state.at("plugins").size());
	CHECK(hasId(ids, "builtin:eq"));
	CHECK(hasId(ids, "builtin:testSynth"));

	// plugins.info adds the instances that run in host processes.
	const Json info = run(client, "plugins.info", {{"plugin", "builtin:eq"}});
	CHECK(info.at("id") == "builtin:eq");
	CHECK(info.at("instances") == 0);
	CHECK_THAT(reject(client, "plugins.info", {{"plugin", "builtin:nothing"}}), ContainsSubstring("builtin:nothing"));
}

TEST_CASE(
	"plugins.setHidden hides a plugin from the collections and shows it again, and keeps it in the settings", "[unit]")
{
	const test::TempDir dir;
	{
		Engine engine(audio::makeBackends(), dir.path());
		Client client(engine);

		const Json hidden = run(client, "plugins.setHidden", {{"plugin", "builtin:eq"}, {"hidden", true}});
		CHECK(hidden.at("plugin").at("hidden") == true);
		const auto announced = events(client);
		REQUIRE(announced.count("plugins.changed") == 1);
		CHECK(announced.at("plugins.changed").at(0).at("plugins").at(0).at("hidden") == true);
		CHECK(run(client, "settings.get", {{"key", "plugins.hidden"}}).at("value") == Json::array({"builtin:eq"}));
		// Hidden stays in the collections, grayed out, and out of the selectors' data only.
		CHECK(findPlugin(run(client, "plugins.get"), "builtin:eq").at("collections") == Json::array({"Default"}));

		const Json shown = run(client, "plugins.setHidden", {{"plugin", "builtin:eq"}, {"hidden", false}});
		CHECK(shown.at("plugin").at("hidden") == false);
		CHECK(events(client).at("plugins.changed").at(0).at("plugins").at(0).at("hidden") == false);
		CHECK(run(client, "settings.get", {{"key", "plugins.hidden"}}).at("value") == Json::array());
		CHECK_THAT(reject(client, "plugins.setHidden", {{"plugin", "builtin:nothing"}, {"hidden", true}}),
			ContainsSubstring("builtin:nothing"));
	}
	// A restart reads the hidden plugins back.
	Engine engine(audio::makeBackends(), dir.path());
	Client client(engine);
	run(client, "plugins.setHidden", {{"plugin", "builtin:gate"}, {"hidden", true}});
	{
		Engine restarted(audio::makeBackends(), dir.path());
		Client other(restarted);
		CHECK(findPlugin(run(other, "plugins.get"), "builtin:gate").at("hidden") == true);
	}
	CHECK(findPlugin(run(client, "plugins.get"), "builtin:gate").at("hidden") == true);
}

TEST_CASE(
	"plugins.reactivate takes plugins off the blocklist, which keeps them out of the Default collection", "[unit]")
{
	Engine engine;
	Client client(engine);

	run(client, "settings.set",
		{{"key", "plugins.blocklist"},
			{"value",
				Json::array({{{"id", "builtin:eq"}, {"path", "eq.dll"}, {"reason", "crashed during the scan"}},
					{{"id", "clap:org.gnubase.test.gain"}, {"path", "gain.clap"}, {"reason", "hung"}}})}});
	Json state = run(client, "plugins.get");
	CHECK(state.at("blocklist").size() == 2);
	CHECK(findPlugin(state, "builtin:eq").at("blocklisted") == true);
	// A blocklisted plugin is installed but not loaded: it is on the blocklist, not in the Default collection.
	CHECK(!hasId(entryIds(findCollection(state, "Default")), "builtin:eq"));

	const Json reactivated = run(client, "plugins.reactivate", {{"plugins", Json::array({"builtin:eq"})}});
	CHECK(reactivated.at("reactivated") == Json::array({"builtin:eq"}));
	const auto announced = events(client);
	REQUIRE(announced.count("plugins.changed") == 1);
	CHECK(announced.at("plugins.changed").at(0).at("plugins").at(0) ==
		Json({{"id", "builtin:eq"}, {"blocklisted", false}}));
	CHECK(run(client, "settings.get", {{"key", "plugins.blocklist"}}).at("value") ==
		Json::array({{{"id", "clap:org.gnubase.test.gain"}, {"path", "gain.clap"}, {"reason", "hung"}}}));
	state = run(client, "plugins.get");
	CHECK(findPlugin(state, "builtin:eq").at("blocklisted") == false);
	CHECK(hasId(entryIds(findCollection(state, "Default")), "builtin:eq"));

	CHECK_THAT(reject(client, "plugins.reactivate", {{"plugins", Json::array({"builtin:gate"})}}),
		ContainsSubstring("not on the blocklist"));
	CHECK_THAT(reject(client, "plugins.reactivate", {{"plugins", Json::array({"builtin:eq"})}}),
		ContainsSubstring("not on the blocklist"));
}

TEST_CASE("the plugins.collection* commands create, fill, activate, rename, edit and delete collections", "[unit]")
{
	Engine engine;
	Client client(engine);

	// An empty one, one with every known plugin, and a copy of another.
	Json state = run(client, "plugins.collectionAdd", {{"name", "Live"}});
	CHECK(findCollection(state, "Live").at("entries") == Json::array());
	state = run(client, "plugins.collectionAdd", {{"name", "All"}, {"all", true}});
	CHECK(entryIds(findCollection(state, "All")) == entryIds(findCollection(state, "Default")));
	state = run(client, "plugins.collectionAdd", {{"name", "Copy"}, {"copy", "All"}});
	CHECK(entryIds(findCollection(state, "Copy")) == entryIds(findCollection(state, "Default")));
	CHECK(state.at("activeCollection") == "Default");
	REQUIRE(events(client).at("plugins.changed").size() == 3);
	CHECK_THAT(reject(client, "plugins.collectionAdd", {{"name", "Default"}}), ContainsSubstring("Default"));
	CHECK_THAT(reject(client, "plugins.collectionAdd", {{"name", "Live"}}), ContainsSubstring("Live"));
	CHECK_THAT(reject(client, "plugins.collectionAdd", {{"name", "X"}, {"copy", "Nope"}}), ContainsSubstring("Nope"));
	CHECK_THAT(reject(client, "plugins.collectionAdd", {{"name", "X"}, {"all", true}, {"copy", "All"}}),
		ContainsSubstring("exclude"));

	// Entries: plugins, a folder of plugins and a separator, as the window's drag and drop leaves them.
	const Json entries = Json::array({{{"type", "plugin"}, {"id", "builtin:eq"}},
		{{"type", "folder"}, {"name", "Dynamics"}, {"plugins", Json::array({"builtin:gate", "builtin:limiter"})}},
		{{"type", "separator"}}});
	state = run(client, "plugins.collectionSetEntries", {{"name", "Live"}, {"entries", entries}});
	CHECK(findCollection(state, "Live").at("entries") == entries);
	// A plugin can be in several collections, a folder's plugins count as in it.
	state = run(client, "plugins.get");
	CHECK(findPlugin(state, "builtin:eq").at("collections") == Json::array({"Default", "All", "Copy", "Live"}));
	CHECK(findPlugin(state, "builtin:gate").at("collections") == Json::array({"Default", "All", "Copy", "Live"}));
	CHECK(findPlugin(state, "builtin:limiter").at("collections") == Json::array({"Default", "All", "Copy", "Live"}));
	CHECK(findPlugin(state, "builtin:gainPan").at("collections") == Json::array({"Default", "All", "Copy"}));
	// Malformed entries change nothing.
	const Json before = run(client, "plugins.get");
	CHECK_THAT(reject(client, "plugins.collectionSetEntries",
				   {{"name", "Live"}, {"entries", Json::array({{{"type", "plugin"}}})}}),
		ContainsSubstring("plugin entry"));
	CHECK_THAT(reject(client, "plugins.collectionSetEntries",
				   {{"name", "Live"}, {"entries", Json::array({{{"type", "folder"}, {"name", "F"}}})}}),
		ContainsSubstring("folder entry"));
	CHECK_THAT(reject(client, "plugins.collectionSetEntries",
				   {{"name", "Live"}, {"entries", Json::array({{{"type", "separator"}, {"id", "x"}}})}}),
		ContainsSubstring("separator entry"));
	CHECK_THAT(reject(client, "plugins.collectionSetEntries", {{"name", "Nope"}, {"entries", Json::array()}}),
		ContainsSubstring("Nope"));
	CHECK(run(client, "plugins.get") == before);

	// Activating shows only the active collection's plugins in the selectors.
	events(client); // drain the events of the commands so far
	state = run(client, "plugins.collectionActivate", {{"name", "Live"}});
	CHECK(state.at("activeCollection") == "Live");
	CHECK(events(client).at("plugins.changed").at(0).at("activeCollection") == "Live");
	CHECK_THAT(reject(client, "plugins.collectionActivate", {{"name", "Nope"}}), ContainsSubstring("Nope"));

	// Renaming keeps the active one, and the Default one keeps its name.
	state = run(client, "plugins.collectionRename", {{"name", "Live"}, {"newName", "Stage"}});
	CHECK(state.at("activeCollection") == "Stage");
	CHECK(findCollection(state, "Live").is_null());
	CHECK(findCollection(state, "Stage").at("entries") == entries);
	CHECK_THAT(reject(client, "plugins.collectionRename", {{"name", "Default"}, {"newName", "X"}}),
		ContainsSubstring("Default"));
	CHECK_THAT(
		reject(client, "plugins.collectionRename", {{"name", "Stage"}, {"newName", "All"}}), ContainsSubstring("All"));
	CHECK_THAT(
		reject(client, "plugins.collectionRename", {{"name", "Nope"}, {"newName", "X"}}), ContainsSubstring("Nope"));

	// Deleting the active one activates the Default again; the Default one stays.
	state = run(client, "plugins.collectionRemove", {{"name", "Stage"}});
	CHECK(state.at("activeCollection") == "Default");
	CHECK(findCollection(state, "Stage").is_null());
	CHECK(!findCollection(state, "All").is_null());
	CHECK_THAT(reject(client, "plugins.collectionRemove", {{"name", "Default"}}), ContainsSubstring("Default"));
	CHECK_THAT(reject(client, "plugins.collectionRemove", {{"name", "Nope"}}), ContainsSubstring("Nope"));

	// The collections are a user setting, and setting the Default one's entries explicitly sticks.
	state = run(client, "plugins.collectionSetEntries",
		{{"name", "Default"}, {"entries", Json::array({{{"type", "plugin"}, {"id", "builtin:eq"}}})}});
	CHECK(entryIds(findCollection(state, "Default")) == std::vector<std::string>{"builtin:eq"});
	CHECK(run(client, "settings.get", {{"key", "plugins.collections"}}).at("value").at("collections").at("Default") ==
		Json::array({{{"type", "plugin"}, {"id", "builtin:eq"}}}));
}

TEST_CASE(
	"a plugin a host process created joins the known plugins of its format, and the window's commands see it", "[unit]")
{
	Engine engine;
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	Client client(engine);

	// The test plugins, through the tests' plugin host: a gain effect and a synth instrument.
	std::vector<std::unique_ptr<plugin::remote::RemotePlugin>> loaded;
	loaded.push_back(engine.pluginHosts().load({"test:gain", "", "GNUbase"}).get());
	loaded.push_back(engine.pluginHosts().load({"test:synth", "", "GNUbase"}).get());
	loaded.push_back(engine.pluginHosts().load({"test:gain", "", "GNUbase"}).get()); // again: known already

	const auto added = test::waitForEvent(
		client, "plugins.changed",
		[](const Json& data)
		{
			return data.contains("added") &&
				std::find(data.at("added").begin(), data.at("added").end(), "test:synth") != data.at("added").end();
		},
		std::chrono::seconds(30));
	REQUIRE(added.has_value());

	Json state = run(client, "plugins.get");
	CHECK(state.at("formats") == Json::array({"builtin", "test"}));
	const Json gain = findPlugin(state, "test:gain");
	REQUIRE(!gain.is_null());
	CHECK(gain.at("format") == "test");
	CHECK(gain.at("formatId") == "org.gnubase.test.gain");
	CHECK(gain.at("name") == "GNUbase Test Gain");
	CHECK(gain.at("vendor") == "GNUbase");
	CHECK(gain.at("version") == "1");
	CHECK(gain.at("kind") == "effect");
	CHECK(gain.at("collections") == Json::array({"Default"}));
	const Json synth = findPlugin(state, "test:synth");
	REQUIRE(!synth.is_null());
	CHECK(synth.at("kind") == "instrument");
	// The second load of the gain didn't add it again.
	CHECK(std::count_if(state.at("plugins").begin(), state.at("plugins").end(),
			  [](const Json& p) { return p.at("id") == "test:gain"; }) == 1);
	CHECK(hasId(entryIds(findCollection(state, "Default")), "test:gain"));

	// Its instances run in a host process.
	const Json info = run(client, "plugins.info", {{"plugin", "test:gain"}});
	CHECK(info.at("instances") == 2);

	// And the window's commands work on it: hide it, put it in a collection, blocklist and reactivate it.
	run(client, "plugins.setHidden", {{"plugin", "test:gain"}, {"hidden", true}});
	CHECK(findPlugin(run(client, "plugins.get"), "test:gain").at("hidden") == true);
	run(client, "plugins.collectionAdd", {{"name", "Synths"}, {"all", false}});
	run(client, "plugins.collectionSetEntries",
		{{"name", "Synths"}, {"entries", Json::array({{{"type", "plugin"}, {"id", "test:synth"}}})}});
	CHECK(findPlugin(run(client, "plugins.get"), "test:synth").at("collections") == Json::array({"Default", "Synths"}));
	run(client, "settings.set",
		{{"key", "plugins.blocklist"}, {"value", Json::array({{{"id", "test:gain"}, {"path", "gain.clap"}}})}});
	CHECK(findPlugin(run(client, "plugins.get"), "test:gain").at("blocklisted") == true);
	run(client, "plugins.reactivate", {{"plugins", Json::array({"test:gain"})}});
	CHECK(findPlugin(run(client, "plugins.get"), "test:gain").at("blocklisted") == false);
}
