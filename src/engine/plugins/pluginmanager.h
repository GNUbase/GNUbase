// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/plugins/hostmanager.h"
#include "engine/schema.h"
#include "plugin/plugin.h"

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;

	namespace settings
	{
		class Store;
	}
}

// The plugin manager window's data (#117, reference manual pp. 999-1006), behind the plugins.* commands.
namespace gnubase::engine::plugins
{
	class HostManager;
	struct PluginRef;

	// What the engine knows of a plugin: its descriptor, and the file it is in, when it has one (a built-in plugin
	// doesn't). The plugin scan (#66) fills the list; until then it holds the built-in plugins and every third-party
	// plugin that a host process created (HostManager reports those, see noteLoaded).
	class PluginManager
	{
	public:
		PluginManager(Engine& engine, settings::Store& store, HostManager& hosts);

		void registerCommands(Engine& engine);

		// [command thread] Adds a plugin to the blocklist (plugins.blocklist) with its id, its file and why, unless it
		// is on it already, and emits plugins.changed with its entry. The plugin scan (#66) writes its entries through
		// this too. Returns whether it was added.
		bool blocklist(
			CommandContext& context, const std::string& id, const std::string& path, const std::string& reason);

		// [job thread, from HostManager] A third-party plugin that was created and initialized: the engine knows it
		// now. Returns true if it is new.
		bool noteLoaded(const PluginRef& ref, const plugin::Descriptor& descriptor);

		// A known plugin's entry as JSON, as plugins.get lists it, or null if the engine doesn't know it. Command
		// thread.
		Json entry(const std::string& id) const;

		// A known plugin as the host manager makes it, by id, with the file and vendor it knows; none if it doesn't
		// know the plugin. Any thread.
		std::optional<PluginRef> ref(const std::string& id) const;
		// The plugin file's contents hash from the scan, or empty if none; any thread.
		std::string fileHash(const std::string& id) const;

		// Whether a known plugin is an instrument, by its descriptor's kind; false for an unknown id, an effect or a
		// note effect. Command thread.
		bool isInstrument(const std::string& id) const;

		// Whether a plugin is hidden, and whether it is in its kind's active collection. The plugin selectors offer
		// only plugins that are neither (reference manual pp. 999, 1005). Command thread.
		bool hidden(const std::string& id) const;
		bool inActiveCollection(const std::string& id) const;
		bool offered(const std::string& id) const { return !hidden(id) && inActiveCollection(id); }

	private:
		struct Known
		{
			plugin::Descriptor descriptor;
			std::string path;
			std::string hash;
		};

		std::optional<Known> lookup(const std::string& id) const;
		static Json kindValue(const Json& setting, const std::string& kind);
		Json get() const;
		// [command thread] Scans the files on the host manager's job thread, so neither the scan nor the bundle hashes
		// hold up the command thread, and returns at once. The results wait until the engine runs plugins.check.
		void startScan(const std::vector<std::string>& paths, std::chrono::milliseconds timeout, bool useCache);
		// [command thread] Applies the scans that finished since the last call, on the command thread where the
		// settings, the cache and the known plugins belong, emits plugins.scanned for each and returns them.
		Json applyScans(CommandContext& context);
		// What the scan jobs found, shared with them because a job may outlive this manager while the engine shuts
		// down.
		struct PendingScans;
		// [command thread] Takes the blocklist's entries for a file that just loaded off the list, as the scan for new
		// and blocked plug-ins does, and emits plugins.changed for them. Returns whether there were any.
		bool unblocklist(CommandContext& context, const std::string& path);
		Json kindState(const Json& kindSetting, const std::string& kind) const;
		std::vector<std::pair<std::string, Json>> collectionList(
			const Json& kindSetting, const std::string& kind) const;
		Json defaultEntries(const std::string& kind, const Json& stored) const;
		Json entryJson(const std::string& id, const Known& known, const Json& settingsValue) const;
		Json setCollections(CommandContext& context, const std::string& kind, const std::function<Json(Json&)>& change);
		static void checkEntry(const Json& entry);
		static std::string kindOf(const plugin::Descriptor& descriptor);

		Engine& m_engine;
		settings::Store& m_store;
		HostManager& m_hosts;
		mutable std::mutex m_mutex;           // guards m_known, which the job thread adds to
		std::map<std::string, Known> m_known; // by plugin id
		std::shared_ptr<PendingScans> m_pendingScans;
	};
}
