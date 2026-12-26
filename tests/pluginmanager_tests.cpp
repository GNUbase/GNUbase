// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin manager window's engine commands (#117): plugins.get, plugins.info, plugins.setHidden,
// plugins.reactivate and the plugins.collection* commands per kind of plugin, with the built-in plugins and, through
// the tests' plugin host, the test plugins. Also that the plugin selectors (processor.list, plugin.insert) follow the
// hidden plugins and the active collection.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "platform/text.h"
#include "plugin/remote/proxy.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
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

	// One kind's collections state in a plugins.get result: {"activeCollection": ..., "collections": [...]}.
	Json kindState(const Json& state, const std::string& kind)
	{
		return state.at("collections").at(kind);
	}

	// The collection with this name in one kind's state, or null.
	Json findCollection(const Json& state, const std::string& kind, const std::string& name)
	{
		const Json collections = kindState(state, kind).at("collections");
		for (const Json& collection : collections)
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

	// processor.list's entry for an id, or null.
	Json processorEntry(Client& client, const std::string& id)
	{
		const Json list = run(client, "processor.list").at("processors");
		for (const Json& processor : list)
			if (processor.at("id") == id)
				return processor;
		return nullptr;
	}

	// The ids processor.list marks offered for the plugin selectors.
	std::vector<std::string> offered(Client& client)
	{
		const Json list = run(client, "processor.list").at("processors");
		std::vector<std::string> ids;
		for (const Json& processor : list)
			if (processor.at("offered") == true)
				ids.push_back(processor.at("id").get<std::string>());
		return ids;
	}

	// Has the engine make third-party plugins in the tests' plugin host, which may take its time to start on a loaded
	// machine.
	void useTestHost(Engine& engine)
	{
		engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
		engine.pluginHosts().setLaunchTimeout(std::chrono::seconds(60));
	}

	ObjectId addAudioTrack(Client& client)
	{
		return run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	}
}

TEST_CASE("plugins.get lists the built-in plugins per format, with a Default collection per kind", "[unit]")
{
	Engine engine;
	Client client(engine);

	const Json state = run(client, "plugins.get");
	CHECK(state.at("formats") == Json::array({"builtin"}));
	CHECK(state.at("blocklist") == Json::array());
	for (const char* kind : {"effect", "instrument", "note-effect", "other"})
	{
		CHECK(kindState(state, kind).at("activeCollection") == "Default");
		CHECK(kindState(state, kind).at("collections").size() == 1); // just the Default
	}

	const Json eq = findPlugin(state, "builtin:eq");
	REQUIRE(!eq.is_null());
	CHECK(eq.at("format") == "builtin");
	CHECK(eq.at("formatId") == "eq");
	CHECK(eq.at("name") == "Parametric EQ");
	CHECK(eq.at("vendor") == "GNUbase");
	CHECK(eq.at("kind") == "effect");
	CHECK(eq.at("features") == Json::array({"audio-effect", "equalizer"}));
	CHECK(eq.at("hidden") == false);
	CHECK(eq.at("blocklisted") == false);
	CHECK(eq.at("collections") == Json::array({"Default"}));

	const Json synth = findPlugin(state, "builtin:testSynth");
	REQUIRE(!synth.is_null());
	CHECK(synth.at("kind") == "instrument");
	CHECK(synth.at("collections") == Json::array({"Default"}));

	// Each kind's Default collection holds every known plugin of that kind, and only that kind.
	const std::vector<std::string> effects = entryIds(findCollection(state, "effect", "Default"));
	const std::vector<std::string> instruments = entryIds(findCollection(state, "instrument", "Default"));
	CHECK(effects.size() + instruments.size() == state.at("plugins").size());
	CHECK(hasId(effects, "builtin:eq"));
	CHECK(!hasId(effects, "builtin:testSynth"));
	CHECK(!hasId(instruments, "builtin:eq"));
	CHECK(hasId(instruments, "builtin:testSynth"));
	CHECK(entryIds(findCollection(state, "note-effect", "Default")).empty());

	// plugins.info adds the instances that run in host processes.
	const Json info = run(client, "plugins.info", {{"plugin", "builtin:eq"}});
	CHECK(info.at("id") == "builtin:eq");
	CHECK(info.at("instances") == 0);
	CHECK_THAT(reject(client, "plugins.info", {{"plugin", "builtin:nothing"}}), ContainsSubstring("builtin:nothing"));
}

TEST_CASE("plugins.setHidden hides a plugin, keeps it in the settings, and keeps it out of the selectors", "[unit]")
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
		// Hidden stays in the collections, grayed out.
		CHECK(findPlugin(run(client, "plugins.get"), "builtin:eq").at("collections") == Json::array({"Default"}));

		// The selectors leave it out: processor.list marks it not offered, and plugin.insert refuses it. The
		// catalogue itself stays complete, for the panels that read parameters from it.
		CHECK(!hasId(offered(client), "eq"));
		CHECK(hasId(offered(client), "gate"));
		const Json eqEntry = processorEntry(client, "eq");
		REQUIRE(!eqEntry.is_null());
		CHECK(eqEntry.at("offered") == false);
		CHECK(!eqEntry.at("parameters").empty());
		const ObjectId channel = addAudioTrack(client);
		CHECK_THAT(reject(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}}),
			ContainsSubstring("hidden"));
		run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gate"}});

		const Json shown = run(client, "plugins.setHidden", {{"plugin", "builtin:eq"}, {"hidden", false}});
		CHECK(shown.at("plugin").at("hidden") == false);
		CHECK(events(client).at("plugins.changed").at(0).at("plugins").at(0).at("hidden") == false);
		CHECK(run(client, "settings.get", {{"key", "plugins.hidden"}}).at("value") == Json::array());
		CHECK(processorEntry(client, "eq").at("offered") == true);
		CHECK(hasId(offered(client), "eq"));
		run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}});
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
		CHECK(!hasId(offered(other), "gate"));
		CHECK(processorEntry(other, "gate").at("offered") == false); // still in the catalogue, just not offered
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
	CHECK(!hasId(entryIds(findCollection(state, "effect", "Default")), "builtin:eq"));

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
	CHECK(hasId(entryIds(findCollection(state, "effect", "Default")), "builtin:eq"));

	CHECK_THAT(reject(client, "plugins.reactivate", {{"plugins", Json::array({"builtin:gate"})}}),
		ContainsSubstring("not on the blocklist"));
	CHECK_THAT(reject(client, "plugins.reactivate", {{"plugins", Json::array({"builtin:eq"})}}),
		ContainsSubstring("not on the blocklist"));
}

TEST_CASE("the plugins.collection* commands manage one kind's collections at a time", "[unit]")
{
	Engine engine;
	Client client(engine);

	// An empty one, one with every known plugin of the kind, and a copy of another.
	Json state = run(client, "plugins.collectionAdd", {{"kind", "effect"}, {"name", "Live"}});
	CHECK(findCollection(state, "effect", "Live").at("entries") == Json::array());
	state = run(client, "plugins.collectionAdd", {{"kind", "effect"}, {"name", "All"}, {"all", true}});
	// Add All takes only the kind's plugins, not the instruments'.
	const std::vector<std::string> all = entryIds(findCollection(state, "effect", "All"));
	CHECK(all == entryIds(findCollection(state, "effect", "Default")));
	CHECK(!hasId(all, "builtin:testSynth"));
	state = run(client, "plugins.collectionAdd", {{"kind", "instrument"}, {"name", "Keys"}, {"all", true}});
	// Add All takes only the kind's plugins, not the effects'.
	const std::vector<std::string> keys = entryIds(findCollection(state, "instrument", "Keys"));
	CHECK(hasId(keys, "builtin:testSynth"));
	CHECK(!hasId(keys, "builtin:eq"));
	state = run(client, "plugins.collectionAdd", {{"kind", "effect"}, {"name", "Copy"}, {"copy", "All"}});
	CHECK(entryIds(findCollection(state, "effect", "Copy")) == all);
	state = run(client, "plugins.get");
	CHECK(kindState(state, "effect").at("activeCollection") == "Default");
	CHECK(kindState(state, "instrument").at("activeCollection") == "Default");
	REQUIRE(events(client).at("plugins.changed").size() == 4);
	CHECK_THAT(reject(client, "plugins.collectionAdd", {{"kind", "effect"}, {"name", "Default"}}),
		ContainsSubstring("Default"));
	CHECK_THAT(
		reject(client, "plugins.collectionAdd", {{"kind", "effect"}, {"name", "Live"}}), ContainsSubstring("Live"));
	CHECK_THAT(reject(client, "plugins.collectionAdd", {{"kind", "effect"}, {"name", "X"}, {"copy", "Nope"}}),
		ContainsSubstring("Nope"));
	CHECK_THAT(
		reject(client, "plugins.collectionAdd", {{"kind", "effect"}, {"name", "X"}, {"all", true}, {"copy", "All"}}),
		ContainsSubstring("exclude"));

	// Entries: plugins, a folder of plugins and a separator, as the window's drag and drop leaves them.
	const Json entries = Json::array({{{"type", "plugin"}, {"id", "builtin:eq"}},
		{{"type", "folder"}, {"name", "Dynamics"}, {"plugins", Json::array({"builtin:gate", "builtin:limiter"})}},
		{{"type", "separator"}}});
	state = run(client, "plugins.collectionSetEntries", {{"kind", "effect"}, {"name", "Live"}, {"entries", entries}});
	CHECK(findCollection(state, "effect", "Live").at("entries") == entries);
	// A plugin can be in several collections of its kind, a folder's plugins count as in it.
	state = run(client, "plugins.get");
	CHECK(findPlugin(state, "builtin:eq").at("collections") == Json::array({"Default", "All", "Copy", "Live"}));
	CHECK(findPlugin(state, "builtin:gate").at("collections") == Json::array({"Default", "All", "Copy", "Live"}));
	CHECK(findPlugin(state, "builtin:gainPan").at("collections") == Json::array({"Default", "All", "Copy"}));
	CHECK(findPlugin(state, "builtin:testSynth").at("collections") == Json::array({"Default", "Keys"}));
	// Malformed entries change nothing.
	const Json before = run(client, "plugins.get");
	CHECK_THAT(reject(client, "plugins.collectionSetEntries",
				   {{"kind", "effect"}, {"name", "Live"}, {"entries", Json::array({{{"type", "plugin"}}})}}),
		ContainsSubstring("plugin entry"));
	CHECK_THAT(
		reject(client, "plugins.collectionSetEntries",
			{{"kind", "effect"}, {"name", "Live"}, {"entries", Json::array({{{"type", "folder"}, {"name", "F"}}})}}),
		ContainsSubstring("folder entry"));
	CHECK_THAT(
		reject(client, "plugins.collectionSetEntries",
			{{"kind", "effect"}, {"name", "Live"}, {"entries", Json::array({{{"type", "separator"}, {"id", "x"}}})}}),
		ContainsSubstring("separator entry"));
	CHECK_THAT(reject(client, "plugins.collectionSetEntries",
				   {{"kind", "effect"}, {"name", "Nope"}, {"entries", Json::array()}}),
		ContainsSubstring("Nope"));
	CHECK(run(client, "plugins.get") == before);

	// Activating one kind's collection leaves the other kinds' active collection alone, and the selectors follow it.
	events(client); // drain the events of the commands so far
	state = run(client, "plugins.collectionActivate", {{"kind", "effect"}, {"name", "Live"}});
	CHECK(kindState(state, "effect").at("activeCollection") == "Live");
	CHECK(kindState(run(client, "plugins.get"), "instrument").at("activeCollection") == "Default");
	CHECK(events(client).at("plugins.changed").at(0).at("collections").at("effect").at("activeCollection") == "Live");
	// Only the active collection's plugins are offered: eq, gate and limiter are in Live, gainPan isn't.
	const std::vector<std::string> offeredNow = offered(client);
	CHECK(hasId(offeredNow, "eq"));
	CHECK(hasId(offeredNow, "gate"));
	CHECK(!hasId(offeredNow, "gainPan"));
	CHECK(hasId(offeredNow, "testSynth")); // the instruments' active collection is still the Default
	// The catalogue stays complete: gainPan is still listed, just not offered, and so are the panels' entries.
	const Json gainPan = processorEntry(client, "gainPan");
	REQUIRE(!gainPan.is_null());
	CHECK(gainPan.at("offered") == false);
	CHECK(!processorEntry(client, "drumMachine").is_null());
	CHECK(processorEntry(client, "drumMachine").at("offered") == true);
	const ObjectId channel = addAudioTrack(client);
	run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}});
	CHECK_THAT(reject(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}),
		ContainsSubstring("not in the active collection"));
	CHECK_THAT(reject(client, "plugins.collectionActivate", {{"kind", "effect"}, {"name", "Nope"}}),
		ContainsSubstring("Nope"));

	// Renaming keeps the active one, and the Default one keeps its name.
	state = run(client, "plugins.collectionRename", {{"kind", "effect"}, {"name", "Live"}, {"newName", "Stage"}});
	CHECK(kindState(state, "effect").at("activeCollection") == "Stage");
	CHECK(findCollection(state, "effect", "Live").is_null());
	CHECK(findCollection(state, "effect", "Stage").at("entries") == entries);
	CHECK_THAT(reject(client, "plugins.collectionRename", {{"kind", "effect"}, {"name", "Default"}, {"newName", "X"}}),
		ContainsSubstring("Default"));
	CHECK_THAT(reject(client, "plugins.collectionRename", {{"kind", "effect"}, {"name", "Stage"}, {"newName", "All"}}),
		ContainsSubstring("All"));
	CHECK_THAT(reject(client, "plugins.collectionRename", {{"kind", "effect"}, {"name", "Nope"}, {"newName", "X"}}),
		ContainsSubstring("Nope"));

	// Deleting the active one activates the Default again; the Default one stays.
	state = run(client, "plugins.collectionRemove", {{"kind", "effect"}, {"name", "Stage"}});
	CHECK(kindState(state, "effect").at("activeCollection") == "Default");
	CHECK(findCollection(state, "effect", "Stage").is_null());
	CHECK(!findCollection(state, "effect", "All").is_null());
	CHECK_THAT(reject(client, "plugins.collectionRemove", {{"kind", "effect"}, {"name", "Default"}}),
		ContainsSubstring("Default"));
	CHECK_THAT(
		reject(client, "plugins.collectionRemove", {{"kind", "effect"}, {"name", "Nope"}}), ContainsSubstring("Nope"));

	// The collections are a user setting, per kind.
	const Json stored = run(client, "settings.get", {{"key", "plugins.collections"}}).at("value");
	CHECK(stored.at("effect").at("collections").contains("All"));
	CHECK(stored.at("instrument").at("collections").contains("Keys"));
	CHECK(stored.at("effect").at("active") == "Default");
}

TEST_CASE(
	"a plugin a host process created joins the known plugins of its format, and the Default of its kind", "[unit]")
{
	Engine engine;
	useTestHost(engine);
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
	CHECK(synth.at("collections") == Json::array({"Default"}));
	// The second load of the gain didn't add it again.
	CHECK(std::count_if(state.at("plugins").begin(), state.at("plugins").end(),
			  [](const Json& p) { return p.at("id") == "test:gain"; }) == 1);
	// Each kind's Default took the new plugin of that kind.
	CHECK(hasId(entryIds(findCollection(state, "effect", "Default")), "test:gain"));
	CHECK(hasId(entryIds(findCollection(state, "instrument", "Default")), "test:synth"));

	// Its instances run in a host process.
	const Json info = run(client, "plugins.info", {{"plugin", "test:gain"}});
	CHECK(info.at("instances") == 2);

	// And the window's commands work on it: hide it, put it in a collection, blocklist and reactivate it.
	run(client, "plugins.setHidden", {{"plugin", "test:gain"}, {"hidden", true}});
	CHECK(findPlugin(run(client, "plugins.get"), "test:gain").at("hidden") == true);
	run(client, "plugins.collectionAdd", {{"kind", "instrument"}, {"name", "Synths"}});
	run(client, "plugins.collectionSetEntries",
		{{"kind", "instrument"}, {"name", "Synths"},
			{"entries", Json::array({{{"type", "plugin"}, {"id", "test:synth"}}})}});
	CHECK(findPlugin(run(client, "plugins.get"), "test:synth").at("collections") == Json::array({"Default", "Synths"}));
	run(client, "settings.set",
		{{"key", "plugins.blocklist"}, {"value", Json::array({{{"id", "test:gain"}, {"path", "gain.clap"}}})}});
	CHECK(findPlugin(run(client, "plugins.get"), "test:gain").at("blocklisted") == true);
	run(client, "plugins.reactivate", {{"plugins", Json::array({"test:gain"})}});
	CHECK(findPlugin(run(client, "plugins.get"), "test:gain").at("blocklisted") == false);
}

TEST_CASE("the Default collection takes plugins found after its entries were set", "[unit]")
{
	Engine engine;
	useTestHost(engine);
	Client client(engine);

	// The Default's entries stored explicitly, e.g. sorted by the window: the stored order stays.
	run(client, "plugins.collectionSetEntries",
		{{"kind", "effect"}, {"name", "Default"},
			{"entries", Json::array({{{"type", "plugin"}, {"id", "builtin:eq"}}})}});
	Json state = run(client, "plugins.get");
	const std::vector<std::string> ids = entryIds(findCollection(state, "effect", "Default"));
	CHECK(ids.front() == "builtin:eq"); // the stored entry keeps its place
	CHECK(ids.size() > 1);              // the other known effects join it (reference manual p. 999)
	CHECK(hasId(ids, "builtin:gate"));

	// A plugin found later joins the stored Default too.
	std::vector<std::unique_ptr<plugin::remote::RemotePlugin>> loaded;
	loaded.push_back(engine.pluginHosts().load({"test:gain", "", "GNUbase"}).get());
	test::waitForEvent(
		client, "plugins.changed",
		[](const Json& data)
		{
			return data.contains("added") &&
				std::find(data.at("added").begin(), data.at("added").end(), "test:gain") != data.at("added").end();
		},
		std::chrono::seconds(30));
	state = run(client, "plugins.get");
	const std::vector<std::string> after = entryIds(findCollection(state, "effect", "Default"));
	CHECK(after.front() == "builtin:eq");
	CHECK(hasId(after, "test:gain"));
	CHECK(after.size() == ids.size() + 1);
}

TEST_CASE("Sort By Category and By Vendor put the Default collection's plugins into folders", "[unit]")
{
	Engine engine;
	useTestHost(engine);
	Client client(engine);
	const std::unique_ptr<plugin::remote::RemotePlugin> gain =
		engine.pluginHosts().load({"test:gain", "", "Somebody"}).get();

	const auto folders = [](const Json& collection)
	{
		std::map<std::string, Json> found;
		for (const Json& entry : collection.at("entries"))
		{
			REQUIRE(entry.at("type") == "folder");
			found[entry.at("name").get<std::string>()] = entry.at("plugins");
		}
		return found;
	};

	std::vector<std::string> all = entryIds(findCollection(run(client, "plugins.get"), "effect", "Default"));
	std::sort(all.begin(), all.end());
	REQUIRE(hasId(all, "test:gain"));

	// A folder per category, in order, each plugin in the one its features name; "Other" for those without one.
	Json state = run(client, "plugins.collectionSort", {{"kind", "effect"}, {"by", "category"}});
	Json sorted = findCollection(state, "effect", "Default");
	auto byName = folders(sorted);
	CHECK(byName.at("Equalizer") == Json::array({"builtin:eq"}));
	CHECK(byName.at("Reverb") == Json::array({"builtin:reverb"}));
	CHECK(byName.at("Other").size() > 1);
	CHECK(hasId(byName.at("Other").get<std::vector<std::string>>(), "test:gain"));
	std::vector<std::string> names;
	for (const Json& entry : sorted.at("entries"))
		names.push_back(text::asciiLower(entry.at("name").get<std::string>()));
	CHECK(std::is_sorted(names.begin(), names.end()));
	std::vector<std::string> ids = entryIds(sorted);
	std::sort(ids.begin(), ids.end());
	CHECK(ids == all); // every plugin once

	// By vendor, all of these are GNUbase's, in the order of their names.
	state = run(client, "plugins.collectionSort", {{"kind", "effect"}, {"by", "vendor"}});
	sorted = findCollection(state, "effect", "Default");
	byName = folders(sorted);
	REQUIRE(byName.size() == 1);
	CHECK(byName.count("GNUbase") == 1);
	const Json plugins = run(client, "plugins.get");
	names.clear();
	for (const std::string& id : entryIds(sorted))
		names.push_back(text::asciiLower(findPlugin(plugins, id).at("name").get<std::string>()));
	CHECK(std::is_sorted(names.begin(), names.end()));

	// It is what the setting holds, and the other kinds stay as they were.
	const Json stored = run(client, "settings.get", {{"key", "plugins.collections"}}).at("value");
	CHECK(stored.at("effect").at("collections").at("Default") == sorted.at("entries"));
	CHECK(stored.at("instrument").at("collections").empty());
}

TEST_CASE("Sort By Vendor doesn't regard case, and the category is in plugins.get", "[unit]")
{
	Engine engine;
	Client client(engine);
	const auto know = [&engine](const std::string& id, const std::string& name, const std::string& vendor)
	{
		plugin::Descriptor descriptor;
		descriptor.id = id;
		descriptor.format = "test";
		descriptor.name = name;
		descriptor.vendor = vendor;
		descriptor.features = {"audio-effect", "stereo", "pitch-shifter"};
		engine.pluginManager().noteLoaded({id, "", vendor}, descriptor);
	};
	know("test:a", "alpha", "acme");
	know("test:b", "Beta", "acme");
	know("test:c", "Gamma", "Acme");
	know("test:d", "delta", "zeta");
	const Json state = run(client, "plugins.collectionSort", {{"kind", "effect"}, {"by", "vendor"}});
	const Json sorted = findCollection(state, "effect", "Default").at("entries");
	std::vector<std::string> vendors;
	for (const Json& entry : sorted)
		vendors.push_back(entry.at("name").get<std::string>());
	CHECK(vendors == std::vector<std::string>{"Acme", "acme", "GNUbase", "zeta"});
	CHECK(sorted.at(1).at("plugins") == Json::array({"test:a", "test:b"}));

	const Json plugins = run(client, "plugins.get");
	CHECK(findPlugin(plugins, "test:a").at("category") == "Pitch Shifter");
	CHECK(findPlugin(plugins, "builtin:eq").at("category") == "Equalizer");
	CHECK(findPlugin(plugins, "builtin:noteProbe").at("category") == "Other");
}

TEST_CASE("Remove Unavailable Plug-ins cleans every collection but the Default ones", "[unit]")
{
	Engine engine;
	Client client(engine);
	for (const char* kind : {"effect", "instrument"})
	{
		run(client, "plugins.collectionAdd", {{"kind", kind}, {"name", "Mine"}});
		run(client, "plugins.collectionSetEntries",
			{{"kind", kind}, {"name", "Mine"},
				{"entries",
					Json::array({{{"type", "plugin"}, {"id", "clap:gone"}}, {{"type", "separator"}},
						{{"type", "folder"}, {"name", "F"},
							{"plugins", Json::array({"builtin:eq", "vst3:gone", "builtin:gate"})}},
						{{"type", "plugin"}, {"id", "builtin:limiter"}}})}});
	}
	run(client, "settings.set",
		{{"key", "plugins.blocklist"},
			{"value", Json::array({{{"id", "builtin:gate"}, {"path", ""}, {"reason", "crashed"}}})}});
	events(client);

	// The unknown and the blocklisted ones go, also from folders; a hidden plugin is still available.
	run(client, "plugins.setHidden", {{"plugin", "builtin:limiter"}, {"hidden", true}});
	events(client);
	CHECK(run(client, "plugins.removeUnavailable").at("removed") ==
		Json::array({"builtin:gate", "clap:gone", "vst3:gone"}));
	const Json left = Json::array(
		{{{"type", "separator"}}, {{"type", "folder"}, {"name", "F"}, {"plugins", Json::array({"builtin:eq"})}},
			{{"type", "plugin"}, {"id", "builtin:limiter"}}});
	const Json state = run(client, "plugins.get");
	CHECK(findCollection(state, "effect", "Mine").at("entries") == left);
	CHECK(findCollection(state, "instrument", "Mine").at("entries") == left);
	const auto announced = events(client);
	REQUIRE(announced.count("plugins.changed") == 1);
	CHECK(announced.at("plugins.changed").at(0).at("collections") == state.at("collections"));

	// Nothing left to remove: no change.
	CHECK(run(client, "plugins.removeUnavailable").at("removed").empty());
	CHECK(events(client).count("plugins.changed") == 0);
}

TEST_CASE("Remove Unavailable Plug-ins is refused while plugins are only missing for now", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends(), {}, gnubase::midi::makeBackends(), false,
		true); // third-party plugins deactivated
	Client client(engine);
	CHECK_THAT(reject(client, "plugins.removeUnavailable", Json::object()), ContainsSubstring("deactivated"));
}

TEST_CASE("plugins.get says which plugins the project uses and which support 64-bit float processing", "[unit]")
{
	Engine engine;
	useTestHost(engine);
	Client client(engine);
	const auto used = [&client](const char* id)
	{ return findPlugin(run(client, "plugins.get"), id).at("inProject").get<bool>(); };
	CHECK(!used("builtin:eq"));
	CHECK(!used("builtin:testSynth"));

	const ObjectId channel = addAudioTrack(client);
	run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}});
	run(client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	CHECK(used("builtin:eq"));
	CHECK(used("builtin:testSynth"));
	CHECK(!used("builtin:gate"));
	run(client, "history.undo");
	CHECK(!used("builtin:testSynth"));

	const std::unique_ptr<plugin::remote::RemotePlugin> gain =
		engine.pluginHosts().load({"test:gain", "", "GNUbase"}).get();
	const std::unique_ptr<plugin::remote::RemotePlugin> latency =
		engine.pluginHosts().load({"test:latency", "", "GNUbase"}).get();
	const Json state = run(client, "plugins.get");
	CHECK(findPlugin(state, "test:gain").at("doublePrecision") == true);
	CHECK(findPlugin(state, "test:latency").at("doublePrecision") == false);
	CHECK(findPlugin(state, "builtin:eq").at("doublePrecision") == false);
}

TEST_CASE("plugins.report describes the system, the plugins and the blocklist, and writes it into a file", "[unit]")
{
	Engine engine;
	Client client(engine);
	run(client, "settings.set",
		{{"key", "plugins.blocklist"},
			{"value", Json::array({{{"id", "clap:bad"}, {"path", "bad.clap"}, {"reason", "hung"}}})}});
	run(client, "plugins.setHidden", {{"plugin", "builtin:eq"}, {"hidden", true}});

	const std::string text = run(client, "plugins.report").at("text").get<std::string>();
	CHECK_THAT(text, ContainsSubstring(std::string("GNUbase ") + version()));
	CHECK_THAT(text, ContainsSubstring("logical processors"));
	CHECK_THAT(text, ContainsSubstring("\nLimiter\n  Id: builtin:limiter\n  Vendor: GNUbase\n"));
	CHECK_THAT(text, ContainsSubstring("Hidden: yes"));
	CHECK_THAT(text, ContainsSubstring("\nclap:bad\n  File: bad.clap\n  Reason: hung\n"));

	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "report.txt";
	run(client, "plugins.report", {{"path", file.u8string()}});
	std::ifstream in(file, std::ios::binary);
	CHECK(std::string(std::istreambuf_iterator<char>(in), {}) == text);
	const std::filesystem::path nowhere = file / "report.txt"; // below a file
	CHECK_THAT(reject(client, "plugins.report", {{"path", nowhere.u8string()}}), ContainsSubstring("report.txt"));
}
