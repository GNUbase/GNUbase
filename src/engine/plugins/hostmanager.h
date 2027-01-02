// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/plugin.h"
#include "plugin/remote/hostconnection.h"
#include "plugin/remote/proxy.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;
}

// Plugins that run in plugin host processes (docs/architecture.md, "Plugin hosting and IPC").
namespace gnubase::engine::plugins
{
	// How plugins are grouped into host processes: a user setting, with an override per plugin (e.g. to isolate an
	// unstable one). A crash takes down the plugins of its process only, while each process costs memory and a
	// little time per block.
	enum class HostingMode : uint8_t
	{
		Shared,      // every plugin in one host process
		PerVendor,   // one process per plugin vendor
		PerPlugin,   // one process per plugin, shared by its instances
		PerInstance, // one process per plugin instance
	};

	// "shared", "perVendor", "perPlugin", "perInstance".
	const char* toString(HostingMode mode);
	std::optional<HostingMode> parseHostingMode(std::string_view name);

	// The user settings for the hosting mode and the overrides: plugins.hostingMode, plugins.hostingOverrides.
	inline constexpr const char* g_hostingModeSetting = "plugins.hostingMode";
	inline constexpr const char* g_hostingOverridesSetting = "plugins.hostingOverrides";

	// One process per vendor: a crash takes down one vendor's plugins only, while the number of processes stays
	// small (docs/features/plugin-hosting.md, #76).
	inline constexpr HostingMode g_defaultHostingMode = HostingMode::PerVendor;

	// What the engine knows of a plugin before it is created: its id, its file and its vendor (from the plugin scan,
	// #66).
	struct PluginRef
	{
		std::string id; // "<format>:<format id>"
		std::string path;
		std::string vendor;
	};

	// A plugin that stopped working because its host process crashed, hung or broke the protocol. It is bypassed and
	// outputs silence until it is reloaded (#65).
	struct PluginFailure
	{
		uint64_t instance = 0;
		std::string plugin;
		std::string name;
		std::string path;
		uint32_t process = 0;
		std::string reason; // "crashed", "hung" or "protocol"
		// How often the plugin itself failed and was counted since the engine started or the plugin was reactivated; 0
		// if it wasn't.
		uint32_t repeat = 0;
		bool blocklisted = false; // it failed often enough to be put on the blocklist
	};

	// The result of reloading a failed plugin: a new instance in a new host process, or why it couldn't be.
	struct PluginRecovery
	{
		uint64_t instance = 0;
		std::string plugin;
		bool recovered = false;
		std::string error;
	};

	// How long a plugin's blocks may take.
	enum class BlockDeadlines : uint8_t
	{
		Usual,
		Patient, // as long as offline ones (plugin::remote::Deadlines::patient)
		Lenient, // well within the block's period, and late blocks are no hang (plugin::remote::Deadlines::lenient)
	};

	// The engine's host connection manager. It starts plugin host processes and decides which process runs a plugin,
	// by the hosting mode; when the mode changes, it moves the affected plugins to their new process with their
	// state.
	//
	// Threads: everything that waits for a host process runs on the manager's job thread, one job after the other, so
	// the command thread never waits for a plugin: starting processes, creating plugins, moving them, and fetching
	// what their notifications say changed. Callers run their own slow plugin calls (activate, states) there with
	// run(). Host processes are started from the job thread only, which lives as long as the manager: on Linux a
	// process ends with the thread that started it. A monitor thread watches the remote plugins and their processes
	// and reports failures; the engine announces them as plugin.failed events.
	class HostManager
	{
	public:
		struct Options
		{
			std::filesystem::path executable; // gnubase-pluginhost; empty: the one next to the running program
			plugin::remote::Deadlines deadlines;
			// A host whose main thread answers nothing for longer is stuck, not slow: new plugins of its group go to a
			// process of their own until it answers again. As long as the default job deadline, the longest a call may
			// take.
			std::chrono::milliseconds silenceLimit{std::chrono::seconds(30)};
			std::chrono::milliseconds launchTimeout = plugin::remote::LaunchOptions().timeout;
			std::chrono::milliseconds monitorInterval{20};
		};

		HostManager();
		explicit HostManager(Options options);
		// Ends the job and monitor threads; queued jobs are dropped, their futures report broken promises. Remote
		// plugins that outlive the manager fail (Failure::HostGone).
		~HostManager();
		HostManager(const HostManager&) = delete;
		HostManager& operator=(const HostManager&) = delete;
		HostManager(HostManager&&) = delete;
		HostManager& operator=(HostManager&&) = delete;

		// [any] The plugin host program for processes started from now on; empty: the one next to the running
		// program. Tests use one with test plugins.
		void setExecutable(std::filesystem::path executable);
		// [any] The plugin host program, with the one next to the running program for an empty setting.
		std::filesystem::path executable() const;

		// [any] Whether third-party plugins are deactivated, as the safe start mode does (#163, reference manual p.
		// 1586): load then fails for every plugin, which stays bypassed where a project has it.
		void setDeactivated(bool deactivated) { m_deactivated = deactivated; }
		bool deactivated() const { return m_deactivated; }

		// [any] Whether the frames of the plugins' embedded editors show on the user's monitors, for the host processes
		// started from now on. The app with its windows sets it; without, as in headless runs and tests, they open
		// where no monitor shows them. A floating editor is the plugin's own window: it shows where the plugin puts it.
		void setVisibleEditors(bool visible) { m_visibleEditors = visible; }

		// [any] The window of GNUbase's that the plugins' editors stay in front of, by its xdg-foreign handle, while
		// GNUbase runs natively on Wayland; empty: none. The open editors on Wayland follow it on the job thread.
		// Elsewhere the host processes find GNUbase's windows themselves.
		void setEditorOwner(std::string window);
		std::string editorOwner() const;

		// The deadlines for the blocks of the plugins made from now on; set before any is made. For tests: patient
		// deadlines, so a host process a loaded machine doesn't run for a few milliseconds is never late (#950).
		void setDeadlines(plugin::remote::Deadlines deadlines) { m_options.deadlines = deadlines; }
		// How long a host process may take to start and connect; set before any is started. For tests, which start
		// them on loaded machines.
		void setLaunchTimeout(std::chrono::milliseconds timeout) { m_options.launchTimeout = timeout; }
		std::chrono::milliseconds launchTimeout() const { return m_options.launchTimeout; }
		// [command thread] How long a command waits for the plugins' states (Deadlines::states).
		std::chrono::milliseconds statesDeadline() const { return m_options.deadlines.states; }

		// [any] Whether the caller runs on the job thread, where loadHere and plugin calls run directly instead of
		// through run().
		bool onJobThread() const;

		// [any] Runs `job` on the job thread after the jobs before it. The future reports its exception, if any.
		std::future<void> run(std::function<void()> job);

		// [any] Creates a remote plugin on the job thread: in the host process the hosting mode picks, started if
		// needed, and initialized there. `engineHost` gets what the plugin asks of the engine; it must outlive the
		// plugin. The future throws plugin::remote::LaunchError if the process can't be started, and std::runtime_error
		// if the plugin can't be created.
		std::future<std::unique_ptr<plugin::remote::RemotePlugin>> load(
			const PluginRef& plugin, plugin::Host* engineHost = nullptr);
		// [job thread] Creates and initializes a remote plugin as load does, for callers that already run on the job
		// thread, such as the plugins of slots (SlotInstances). Throws like load's future.
		std::unique_ptr<plugin::remote::RemotePlugin> loadHere(
			const PluginRef& plugin, plugin::Host* engineHost = nullptr, BlockDeadlines blocks = BlockDeadlines::Usual);

		// [not the job thread] A remote plugin as load() makes it, but not initialized, and waits for it. For tests.
		std::unique_ptr<plugin::remote::RemotePlugin> create(
			const PluginRef& plugin, plugin::Host* engineHost = nullptr);

		HostingMode mode() const;
		std::map<std::string, HostingMode> overrides() const;

		// Restores the hosting mode and the overrides from the user settings when the engine starts, before any
		// plugin exists: nothing moves and nothing is reported.
		void restoreHosting(HostingMode mode, std::map<std::string, HostingMode> overrides);

		// [any] Changes the hosting mode and the overrides at once, and moves the plugins whose process changes with
		// their state on the job thread. The future has the plugins that could not move, with the reason; they stay
		// where they are. When the moves are done, onReport is called.
		std::future<std::vector<std::string>> setHosting(
			HostingMode mode, std::map<std::string, HostingMode> overrides);

		// [any] Change the hosting mode, or a plugin's override (nothing: none), at once, and move the plugins whose
		// process changes with their state on the job thread. The future has the plugins that could not move, with the
		// reason; they stay where they are. When the moves are done, onReport is called.
		std::future<std::vector<std::string>> setMode(HostingMode mode);
		std::future<std::vector<std::string>> setOverride(const std::string& plugin, std::optional<HostingMode> mode);

		struct InstanceStatus
		{
			uint64_t instance = 0;
			std::string plugin;
			bool failed = false;
		};

		struct HostStatus
		{
			uint32_t process = 0;
			// What its plugins have in common: "shared", "vendor:<vendor>", "plugin:<id>", ..., and for a bridge its
			// architecture behind it: "shared (x86)".
			std::string group;
			std::string state; // "running", "hung" or "exited"
			std::string log;   // its log file's name in the log folder
			std::vector<InstanceStatus> instances;
		};

		// The host processes with plugins, by process id.
		std::vector<HostStatus> hosts() const;

		// The engine's id of a plugin this manager created.
		uint64_t instanceOf(const plugin::remote::RemotePlugin& plugin) const;

		// [any] Starts the failure counts of the plugins that `matches` accepts (by id and file) at 0 again, when they
		// come off the blocklist. A failure from before that nobody took yet no longer puts them on it. Calls `matches`
		// with a lock held: it must not call the manager.
		void resetFailures(const std::function<bool(const std::string& id, const std::string& path)>& matches);

		// Failures that were not taken yet, oldest first.
		std::vector<PluginFailure> takeFailures();
		// Reloads that are done and were not taken yet, oldest first.
		std::vector<PluginRecovery> takeRecoveries();
		// The results of hosting mode changes whose moves are done and that were not taken yet, oldest first: the
		// plugins that could not move.
		std::vector<std::vector<std::string>> takeMoves();

		// [command thread] Queues reloading a failed plugin instance in a new host process, with the state the engine
		// kept of it. Returns why it can't, or an empty string; the recovery follows as a PluginRecovery. A job that
		// still uses the plugin, such as fetching what a notification said changed, finishes first. Of several queued
		// reloads, those after the one that brought the plugin back do nothing.
		std::string reloadInstance(uint64_t instance);

		// Called on the monitor or the job thread when there are failures, recoveries or moves to take. Must not
		// wait for jobs.
		void onReport(std::function<void()> callback);

		// Called on the command thread while pluginhost.check reports a failure often enough to be blocklisted: the
		// engine adds the plugin to the blocklist.
		void onRepeatedFailure(std::function<void(CommandContext&, const PluginFailure&)> callback);

		// Called on the job thread after a remote plugin was created and initialized, with what the engine knows of
		// it and its descriptor, e.g. for the plugin manager's list of known plugins (#117).
		void onPluginLoaded(std::function<void(const PluginRef&, const plugin::Descriptor&)> callback);

		// [not the job thread] Ends a host process at once, as a crash would. For tests.
		bool kill(uint32_t process);

		// Registers pluginhost.get, pluginhost.setMode, pluginhost.setOverride and pluginhost.check.
		void registerCommands(Engine& engine);

	private:
		std::atomic<bool> m_deactivated{false};
		std::atomic<bool> m_visibleEditors{false};
		struct Instance
		{
			plugin::remote::RemotePlugin* plugin = nullptr;
			PluginRef ref;
			std::string group;
			std::string bridge; // the architecture whose bridge runs the plugin file (bridgeFor); empty: none
			std::shared_ptr<plugin::remote::HostConnection> host;
			bool reported = false;
			bool busy = false; // a job uses the plugin: it isn't destroyed meanwhile
		};

		// How often a plugin failed itself, and its file.
		struct FailureCount
		{
			uint32_t count = 0;
			std::string path;
		};

		// What the remote plugins share with the manager; they unregister themselves, even after it is gone.
		struct Shared
		{
			mutable std::mutex mutex;
			std::condition_variable idle; // an instance is no longer busy
			std::map<uint64_t, Instance> instances;
			// By group: the group's process, then any that started while the ones before were silent.
			std::map<std::string, std::vector<std::shared_ptr<plugin::remote::HostConnection>>> hosts;
			std::vector<PluginFailure> failures;
			std::vector<PluginRecovery> recoveries;
			std::vector<std::vector<std::string>> moves;
			std::string editorOwner;
			std::map<std::string, FailureCount> failureCounts; // by plugin id
			HostingMode mode = g_defaultHostingMode;
			std::map<std::string, HostingMode> overrides;
			uint64_t nextInstance = 1;
			std::filesystem::path executable;
			bool closed = false; // the manager is gone

			// The job queue.
			std::mutex jobMutex;
			std::condition_variable jobWake;
			std::deque<std::function<void()>> jobs;
			bool stopping = false;
		};

		static std::string groupOf(
			const Shared& shared, uint64_t instance, const PluginRef& plugin, const std::string& bridge);
		std::shared_ptr<plugin::remote::HostConnection> hostFor(
			const std::string& group, const std::string& bridge, plugin::remote::HostConnection* exclude = nullptr);
		bool answers(const plugin::remote::HostConnection& host) const; // new plugins may go there
		bool awayFromGroup(const Instance& instance) const;             // with Shared::mutex locked
		static void post(Shared& shared, std::function<void()> job);
		static std::vector<std::shared_ptr<plugin::remote::HostConnection>> dropUnused(Shared& shared);
		// [job thread] Runs work on the instance's plugin, which isn't destroyed meanwhile, if it still exists.
		static void use(Shared& shared, uint64_t id, const std::function<void(plugin::remote::RemotePlugin&)>& work);
		std::unique_ptr<plugin::remote::RemotePlugin> make(
			const PluginRef& plugin, plugin::Host* engineHost, BlockDeadlines blocks = BlockDeadlines::Usual);
		std::future<std::vector<std::string>> reload();
		std::vector<std::string> moveAll();
		void jobs();
		void monitor();
		void report();

		Options m_options;
		std::shared_ptr<Shared> m_shared;
		std::thread::id m_jobThreadId;
		std::thread m_jobThread;

		std::mutex m_monitorMutex; // guards the callbacks and the monitor's stop
		std::condition_variable m_monitorWake;
		std::function<void()> m_onReport;
		std::function<void(CommandContext&, const PluginFailure&)> m_onRepeatedFailure;
		std::function<void(const PluginRef&, const plugin::Descriptor&)> m_onPluginLoaded;
		bool m_stopping = false;
		std::thread m_monitor;
	};
}
