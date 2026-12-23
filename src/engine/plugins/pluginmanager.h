// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/plugins/hostmanager.h"
#include "engine/schema.h"
#include "platform/files.h"
#include "plugin/plugin.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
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

	// The folders that plugins.scan without paths scans: the standard CLAP and VST3 folders of os, the folders in the
	// CLAP_PATH environment variable and the folders in the plugins.folders setting. When the environment has
	// g_noStandardPluginFoldersVariable set, the standard folders and CLAP_PATH are left out.
	std::vector<std::filesystem::path> pluginFolders(
		files::Os os, const files::Environment& environment, const Json& configured);
	inline constexpr const char* g_noStandardPluginFoldersVariable = "GNUBASE_NO_STANDARD_PLUGIN_FOLDERS";

	// What the scan keeps of a plugin's file: when it changed and how big it is, without reading its contents.
	struct FileStamp
	{
		int64_t modified = 0;
		uint64_t size = 0;
	};

	// What the engine knows of a plugin: its descriptor, and the file it is in, when it has one (a built-in plugin
	// doesn't). The plugin scan (#66) fills the list; until then it holds the built-in plugins and every third-party
	// plugin that a host process created (HostManager reports those, see noteLoaded).
	class PluginManager
	{
	public:
		PluginManager(Engine& engine, settings::Store& store, HostManager& hosts);
		~PluginManager();

		void registerCommands(Engine& engine);

		// [startup] Starts a scan of the configured plugin folders, as plugins.scan without paths does; quiet when
		// there is nothing to scan.
		void startStartupScan();

		// [command thread] Adds a plugin to the blocklist (plugins.blocklist) with its id, its file and why, unless it
		// is on it already, and emits plugins.changed with its entry. The plugin scan (#66) writes its entries through
		// this too. A scan's entry (id and file the same) that is on it already takes the new reason. Returns whether
		// it wrote the entry.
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
		// The modification time and size of a known plugin's file from the scan, or nothing when it has no file or the
		// scan hasn't seen it; any thread.
		std::optional<FileStamp> stamp(const std::string& id) const;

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
			std::optional<FileStamp> stamp;
		};

		std::optional<Known> lookup(const std::string& id) const;
		static Json kindValue(const Json& setting, const std::string& kind);
		Json get() const;
		// [command thread] Scans the files on the plugin scan thread, so the scan never holds up the command thread or
		// plugin loads, and returns at once. With no paths, scans the plugin files in folders.
		// The results wait until the engine runs plugins.check. A startup scan leaves out the files that failed a scan
		// and did not change since, and is dropped when no file is left.
		void startScan(std::vector<std::string> paths, std::vector<std::filesystem::path> folders,
			std::chrono::milliseconds timeout, bool useCache, bool startup);
		void scanJobs();
		// [command thread] Applies the scans that finished since the last call, on the command thread where the
		// settings, the cache and the known plugins belong, emits plugins.scanned for each and returns them.
		Json applyScans(CommandContext& context);
		// What the scan jobs found, shared with them because a job may outlive this manager while the engine shuts
		// down.
		struct PendingScans;
		// [command thread] Takes the scan's own entry for a file that just loaded off the blocklist, as the scan for
		// new and blocked plug-ins does, and emits plugins.changed for it. The entries of the file's plugins that
		// failed while they ran stay until plugins.reactivate: loading says nothing about how they run.
		void unblocklistFile(CommandContext& context, const std::string& path);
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
		std::atomic<bool> m_scanStopping{false};
		std::mutex m_scanMutex;
		std::condition_variable m_scanWake;
		std::deque<std::function<void()>> m_scanJobs;
		std::thread m_scanThread;
	};
}
